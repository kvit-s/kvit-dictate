"""FLARE's beam search on the shared-tree layers of hush/beam.py: the same sentences and scores as a plain search that
copies every hypothesis's past (tests/test_flare.py keeps one to compare with), for a fraction of the work."""
import math
from types import SimpleNamespace as NS

import torch

from hush.beam import Layer, Network, Tree, loop_ends


def _attention(a):
    """hush/flare.py's attention under the names hush/beam.py uses."""
    return NS(h=a.h, d_k=_out(a.q_proj) // a.h, linear_q=a.q_proj, linear_k=a.k_proj, linear_v=a.v_proj, linear_out=a.out_proj)


def _out(linear):
    return linear.out_features


class FlareNet(Network):
    def __init__(self, dec):
        self.dec, self.norm = dec, dec.layer_norm
        self.layers = [Layer(_attention(l.self_attn), l.self_attn_layer_norm, NS(w_1=l.fc1, w_2=l.fc2), l.final_layer_norm,
                             _attention(l.encoder_attn), l.encoder_attn_layer_norm) for l in dec.layers]
        self.places = torch.zeros(0, 1)

    def embed(self, tokens, pos):
        w = self.dec.embed_tokens.weight
        if pos >= len(self.places):
            from hush.flare import positions
            self.places = positions(0, max(256, 2 * pos), w.shape[1])
        return w[tokens] + self.places[pos]

    def out(self, x):
        return x @ self.dec.embed_tokens.weight.T


@torch.no_grad()
def search(net, enc, beam=20, nbest=10, lenpen=1.0, max_len=None, no_loops=True, eos=2, never=(0, 1, 3)):
    """enc (T, D) -> [(log-probability / pieces ** lenpen, piece ids, log-probability)], best first."""
    max_len = max_len or max(8, len(enc))
    ys, total, parents, done, tree = torch.full((1, 1), eos), torch.zeros(1), torch.zeros(1, dtype=torch.long), [], Tree()
    never = list(never); net.start(enc)
    for step in range(max_len + 1):
        see, keep = tree.grow(parents)
        lp = net.step(ys[:, -1], step, see, keep); lp[:, never] = -math.inf
        if step == max_len:
            end = lp[:, eos].clone(); lp[:] = -math.inf; lp[:, eos] = end
        elif no_loops:
            for h, y in enumerate(ys[:, 1:].numpy()):
                stuck = loop_ends(y) - {eos}
                if stuck: lp[h, list(stuck)] = -math.inf
        cand = total[:, None] + lp; V = cand.shape[1]
        top, idx = cand.flatten().topk(min(2 * beam, cand.numel()))
        row, tok = idx // V, idx % V; fine = torch.isfinite(top); ends = fine & (tok == eos)
        for j in ends[:beam].nonzero()[:, 0].tolist():
            done.append((float(top[j]) / (step + 1) ** lenpen, ys[row[j], 1:].tolist(), float(top[j])))
        live = (fine & ~ends).nonzero()[:beam, 0]
        if len(done) >= beam or not len(live):
            break
        parents, total = row[live], top[live]
        ys = torch.cat((ys[parents], tok[live, None]), 1)
    net.stop()
    return sorted(done, reverse=True)[:nbest]
