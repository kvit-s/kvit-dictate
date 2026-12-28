"""Personal training of FLARE on the user's own clips, the counterpart of hush/adapt.py: AdamW, one cycle, 5 passes, one
clip per step, light changes of brightness, mirror, 88x88 position and short time masks. hush.adapt calls learn() when the
app runs with --flare; the other modes are for the comparison in docs/research/r6_flare.md.

Modes: enc (the whole encoder; learn() keeps the strongest changes of each matrix, 43 MB in all) | front (front-end, projections,
all norms: what Hush trains) | front+low3 | lora (small matrices beside the encoder's layers) | front+lora. On four people with 20 clips
(two seeds) lora learned nothing (12.6% of words wrong, 12.7% untrained), enc did (11.6%), and its compressed form lost next to nothing
(12.0 against 11.9%, one seed). The decoder is never trained. A missing face stream (None) is the normal case: Hush stores mouth crops only."""
import time
import numpy as np, torch, torch.nn as nn, torch.nn.functional as F
from hush.flare import EOS, Flare

MODE, LR, EPOCHS, RANK, KEEP = 'enc', 1e-4, 5, 16, 32


class Lora(nn.Module):
    def __init__(self, base, r):
        super().__init__(); self.base = base
        self.a = nn.Parameter(torch.randn(r, base.in_features) / r ** .5 * .1); self.b = nn.Parameter(torch.zeros(base.out_features, r))
    def forward(self, x): return self.base(x) + F.linear(F.linear(x, self.a), self.b)


def prepare(m, mode, rank=RANK):
    """Chooses the trained parameters; returns them by name."""
    for p in m.parameters(): p.requires_grad_(False)
    if 'lora' in mode:
        for l in m.layers:
            for mod, names in ((l.self_attn, ('q_proj', 'k_proj', 'v_proj', 'o_proj')), (l.ff1, ('gate_proj', 'up_proj', 'down_proj')), (l.ff2, ('gate_proj', 'up_proj', 'down_proj'))):
                for n in names: setattr(mod, n, Lora(getattr(mod, n), rank))
    front = mode != 'lora'

    def take(n):
        if n.startswith('decoder.'): return False
        if '.a' == n[-2:] or '.b' == n[-2:]: return True
        if 'norm' in n and not n.startswith('frontend.'): return True
        if front and n.startswith(('frontend.', 'proj_', 'fuse.')): return True
        return mode == 'enc' or mode == 'front+low3' and n.startswith(('layers.0.', 'layers.1.', 'layers.2.'))
    out = {n: p for n, p in m.named_parameters() if take(n)}
    for p in out.values(): p.requires_grad_(True)
    return out


def finish(m, params):
    """Folds the small matrices into the model, takes the wrappers off again and returns what was learned: whole tensors by
    name, and for a layer with small matrices name.weight.a and name.weight.b (weight = original + b @ a)."""
    out = {n: p.detach() for n, p in params.items() if n[-2:] not in ('.a', '.b')}     # the model's own tensors, not copies
    for n, mod in list(m.named_modules()):
        if not isinstance(mod, Lora): continue
        out[n + '.weight.a'], out[n + '.weight.b'] = mod.a.detach().clone(), mod.b.detach().clone()
        with torch.no_grad(): mod.base.weight += mod.b @ mod.a
        parent, name = n.rsplit('.', 1); setattr(m.get_submodule(parent), name, mod.base)
    for p in m.parameters(): p.requires_grad_(False); p.grad = None
    return out


@torch.no_grad()
def compress(learned, original, rank):
    """Whole trained matrices -> the `rank` strongest directions of what training changed (a and b, as finish() writes them): a
    twentieth of the size. original: function name -> the original tensor. Norms, biases and convolutions stay whole."""
    out = {}
    for k, v in learned.items():
        if v.dim() != 2 or min(v.shape) <= 2 * rank or k[-2:] in ('.a', '.b'): out[k] = v; continue
        u, s, w = torch.linalg.svd(v.float() - original(k).float(), full_matrices=False)
        out[k + '.a'], out[k + '.b'] = (s[:rank, None].sqrt() * w[:rank]).contiguous(), (u[:, :rank] * s[:rank].sqrt()).contiguous()
    return out


