"""The beam search of espnet/nets/batch_beam_search.py, with the same answer for much less work.

What is computed is unchanged: attention decoder(s), CTC prefix scores, language model and any other full scorer
(hush/bias.py, hush/plm.py), a pre-selection of 1.5 x beam pieces per hypothesis, the best `beam` continuations, the
same rule for stopping. How it is computed:

* One token at a time. ESPnet caches each layer's output but recomputes the keys and values of the whole prefix at
  every step. Here each hypothesis's new token adds one key and value per layer and nothing is computed twice.
* Hypotheses share their past. The keys and values are nodes of a tree (each node is one token after its parent), and a
  hypothesis attends to its ancestors through a mask. So nothing is copied when the beam is reordered, and a prefix
  shared by 20 hypotheses is stored once.
* CTC prefix scores without the loop over frames. With phi(t) the probability of having written the prefix by frame t
  and p(t, c) the CTC probability of piece c, the score of "prefix + c" is sum over t of phi(t-1) p(t, c): one matrix
  product. The recursion over frames is only needed for the state of the hypotheses that survive, a cumulative sum.
* No Python lists of per-hypothesis states.
* Hypotheses that cannot matter are dropped (`prune`). Every score is a log-probability, so a hypothesis only ever loses
  points. Once `nbest` finished sentences with different texts score higher than hypothesis h, nothing that starts with h
  can enter the list that is asked for, and what h pushes out of the beam scores lower still. When no hypothesis is left
  the search is over, usually before espnet's rule for stopping sees it. (Not with a vocabulary bonus or a personal
  language model: those can add points.) The same argument inside one step - skip h if `beam` continuations already
  score higher than h itself - is just as true but useless: it removed none of 16.1 hypotheses a step.

With a `fusion` (hush/fusion.py: a language model that has read the text before the cursor), the best fusion.K continuations
of each step also get its score before the beam is cut. It can add points, so nothing is dropped early. It may set the
weights of the other scorers; a network whose weight is 0 is not run.
"""
import math
import time
from concurrent.futures import ThreadPoolExecutor
from functools import partial

import numpy as np
import torch
import torch.nn.functional as F


IMPOSSIBLE = -1e10     # espnet's log(0): finite, so differences of two of them are numbers


def loop_ends(ids, repeats=3, longest=8, single=5):
    """The pieces that would make the sentence end in the same 2 to `longest` pieces `repeats` times in a row, or in one
    piece `single` times: "ET CETERA ET CETERA ET CETERA", a decoder that is stuck."""
    out = set()
    for n, r in ((1, single), *((n, repeats) for n in range(2, longest + 1))):
        tail = ids[len(ids) - n * r + 1:] if len(ids) >= n * r - 1 else []
        if len(tail) and all(tail[j] == tail[j + n] for j in range(len(tail) - n)):
            out.add(int(tail[n - 1] if n > 1 else tail[0]))
    return out


class Result:
    """A finished hypothesis, with the attributes of espnet's Hypothesis that Recognizer.decode uses."""
    __slots__ = ('yseq', 'score', 'scores', 'context')

    def __init__(self, yseq, score, scores):
        self.yseq, self.score, self.scores = torch.tensor(yseq), score, scores


class Tree:
    """Which nodes (tokens) each running hypothesis consists of. Shared by all networks of a search."""

    def __init__(self):
        self.mask = torch.zeros(1, 0, dtype=torch.bool)   # (hypotheses, nodes)

    def grow(self, parents):
        """New running hypotheses, each one token after hypothesis parents[i] of the last step. Returns what to add to
        the attention scores (0 for ancestors, -inf for others) and the nodes to keep of the old ones (None: all)."""
        old, keep = self.mask[parents], None
        live = old.any(0)
        if len(live) > 32 and int(live.sum()) < 0.7 * len(live):   # drop nodes no hypothesis goes through any more
            keep = live.nonzero()[:, 0]
            old = old[:, keep]
        self.mask = torch.cat([old, torch.eye(len(parents), dtype=torch.bool)], 1)
        return torch.zeros(self.mask.shape).masked_fill_(~self.mask, -math.inf), keep


