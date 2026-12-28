"""FLARE lip reader (Zhang et al. 2026, arXiv 2610.19559), inference and fine-tuning without fairseq. Experimental: the
app does not load it. Written from the paper and the tensor shapes; weights: see docs/research/r6_flare.md for source
and licence questions.

Input: two streams at 25 fps, 96x96 grey: Hush's mouth crop and a square face crop (face_crops). One ConvNeXt front-end
reads both; [audio = zeros, face, lips] are concatenated, projected and run through a conformer; an attention decoder
over 996 lower-case word pieces writes the text. There is no CTC head. A missing stream is a stream of zeros after the
front-end, which the model also saw in training (it lost one stream in 25% + 25% of its clips).
"""
import math
import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

PAD, EOS, UNK = 1, 2, 3


# ---------------------------------------------------------------- loading
def _stand_in(name):
    """An empty class for a pickled object we do not need: it only stores the state it is given."""
    return type(name, (), {'__setstate__': lambda self, s: self.__dict__.update(s if isinstance(s, dict) else {'raw': s})})


def convert(src, dst, dtype=torch.float32):
    """Authors' checkpoint (optimizer state included) -> only the tensors and word pieces inference needs."""
    names = ['fairseq.data.dictionary.Dictionary', 'fairseq.data.encoders.sentencepiece_bpe.SentencepieceBPE',
             'sentencepiece.SentencePieceProcessor']
    with torch.serialization.safe_globals([(_stand_in(n.split('.')[-1]), n) for n in names]):
        ck = torch.load(src, map_location='cpu', weights_only=True, mmap=True)  # nothing pickled is executed
    out = {}
    for k, v in ck['model'].items():
        k = k.replace('encoder.w2v_model.', 'enc.', 1)
        if k.startswith('enc.feature_extractor_'):
            stream, rest = k[len('enc.feature_extractor_'):].split('.', 1)
            if stream == 'audio' or (stream == 'video_lip' and rest.startswith('resnet.')):
                continue  # audio is never used; the front-end is the same module for both streams
            k = f'frontend.{rest[7:]}' if rest.startswith('resnet.') else f'proj_{stream[6:]}.{rest[5:]}'
            k = k.replace('frontend3D.0', 'conv').replace('frontend3D.1', 'conv_norm').replace('trunk.', '')
        elif k.startswith('enc.encoder.layers.'):
            k = k.replace('enc.encoder.', '')
            for a, b in (('.conv.net.0', '.conv.norm1'), ('.conv.net.1', '.conv.pw1'), ('.conv.net.4.conv', '.conv.dw'),
                         ('.conv.net.6', '.conv.norm2'), ('.conv.net.8', '.conv.pw2'), ('.mlp1.', '.ff1.'), ('.mlp2.', '.ff2.'),
                         ('input_layernorm1', 'norm_ff1'), ('input_layernorm2', 'norm_att'), ('input_layernorm3', 'norm_ff2'),
                         ('post_layernorm', 'norm_out')):
                k = k.replace(a, b)
        elif k.startswith('enc.layer_norm') or k.startswith('enc.post_extract_proj'):
            k = k.replace('enc.layer_norm', 'fuse_norm').replace('enc.post_extract_proj', 'fuse')
        elif not k.startswith('decoder.') or 'embed_positions' in k:
            continue
        out[k] = v.to(dtype).clone()
    symbols = list(ck['task_state']['target_dictionary'].symbols)
    torch.save({'model': out, 'symbols': symbols, 'spm': bytes(ck['task_state']['s2s_tokenizer'].sp.raw)}, dst)


# ---------------------------------------------------------------- front-end
class _LNFirst(nn.Module):
    """Layer norm over the channel axis 1 of (N, C, ...)."""
    def __init__(self, d):
        super().__init__()
        self.weight, self.bias = nn.Parameter(torch.ones(d)), nn.Parameter(torch.zeros(d))

    def forward(self, x):
        return F.layer_norm(x.movedim(1, -1), self.weight.shape, self.weight, self.bias, 1e-6).movedim(-1, 1)