@torch.no_grad()
def apply(m, learned, original=None):
    """Puts what finish() returned into a model. original: function name -> the original tensor (default: what m holds)."""
    own = m.state_dict(); base = original or (lambda k: own[k].clone())
    for k, v in learned.items():
        if k.endswith('.weight.a'):
            k = k[:-2]; own[k].copy_(base(k).float() + learned[k + '.b'].float() @ v.float())
        elif not k.endswith('.weight.b'): own[k].copy_(v)


def check(m, learned):
    """Raises ValueError if this does not belong to a model of this shape."""
    own = m.state_dict()
    for k, v in learned.items():
        base = own.get(k[:-2] if k[-2:] in ('.a', '.b') else k)
        if base is None or not (v.shape == base.shape or k[-2:] == '.a' and v.shape[1] == base.shape[1] or k[-2:] == '.b' and v.shape[0] == base.shape[0]):
            raise ValueError(f'FLARE part does not match this model ({k})')


def views(lip, face, rng):
    """One random look for both streams: brightness, mirror, time masks; each stream its own 88x88 position."""
    g, o, flip, T, cut = rng.uniform(.85, 1.15), rng.uniform(-12, 12), rng.random() < .5, len(lip), []
    for _ in range(2):
        n = int(rng.integers(0, max(1, int(T * .08)) + 1)); s = int(rng.integers(0, T - n + 1)); cut.append((s, s + n))
    out = []
    for x in (lip, face):
        if x is None: out.append(None); continue
        x = np.clip(x.astype(np.float32) * g + o, 0, 255); x = Flare.normalize(x[:, :, ::-1] if flip else x, *map(int, rng.integers(0, 9, 2)))
        for a, b in cut: x[:, a:b] = 0
        out.append(x)
    return out


def loss_of(m, lip, face, ids, smooth=.1):
    enc = m.encode(lip, face); y = torch.tensor([[EOS] + ids]); lp = F.log_softmax(m.decoder(y, m.decoder.memory(enc))[0][0], -1)
    t = torch.tensor(ids + [EOS]); nll = -lp[torch.arange(len(t)), t].sum()
    return (1 - smooth) * nll - smooth * lp.mean(1).sum()


def train(m, clips, mode=MODE, epochs=EPOCHS, lr=LR, drop=0., seed=0, log=print):
    """clips: [(lip, face or None, text)]. Changes m; returns what it learned (finish)."""
    rng = np.random.default_rng(seed); torch.manual_seed(seed); params = prepare(m, mode); ps = list(params.values())
    data = [(l, f, m.tokens(t)) for l, f, t in clips if len(l) >= 10 and t.strip()]
    if not data: raise ValueError('no usable clips')
    opt = torch.optim.AdamW(ps, lr=lr, weight_decay=0.); t0 = time.time()
    sched = torch.optim.lr_scheduler.OneCycleLR(opt, max_lr=lr, total_steps=max(2, epochs * len(data)), pct_start=.15)
    for ep in range(epochs):
        m.train(); tot = 0.
        for k, i in enumerate(rng.permutation(len(data))):
            if ep == 0 and k == 10: log(f'  {len(data)} clips, {epochs} passes: about {max(1, round((time.time() - t0) / 10 * epochs * len(data) / 60))} min')
            l, f, ids = data[i]; loss = loss_of(m, *views(l, None if f is None or rng.random() < drop else f, rng), ids)
            if not torch.isfinite(loss): raise RuntimeError('training diverged (loss is not a number)')
            loss.backward(); nn.utils.clip_grad_norm_(ps, 5.); opt.step(); sched.step(); opt.zero_grad(); tot += float(loss.detach()) / (len(ids) + 1); del loss
        log(f'  pass {ep + 1}/{epochs}: loss per piece {tot / len(data):.3f}, {time.time() - t0:.0f} s')
    m.eval(); opt.state.clear(); return finish(m, params)


def learn(m, pairs, original, first=None, seed=0, log=print):
    """What hush.adapt calls: pairs (and first, trained on before them) are [(mouth crops, text)]. original: function name -> the
    untrained tensor. Changes m; returns the compressed form of what it learned."""
    lips = lambda p: [(c, None, t) for c, t in p]
    if first: train(m, lips(first), seed=seed, log=log)      # the second run goes on from here and returns every tensor whole
    return compress(train(m, lips(pairs), seed=seed, log=log), original, KEEP)