def fused(*linears):
    """One linear layer that gives the outputs of several on the same input, side by side: one larger product instead
    of three small ones, for the same numbers. The weights are shared with the originals (32-bit) or copied (8-bit)."""
    d = linears[0].in_features
    if all(type(m) is torch.nn.Linear for m in linears):
        out = torch.nn.Linear(1, 1); out.in_features, out.out_features = d, sum(m.out_features for m in linears)
        out.weight = torch.nn.Parameter(torch.cat([m.weight.data for m in linears]), requires_grad=False)
        out.bias = torch.nn.Parameter(torch.cat([m.bias.data for m in linears]), requires_grad=False)
        a = 0
        for m in linears:
            b = a + m.out_features
            m.weight.data, m.bias.data = out.weight.data[a:b], out.bias.data[a:b]
            a = b
        return out
    w = [m.weight() for m in linears]            # 8-bit: every row keeps the scale it had
    scale = torch.cat([q.q_per_channel_scales() if q.qscheme() == torch.per_channel_affine else torch.full((len(q),), q.q_scale(), dtype=torch.float64) for q in w])
    out = type(linears[0])(d, len(scale), dtype=torch.qint8)
    out.set_weight_bias(torch._make_per_channel_quantized_tensor(torch.cat([q.int_repr() for q in w]), scale,
                                                                 torch.zeros(len(scale), dtype=torch.long), 0),
                        torch.cat([m.bias() for m in linears]))
    return out


class Layer:
    """One pre-norm transformer layer: self-attention over the tree, optional attention to the video, feed-forward."""

    def __init__(self, self_attn, norm1, ff, norm_ff, src_attn=None, norm2=None):
        self.att, self.n1, self.ff, self.nf, self.src, self.n2 = self_attn, norm1, ff, norm_ff, src_attn, norm2
        self.h, self.d = self_attn.h, self_attn.d_k
        self.qkv = fused(self_attn.linear_q, self_attn.linear_k, self_attn.linear_v)
        self.stop()

    def start(self, memory):
        self.n = 0                              # nodes in use
        if self.K is None:
            self.K = torch.empty(1, self.h, 128, self.d); self.V = torch.empty_like(self.K)
        if self.src is not None:
            self.mk = self._heads(self.src.linear_k(memory)); self.mv = self._heads(self.src.linear_v(memory))

    def stop(self):
        self.K = self.V = self.mk = self.mv = None

    def _heads(self, x):       # (n, D) -> (1, heads, n, d)
        return x.reshape(1, x.shape[0], self.h, self.d).transpose(1, 2)

    def _join(self, x):
        return x.transpose(1, 2).reshape(x.shape[2], -1)

    def _store(self, k, v, keep):
        if keep is not None:
            old = self.K.index_select(2, keep), self.V.index_select(2, keep)
            self.n = len(keep)
            self.K[:, :, :self.n], self.V[:, :, :self.n] = old
        a, self.n = self.n, self.n + k.shape[2]
        if self.n > self.K.shape[2]:
            size = max(2 * self.K.shape[2], self.n)
            for name in 'KV':
                old = getattr(self, name); new = torch.empty(1, self.h, size, self.d)
                new[:, :, :a] = old[:, :, :a]; setattr(self, name, new)
        self.K[:, :, a:self.n] = k; self.V[:, :, a:self.n] = v
        return self.K[:, :, :self.n], self.V[:, :, :self.n]

    def step(self, x, mask, keep):
        q, k, v = (self._heads(y) for y in self.qkv(self.n1(x)).chunk(3, -1))
        k, v = self._store(k, v, keep)
        x = x + self.att.linear_out(self._join(F.scaled_dot_product_attention(q, k, v, attn_mask=mask)))
        if self.src is not None:
            q = self._heads(self.src.linear_q(self.n2(x)))
            x = x + self.src.linear_out(self._join(F.scaled_dot_product_attention(q, self.mk, self.mv)))
        return x + self.ff.w_2(torch.relu(self.ff.w_1(self.nf(x))))