class _Block(nn.Module):
    def __init__(self, d, k):
        super().__init__()
        self.dwconv = nn.Conv2d(d, d, k, padding=k // 2, groups=d)
        self.norm = nn.LayerNorm(d, eps=1e-6)
        self.pwconv1, self.pwconv2 = nn.Linear(d, 4 * d), nn.Linear(4 * d, d)
        self.gamma = nn.Parameter(torch.ones(d))

    def forward(self, x):
        y = self.norm(self.dwconv(x).permute(0, 2, 3, 1))
        return x + (self.gamma * self.pwconv2(F.gelu(self.pwconv1(y)))).permute(0, 3, 1, 2)


class FrontEnd(nn.Module):
    """(N, T, 88, 88) -> (N, T, 768). Output t depends on frames t-2 .. t+2 only (as Hush's own front-ends)."""
    def __init__(self, dims=(96, 192, 384, 768), kernels=(7, 7, 5, 3)):
        super().__init__()
        self.conv = nn.Conv3d(1, dims[0], (5, 4, 4), (1, 4, 4), (2, 0, 0), bias=False)
        self.conv_norm = _LNFirst(dims[0])
        self.downsample_layers = nn.ModuleList([nn.Identity()] + [
            nn.Sequential(_LNFirst(dims[i]), nn.Conv2d(dims[i], dims[i + 1], 2, 2, padding=int(i == 1))) for i in range(3)])
        self.stages = nn.ModuleList(nn.Sequential(_Block(d, k), _Block(d, k)) for d, k in zip(dims, kernels))
        self.norm = nn.LayerNorm(dims[-1], eps=1e-6)

    def forward(self, x):
        n, t = x.shape[:2]
        x = self.conv_norm(self.conv(x.unsqueeze(1))).transpose(1, 2).flatten(0, 1)
        for down, stage in zip(self.downsample_layers, self.stages):
            x = stage(down(x))
        return self.norm(x.mean((-2, -1))).view(n, t, -1)


# ---------------------------------------------------------------- encoder
class RMSNorm(nn.Module):
    def __init__(self, d):
        super().__init__(); self.weight = nn.Parameter(torch.ones(d))

    def forward(self, x):
        return self.weight * x * torch.rsqrt(x.pow(2).mean(-1, keepdim=True) + 1e-6)


class _FF(nn.Module):
    def __init__(self, d, p):
        super().__init__()
        self.gate_proj, self.up_proj = nn.Linear(d, 4 * d, bias=False), nn.Linear(d, 4 * d, bias=False)
        self.down_proj, self.drop = nn.Linear(4 * d, d, bias=False), nn.Dropout(p)

    def forward(self, x):
        return self.drop(self.down_proj(self.drop(F.silu(self.gate_proj(x)) * self.up_proj(x))))


def rotary(t, d, device, base=1e6):
    a = torch.outer(torch.arange(t, device=device).float(), base ** (-torch.arange(0, d, 2, device=device).float() / d))
    a = torch.cat((a, a), -1)
    return a.cos(), a.sin()


def _rotate(x, cos, sin):
    a, b = x.chunk(2, -1)
    return x * cos + torch.cat((-b, a), -1) * sin


class _Attention(nn.Module):
    def __init__(self, d, heads, kv_heads, p):
        super().__init__()
        self.h, self.kv, self.dh, self.drop = heads, kv_heads, d // heads, nn.Dropout(p)
        self.q_proj, self.o_proj = nn.Linear(d, d), nn.Linear(d, d, bias=False)
        self.k_proj, self.v_proj = nn.Linear(d, kv_heads * self.dh), nn.Linear(d, kv_heads * self.dh)

    def forward(self, x, rot, pad):
        n, t, _ = x.shape
        q, k, v = (f(x).view(n, t, -1, self.dh).transpose(1, 2) for f in (self.q_proj, self.k_proj, self.v_proj))
        q, k = _rotate(q, *rot), _rotate(k, *rot)
        k, v = (y.repeat_interleave(self.h // self.kv, 1) for y in (k, v))
        mask = None if pad is None else ~pad[:, None, None]
        return self.drop(self.o_proj(F.scaled_dot_product_attention(q, k, v, mask).transpose(1, 2).reshape(n, t, -1)))


class _Conv(nn.Module):
    def __init__(self, d, p):
        super().__init__()
        self.norm1, self.pw1, self.dw = RMSNorm(d), nn.Linear(d, 2 * d), nn.Conv1d(d, d, 15, padding=7, groups=d)
        self.norm2, self.pw2, self.drop = RMSNorm(d), nn.Linear(d, d), nn.Dropout(p)

    def forward(self, x):
        x = self.dw(F.glu(self.pw1(self.norm1(x)), -1).transpose(1, 2)).transpose(1, 2)
        return self.drop(self.pw2(F.silu(self.norm2(x))))


class _Layer(nn.Module):
    def __init__(self, d, heads, kv_heads, p):
        super().__init__()
        self.ff1, self.ff2, self.conv = _FF(d, p), _FF(d, p), _Conv(d, p)
        self.self_attn = _Attention(d, heads, kv_heads, p)
        self.norm_ff1, self.norm_att, self.norm_ff2, self.norm_out = (RMSNorm(d) for _ in range(4))

    def forward(self, x, rot, pad):
        x = x + 0.5 * self.ff1(self.norm_ff1(x))
        x = x + self.self_attn(self.norm_att(x), rot, pad)
        x = x + self.conv(x)
        x = x + 0.5 * self.ff2(self.norm_ff2(x))
        return self.norm_out(x)


# ---------------------------------------------------------------- decoder
class _CrossOrSelf(nn.Module):
    def __init__(self, d, heads, kdim=None):
        super().__init__()
        self.h = heads
        self.q_proj, self.out_proj = nn.Linear(d, d), nn.Linear(d, d)
        self.k_proj, self.v_proj = nn.Linear(kdim or d, d), nn.Linear(kdim or d, d)

    def split(self, x):
        return x.view(x.shape[0], x.shape[1], self.h, -1).transpose(1, 2)

    def kv(self, x):
        return self.split(self.k_proj(x)), self.split(self.v_proj(x))

    def forward(self, x, k, v, mask=None, causal=False):
        y = F.scaled_dot_product_attention(self.split(self.q_proj(x)), k, v, mask, is_causal=causal)
        return self.out_proj(y.transpose(1, 2).flatten(2))


class _DecLayer(nn.Module):
    def __init__(self, d, heads, kdim, p):
        super().__init__()
        self.self_attn, self.encoder_attn = _CrossOrSelf(d, heads), _CrossOrSelf(d, heads, kdim)
        self.self_attn_layer_norm, self.encoder_attn_layer_norm, self.final_layer_norm = (nn.LayerNorm(d) for _ in range(3))
        self.fc1, self.fc2, self.drop = nn.Linear(d, 4 * d), nn.Linear(4 * d, d), nn.Dropout(p)

    def forward(self, x, mem, past=None, mask=None):
        """mem: (k, v) of the encoder output. past: (k, v) of earlier positions (one new position in x) or None."""
        y = self.self_attn_layer_norm(x)
        k, v = self.self_attn.kv(y)
        if past is not None:
            k, v = torch.cat((past[0], k), 2), torch.cat((past[1], v), 2)
        x = x + self.drop(self.self_attn(y, k, v, causal=past is None and x.shape[1] > 1))
        x = x + self.drop(self.encoder_attn(self.encoder_attn_layer_norm(x), *mem, mask))
        x = x + self.drop(self.fc2(self.drop(F.relu(self.fc1(self.final_layer_norm(x))))))
        return x, (k, v)


def positions(start, n, d):
    """fairseq's sinusoidal embedding: the first token has position PAD + 1; all sines, then all cosines."""
    p = torch.arange(start + PAD + 1, start + PAD + 1 + n).float()
    a = torch.outer(p, torch.exp(torch.arange(d // 2).float() * -(math.log(10000) / (d // 2 - 1))))
    return torch.cat((a.sin(), a.cos()), 1)


class Decoder(nn.Module):
    def __init__(self, n_tokens, d, kdim, layers=6, heads=4, p=0.1):
        super().__init__()
        self.embed_tokens, self.drop = nn.Embedding(n_tokens, d), nn.Dropout(p)
        self.layers = nn.ModuleList(_DecLayer(d, heads, kdim, p) for _ in range(layers))
        self.layer_norm = nn.LayerNorm(d)

    def memory(self, enc):
        return [l.encoder_attn.kv(enc) for l in self.layers]

    def forward(self, ys, mem, past=None, mask=None):
        """ys (N, L), teacher forced -> logits (N, L, V); or, with past, the newest token only -> (N, 1, V)."""
        start = 0 if past is None or past[0] is None else past[0][0].shape[2]
        x = self.embed_tokens(ys) + positions(start, ys.shape[1], self.embed_tokens.weight.shape[1]).to(ys.device)
        x, new = self.drop(x), []
        for i, l in enumerate(self.layers):
            x, kv = l(x, mem[i], None if past is None else past[i], mask)
            new.append(kv)
        return self.layer_norm(x) @ self.embed_tokens.weight.T, new


def loops(ids):
    """Does this end in the same 2 to 8 pieces three times in a row (or one piece five times)? With no CTC head to say how
    much was spoken, the decoder can get stuck on unclear video and write the same few words over and over."""
    return any(len(ids) >= n * r and ids[-n * r:] == ids[-n:] * r for n, r in ((1, 5), *((n, 3) for n in range(2, 9))))


# ---------------------------------------------------------------- whole model
def _infer_config(sd):
    d = sd['fuse.weight'].shape[0]
    n = 1 + max(int(k.split('.')[1]) for k in sd if k.startswith('layers.'))
    kv = sd['layers.0.self_attn.k_proj.weight'].shape[0] // 64  # both sizes: heads of 64 numbers, 2 key/value heads
    return dict(d=d, layers=n, heads=d // 64, kv_heads=kv, n_tokens=len(sd['decoder.embed_tokens.weight']),
                d_dec=sd['decoder.embed_tokens.weight'].shape[1])


class Flare(nn.Module):
    def __init__(self, d, layers, heads, kv_heads, n_tokens, d_dec, p=0.1):
        super().__init__()
        self.d, self.heads = d, heads
        self.frontend = FrontEnd()
        self.proj_face, self.proj_lip = nn.Linear(768, d), nn.Linear(768, d)
        self.fuse_norm, self.fuse = nn.LayerNorm(3 * d), nn.Linear(3 * d, d)
        self.layers = nn.ModuleList(_Layer(d, heads, kv_heads, p) for _ in range(layers))
        self.decoder = Decoder(n_tokens, d_dec, d, p=p)
        self.symbols = None

    @classmethod
    def load(cls, path):
        ck = torch.load(path, map_location='cpu', weights_only=True, mmap=True)
        with torch.device('meta'):  # no second copy of the weights in memory
            m = cls(**_infer_config(ck['model']))
        m.load_state_dict({k: v.to(torch.float32, copy=True) for k, v in ck['model'].items()}, assign=True)  # strict
        import sentencepiece
        m.symbols, m.index = ck['symbols'], {s: i for i, s in enumerate(ck['symbols'])}
        m.sp = sentencepiece.SentencePieceProcessor()
        m.sp.LoadFromSerializedProto(ck['spm'])
        return m.eval()

    @staticmethod
    def normalize(crops, dy=4, dx=4):
        """(T, 96, 96) uint8 or float 0..255 -> (1, T, 88, 88); the same numbers as Hush's own models."""
        x = torch.as_tensor(np.ascontiguousarray(crops)).float() / 255.0
        return ((x[:, dy:dy + 88, dx:dx + 88] - 0.421) / 0.165).unsqueeze(0)

    def fused(self, lip, face):
        """Front-end outputs (N, T, 768), or None for a missing stream -> encoder input."""
        ref = lip if lip is not None else face
        zero = ref.new_zeros(*ref.shape[:2], self.d)
        x = torch.cat((zero, zero if face is None else self.proj_face(face), zero if lip is None else self.proj_lip(lip)), -1)
        return self.fuse(self.fuse_norm(x))

    def encode_features(self, lip, face, pad=None):
        x = self.fused(lip, face)
        rot = rotary(x.shape[1], self.d // self.heads, x.device)
        for l in self.layers:
            x = l(x, rot, pad)
        return x

    def encode(self, lip, face):
        """Normalized streams (N, T, 88, 88) or None."""
        return self.encode_features(None if lip is None else self.frontend(lip), None if face is None else self.frontend(face))

    # ---- text
    def text(self, ids):
        return ''.join(self.symbols[i] for i in ids if i > UNK).replace('\u2581', ' ').strip()

    def tokens(self, text):
        return [self.index.get(p, UNK) for p in self.sp.encode(text.lower(), out_type=str)]

    @torch.no_grad()
    def score(self, enc, texts):
        """Log-probability of each sentence (with its end mark) and its number of pieces, given enc (1, T, D)."""
        ids = [self.tokens(t) + [EOS] for t in texts]
        L = max(map(len, ids))
        ys = torch.tensor([[EOS] + i[:-1] + [PAD] * (L - len(i)) for i in ids])
        out = torch.tensor([i + [PAD] * (L - len(i)) for i in ids])
        mem = [(k.expand(len(ids), -1, -1, -1), v.expand(len(ids), -1, -1, -1)) for k, v in self.decoder.memory(enc)]
        lp = F.log_softmax(self.decoder(ys, mem)[0], -1).gather(2, out[..., None])[..., 0]
        return (lp * (out != PAD)).sum(1).tolist(), [len(i) for i in ids]

    @torch.no_grad()
    def beam(self, enc, beam=20, nbest=10, lenpen=1.0, max_len=None, no_loops=True):
        """Beam search as the authors run it: attention decoder only, hypotheses ranked by log-probability per token
        (lenpen 1). Unlike theirs, it drops sentences that go round in circles (loops). enc (1, T, D) -> [(score, token ids, sum of log-probabilities)], best first."""
        max_len = max_len or max(8, enc.shape[1])
        mem1 = self.decoder.memory(enc)
        ys, total = torch.full((1, 1), EOS), torch.zeros(1)
        past, done = [None] * len(self.decoder.layers), []
        for step in range(max_len + 1):
            n = len(ys)
            mem = [(k.expand(n, -1, -1, -1), v.expand(n, -1, -1, -1)) for k, v in mem1]
            logits, past = self.decoder(ys[:, -1:], mem, past)
            lp = F.log_softmax(logits[:, -1], -1)
            lp[:, [0, PAD, UNK]] = -math.inf
            if step == max_len:
                lp[:, :EOS] = -math.inf; lp[:, EOS + 1:] = -math.inf
            cand = total[:, None] + lp
            top, idx = cand.flatten().topk(min(2 * beam, cand.numel()))
            row, tok = idx // cand.shape[1], idx % cand.shape[1]
            keep = []
            for j in range(len(top)):
                if not math.isfinite(top[j]):
                    break
                if tok[j] == EOS:
                    if j < beam:
                        done.append((float(top[j]) / (step + 1) ** lenpen, ys[row[j], 1:].tolist(), float(top[j])))
                elif len(keep) < beam and not (no_loops and loops(ys[row[j], 1:].tolist() + [int(tok[j])])):
                    keep.append(j)
            if len(done) >= beam or not keep:
                break
            keep = torch.tensor(keep)
            ys, total = torch.cat((ys[row[keep]], tok[keep, None]), 1), top[keep]
            past = [(k[row[keep]], v[row[keep]]) for k, v in past]
        return sorted(done, reverse=True)[:nbest]


# ---------------------------------------------------------------- face stream
def face_crops(frames_gray, landmarks, size=96, scale=1.0, dx=0.0, dy=0.0, smooth=13):
    """Square, upright face crops framed like the LRS3 / VoxCeleb videos the model learned from: a detector box from
    forehead to chin with half-side b, enlarged to 2.8 b, box centre horizontally and 0.4 b below it vertically.
    landmarks: 68 x 2 per frame, or None (as hush.roi). scale, dx, dy (in units of b) move the frame, for tests."""
    import cv2
    from hush.roi import interpolate
    lm = interpolate(landmarks)
    if lm is None:
        return None
    lm = np.stack(lm)
    top = lm[:, 17:27, 1].min(1); chin = lm[:, 6:11, 1].max(1)
    top = top - 0.35 * (chin - top)     # the landmarks end at the brows; a detector box includes most of the forehead
    x0, x1 = lm[:, :27, 0].min(1), lm[:, :27, 0].max(1)
    b = np.maximum(chin - top, x1 - x0) / 2
    cx, cy = (x0 + x1) / 2, (top + chin) / 2
    if len(b) >= 3 and smooth > 1:      # median over up to 13 frames, as the original face tracks
        k = smooth // 2
        pad = lambda v: np.concatenate((np.full(k, v[0]), v, np.full(k, v[-1])))
        b, cx, cy = (np.median(np.lib.stride_tricks.sliding_window_view(pad(v), 2 * k + 1), -1) for v in (b, cx, cy))
    out = []
    for f, bi, x, y in zip(frames_gray, b, cx, cy):
        h = 1.4 * bi * scale
        x, y = x + dx * bi, y + (0.4 + dy) * bi
        s = size / (2 * h)
        M = np.array([[s, 0, size / 2 - s * x - 0.5 * (1 - s)], [0, s, size / 2 - s * y - 0.5 * (1 - s)]])
        g = cv2.GaussianBlur(f, (0, 0), 0.4 / s) if s < 0.7 else f  # shrinking without this would alias
        out.append(cv2.warpAffine(g, M, (size, size), flags=cv2.INTER_LINEAR, borderMode=cv2.BORDER_CONSTANT, borderValue=110))
    return np.stack(out)