class Network:
    """A stack of layers that turns the next token of every hypothesis into log-probabilities of the piece after it."""

    def start(self, memory=None):
        for l in self.layers:
            l.start(memory)

    def step(self, tokens, pos, mask, keep):
        x = self.embed(tokens, pos)
        for l in self.layers:
            x = l.step(x, mask, keep)
        return torch.log_softmax(self.out(self.norm(x)), -1)

    def stop(self):
        for l in self.layers:
            l.stop()


class DecoderNet(Network):
    def __init__(self, dec):
        self.dec, self.norm, self.out = dec, dec.after_norm, dec.output_layer
        self.layers = [Layer(l.self_attn, l.norm1, l.feed_forward, l.norm3, l.src_attn, l.norm2) for l in dec.decoders]

    def embed(self, tokens, pos):
        emb, pe = self.dec.embed[0], self.dec.embed[1]
        x = emb(tokens)
        if pos >= pe.pe.shape[1] or pe.pe.device != x.device:   # a plain attribute: .to() leaves it on the Mac GPU after training there
            pe.extend_pe(x.new_zeros(1, max(2 * pos, pe.pe.shape[1]), 1))
        return x * pe.xscale + pe.pe[0, pos]


class LMNet(Network):
    def __init__(self, lm):
        self.lm, self.norm, self.out = lm, lm.encoder.after_norm, lm.decoder
        self.layers = [Layer(l.self_attn, l.norm_mha, l.feed_forward, l.norm_ff) for l in lm.encoder.encoders]

    def embed(self, tokens, pos):
        e = self.lm.encoder.embed
        return torch.relu(e[1](e[0](self.lm.embed(tokens))))


def _plain_layer(l, src):
    from espnet.nets.pytorch_backend.transformer.attention import MultiHeadedAttention
    from espnet.nets.pytorch_backend.transformer.positionwise_feed_forward import PositionwiseFeedForward
    return (l.normalize_before and not l.concat_after and type(l.self_attn) is MultiHeadedAttention
            and type(l.feed_forward) is PositionwiseFeedForward
            and (type(l.src_attn) is MultiHeadedAttention if src
                 else l.conv_module is None and not l.macaron_style and l.ff_scale == 1.0))


def network(scorer):
    """The fast version of an attention decoder or transformer language model, or None if it is not one we know."""
    from espnet.nets.pytorch_backend.lm.transformer import TransformerLM
    from espnet.nets.pytorch_backend.transformer.decoder import Decoder
    from espnet.nets.pytorch_backend.transformer.embedding import PositionalEncoding
    if type(scorer) is Decoder:
        if (scorer.normalize_before and scorer.output_layer is not None and len(scorer.embed) == 2
                and type(scorer.embed[1]) is PositionalEncoding and isinstance(scorer.embed[0], torch.nn.Embedding)
                and all(_plain_layer(l, True) for l in scorer.decoders)):
            return DecoderNet(scorer)
    elif type(scorer) is TransformerLM:
        e = scorer.encoder
        if (e.normalize_before and e.frontend is None and isinstance(e.embed, torch.nn.Sequential) and len(e.embed) == 5
                and isinstance(e.embed[4], torch.nn.Sequential) and len(e.embed[4]) == 0
                and all(_plain_layer(l, False) for l in e.encoders)):
            return LMNet(scorer)
    return None


class CTC:
    """CTC prefix scores (Watanabe et al. 2017, algorithm 2) for many hypotheses, in double precision.

    State per hypothesis: rn(t), rb(t), the log-probability of having written exactly the prefix by frame t with a last
    frame that is its last piece / blank. For a next piece c, phi(t) = rb(t) if c repeats the last piece (the two need a
    blank between them), else rn(t) + rb(t), and psi(c) = sum over t of phi(t-1) p(t, c)."""

    def __init__(self, logp, eos):
        self.logp = logp.double().numpy()                 # (T, V)
        self.p = np.exp(self.logp)
        self.T, self.eos = len(self.logp), eos
        self.cum_blank = np.cumsum(self.logp[:, 0])
        self.rn = np.full((1, self.T), -np.inf); self.rb = self.cum_blank[None].copy()
        self.prev = np.zeros(1); self.last = np.array([-1]); self.n_out = 0

    def _phi(self, rows):
        """log phi(t-1) for t = 0..T-1, for a new piece different from the last one and for the same one."""
        both = np.logaddexp(self.rn[rows], self.rb[rows])
        return both, self.rb[rows]

    def score(self, rows, ids):
        """Log-probability gain of pieces ids (len(rows), k) after hypotheses `rows`, and of ending there."""
        both, rb = self._phi(rows)
        end = np.maximum(both[:, -1], IMPOSSIBLE) - self.prev[rows]
        a = max(self.n_out, 1)
        top = np.maximum(both.max(1), IMPOSSIBLE)
        with np.errstate(divide='ignore', under='ignore'):
            p = self.p[a:, ids.reshape(-1)].reshape(self.T - a, *ids.shape)
            psi = np.einsum('nt,tnk->nk', np.exp(both[:, a - 1:-1] - top[:, None]), p)
            same = ids == self.last[rows][:, None]
            if same.any():
                n, k = np.nonzero(same)
                psi[n, k] = np.einsum('mt,tm->m', np.exp(rb[n, a - 1:-1] - top[n, None]), p[:, n, k])
            if self.n_out == 0:           # the first piece may start at the first frame
                psi += self.p[0, ids] * np.exp(-top)[:, None]
            s = np.log(psi) + top[:, None]
        s = np.maximum(s, IMPOSSIBLE)
        s[ids == 0] = IMPOSSIBLE          # blank is not a piece
        return s - self.prev[rows][:, None], end[:, None]

    def advance(self, rows, tokens, gains):
        """The state of hypotheses rows[i] + tokens[i]: r(t) = (r(t-1) + phi(t-1)) p(t), solved as a cumulative sum of
        r(t) / (p(1) ... p(t))."""
        both, rb = self._phi(rows)
        phi = np.where((tokens == self.last[rows])[:, None], rb, both)
        a = max(self.n_out, 1)
        x = self.logp[:, tokens].T
        cx = np.cumsum(x, 1)
        src = np.full_like(phi, -np.inf)
        src[:, a:] = phi[:, a - 1:-1] - cx[:, a - 1:-1]
        if self.n_out == 0:
            src[:, 0] = 0.0
        rn = np.logaddexp.accumulate(src, 1) + cx
        src = np.full_like(phi, -np.inf)
        src[:, 1:] = rn[:, :-1] - self.cum_blank[:-1]
        self.rb = np.logaddexp.accumulate(src, 1) + self.cum_blank
        self.rn = rn
        self.prev = self.prev[rows] + gains
        self.last = tokens
        self.n_out += 1


class Threads:
    """Run the networks of one step side by side, one thread of arithmetic each. The products of a step are so small
    (a few hypotheses x 768 numbers) that splitting each one over all cores spends much of the time waiting for the
    slowest core; the two decoders and the language model are independent and about equally large."""

    def __init__(self, workers, threads=1):
        self.threads = threads
        self.pool = ThreadPoolExecutor(workers, thread_name_prefix='hush-beam', initializer=torch.set_num_threads, initargs=(threads,))

    def run(self, jobs):
        """jobs: functions without arguments -> their results. The last one runs on the calling thread."""
        futures = [self.pool.submit(self._quiet, f) for f in jobs[:-1]]
        out = jobs[-1]()
        return [f.result() for f in futures] + [out]

    @staticmethod
    def _quiet(f):
        with torch.no_grad():        # a new thread starts with gradients on
            return f()


PARALLEL = None     # networks side by side? True, False, or None: whichever is faster right now (class Pace)


class Pace:
    """Which of two ways to run a step is faster, measured on the real steps of real sentences. A check at start-up
    gets this wrong: on an idle 4-core machine splitting every product over the cores wins by a fifth, but in the app
    the camera thread keeps one core busy, every split product waits for that core, and running the networks side by
    side is more than twice as fast. Both ways give the same numbers, so they can take turns: a few steps each at first,
    then a step now and then goes to the slower way, to notice when the load changes: one in TRY if it is about as fast,
    one in 10 TRY if it takes ten times as long, so trying never costs more than about 1/TRY of the time. (With other
    programs on every core, a split step took 3 s instead of 0.02.)"""
    TRY, KEEP, HOPELESS = 24, 0.8, 5

    def __init__(self):
        self.cost, self.count = {True: 0.0, False: 0.0}, {True: 0, False: 0}
        self.since = 0                             # steps since the slower way was tried

    def side_by_side(self):
        a, b = self.cost[True], self.cost[False]
        if not self.decided():
            return self.count[True] <= self.count[False] + 1
        best = a < b; self.since += 1
        if self.since < self.TRY * max(a, b) / max(min(a, b), 1e-12):
            return best
        self.since = 0
        return not best

    def decided(self):
        """Has each way had its first tries (or been given up on)?"""
        a, b = self.cost[True], self.cost[False]
        return min(self.count.values()) >= 4 or bool(self.count[False] and self.count[True] > 1 and b > self.HOPELESS * a)

    def note(self, side, seconds, size):
        """A step of this size (its time is proportional to it) took so long."""
        c = seconds / size
        n = self.count[side] = self.count[side] + 1
        if n > 2: c = self.KEEP * self.cost[side] + (1 - self.KEEP) * min(c, 3 * self.cost[side])
        self.cost[side] = c                        # the second step replaces the first, which starts the threads


class FastBeamSearch:
    """Runs the scorers of a BatchBeamSearch. nbest: how many different sentences the caller needs (see `prune`)."""

    @staticmethod
    def supports(bs, device='cpu'):
        return device == 'cpu' and FastBeamSearch._parts(bs) is not None

    @staticmethod
    def _parts(bs):
        """name -> (kind, object, function giving its video features or None), or None if a scorer is unknown."""
        from espnet.nets.scorers.ctc import CTCPrefixScorer
        from hush.bias import VocabularyBias
        from hush.ensemble import OwnInputCTC, OwnInputDecoder
        from hush.plm import FusedLM
        out = {}
        for k, s in bs.scorers.items():
            own = None
            if type(s) in (OwnInputDecoder, OwnInputCTC):
                own = s
            if type(s) in (CTCPrefixScorer, OwnInputCTC):
                out[k] = ('ctc', s, own)
            elif isinstance(s, VocabularyBias) or getattr(s, 'never_adds', False):   # hush/refix.py: rules a sentence must keep
                out[k] = ('bias', s, None)
            else:
                net = network(s.dec if type(s) is OwnInputDecoder else s.lm if type(s) is FusedLM else s)
                if net is None:
                    return None
                out[k] = ('net', net, own if own is not None else s)
        if bs.pre_beam_score_key is None or not any(v[0] == 'ctc' for v in out.values()):
            return None
        return out

    margin = math.inf   # drop hypotheses this much worse than the best one still running (inf: never, as espnet)
    depth = math.inf    # the list need only be right down to this far below the best sentence (inf: all of it)

    def __init__(self, bs, token_list=None, no_loops=False):
        self.bs, self.token_list, self.no_loops = bs, token_list, no_loops
        self.parts = self._parts(bs)
        self.stats = {}
        self.threads, self.pace = None, Pace()

    @torch.no_grad()
    def __call__(self, x, nbest=None, prune=True, parallel=None, fusion=None):
        """The finished hypotheses for encoder output x, best first."""
        before = self.cores = torch.get_num_threads(); self.split, self.longest = 0, 0.0
        nets = sum(v[0] == 'net' and self.bs.weights[k] != 0 for k, v in self.parts.items())
        parallel = PARALLEL if parallel is None else parallel
        if nets < 2 or before < 2:
            parallel = False
        if parallel is not False and self.threads is None:
            self.threads = Threads(len(self.parts))      # idle workers cost nothing

        def run(jobs, n):
            side = self.pace.side_by_side() if parallel is None else parallel
            t = time.perf_counter()
            if side:
                out = self.threads.run(jobs)
            else:
                if parallel is not False: torch.set_num_threads(before)
                out = [f() for f in jobs]
                if parallel is not False: torch.set_num_threads(self.threads.threads)
            t = time.perf_counter() - t
            self.split += not side; self.longest = max(self.longest, t)
            self.pace.note(side, t, 10 + n)   # a step costs about 10 hypotheses more than it scores
            return out
        if parallel is False: return self._search(x, nbest, prune, run, fusion)
        torch.set_num_threads(self.threads.threads)       # also between the networks: small products, not worth sharing
        try: return self._search(x, nbest, prune, run, fusion)
        finally: torch.set_num_threads(before)

    def _search(self, x, nbest, prune, run, fusion=None):
        bs, w = self.bs, self.bs.weights
        if fusion is not None: w = dict(w, **fusion.weights)
        T, beam, eos = len(x), getattr(fusion, 'beam', None) or bs.beam_size, bs.eos
        nets, ctcs, biases, plms = {}, {}, {}, {}
        used = [k for k in self.parts if w[k] != 0]      # a scorer whose weight was set to 0 costs nothing
        for k in used:
            kind, obj, own = self.parts[k]
            mem = own.x if own is not None and hasattr(own, 'x') else x
            if kind == 'net':
                obj.start(mem); nets[k] = obj
                if hasattr(own, 'plm'): plms[k] = own.plm
            elif kind == 'ctc':
                ctcs[k] = CTC(obj.ctc.log_softmax(mem.unsqueeze(0))[0], eos)
            else:
                biases[k] = obj
        prune = prune and nbest and not plms and fusion is None and all(getattr(b, 'never_adds', False) for b in biases.values())
        rules = [k for k, b in biases.items() if getattr(b, 'never_adds', False)]
        names = [k for k in (*bs.full_scorers, *bs.part_scorers) if k in used]
        tree = Tree()
        ys = np.full((1, 1), bs.sos); score = np.zeros(1); past = {k: np.zeros(1) for k in names}
        if fusion is not None: held, extra = [fusion.start()], np.zeros(1)     # its state and score, per hypothesis
        states = {k: [None] for k in biases}; parents = np.zeros(1, dtype=np.int64)
        ended, texts = [], {}
        best_len, best, floor = {}, -math.inf, -math.inf
        evaluated = 0
        for i in range(T):
            n = len(ys); evaluated += n; rows = np.arange(n)
            see, keep = tree.grow(torch.from_numpy(parents))
            Y = torch.from_numpy(ys)
            full = dict(zip(nets, run([partial(net.step, Y[:, -1], i, see, keep) for net in nets.values()], n)))
            for k in plms: full[k] = plms[k].fuse(full[k], Y)
            for k in biases: full[k], states[k] = biases[k].batch_score(Y, states[k], x)
            total = sum(w[k] * v for k, v in full.items())
            ids = torch.topk(total if bs.pre_beam_score_key == 'full' else full[bs.pre_beam_score_key], min(bs.pre_beam_size, bs.n_vocab), -1)[1]
            cand = torch.cat([ids, torch.full((n, 1), eos)], 1)      # the end of the sentence has its own column
            part = {k: v.gather(1, cand).double().numpy() for k, v in full.items()}
            ids, cand = ids.numpy(), cand.numpy()
            for k, c in ctcs.items():
                part[k] = np.concatenate(c.score(rows, ids), 1)
            total = score[:, None] + sum(w[k] * part[k] for k in names)
            total[:, :-1][ids == eos] = -np.inf
            if self.no_loops:
                for h in rows:
                    for t in loop_ends(ys[h, 1:]): total[h, :-1][ids[h] == t] = -np.inf
            for k in rules: total[part[k] <= IMPOSSIBLE / 2] = -np.inf     # a broken rule: not even a finished sentence
            flat = total.reshape(-1); size = beam if fusion is None else max(beam, fusion.K)
            top = np.argpartition(-flat, size - 1)[:size] if len(flat) > size else np.arange(len(flat))
            top = top[np.argsort(-flat[top], kind='stable')]
            top = top[flat[top] > (-np.inf if fusion is None else IMPOSSIBLE / 1e3)]
            if fusion is not None: top = top[flat[top] >= flat[top[0]] - fusion.margin]
            r, col = top // total.shape[1], top % total.shape[1]
            if fusion is not None:
                own = flat[top] - extra[r]                       # everything but the fusion's score
                few = torch.get_num_threads(); torch.set_num_threads(self.cores)     # the LLM is large: it gets every core
                try: new, state = fusion.step(held, list(zip(r.tolist(), cand[r, col].tolist(), own.tolist())))
                finally: torch.set_num_threads(few)
                new = np.asarray(new); pick = np.argsort(-(own + new), kind='stable')[:beam]
                top, r, col, extra = top[pick], r[pick], col[pick], new[pick]
                flat[top] = own[pick] + extra; held = [state(j) for j in pick]
            tokens, gains = cand[r, col], {k: part[k][r, col] for k in names}
            score = flat[top]
            past = {k: past[k][r] + gains[k] for k in names}
            ys = np.concatenate([ys[r], tokens[:, None]], 1)
            if i == T - 1:
                ys = np.concatenate([ys, np.full((len(ys), 1), eos)], 1)
            done = ys[:, -1] == eos
            for j in np.nonzero(done)[0]:
                ended.append(Result(ys[j].tolist(), float(score[j]), {k: float(past[k][j]) for k in names}))
                if fusion is not None: ended[-1].scores['context'] = float(extra[j]); ended[-1].context = held[j]
                m = ys.shape[1]
                best_len[m] = max(best_len.get(m, -math.inf), score[j]); best = max(best, score[j])
                if prune:
                    t = self.text(ys[j])
                    texts[t] = max(texts.get(t, -math.inf), score[j])
                    if len(texts) >= nbest: floor = sorted(texts.values())[-nbest]
                    floor = max(floor, best - self.depth)
            # espnet's end_detect: the best sentences of three lengths in a row are 10 worse than the best one
            if all(best_len.get(i - m, math.inf) - best < -10 for m in range(3)):
                break
            live = np.nonzero(~done & (score > floor))[0]
            if len(live): live = live[score[live] > score[live[0]] - self.margin]
            if not len(live):
                break
            ys, score, parents = ys[live], score[live], r[live]
            past = {k: v[live] for k, v in past.items()}
            if fusion is not None: held, extra = [held[j] for j in live], extra[live]
            for k in ctcs: ctcs[k].advance(parents, tokens[live], gains[k][live])
            for k in states: states[k] = [states[k][a] for a in parents]
        for net in nets.values():
            net.stop()
        self.stats = dict(steps=i + 1, evaluated=evaluated, split=self.split, longest=self.longest)
        return sorted(ended, key=lambda h: -h.score)

    def text(self, ys):
        """Two ways to cut the same words into pieces are one sentence for the caller."""
        if self.token_list is None:
            return tuple(ys[1:-1])
        return ''.join(self.token_list[t] for t in ys[1:] if t != self.bs.eos and t != 0)
