"""Hush. Set before PyTorch loads: threads that wait for each other sleep instead of spinning. When other programs hold
cores, spinning threads keep the one they wait for from running: beside two busy programs a training step took 20 s
instead of 1.1 on 4 cores (2.1 this way); on an idle machine it costs training a fifth, reading nothing measurable
(docs/research/r6_speed.md). OMP_WAIT_POLICY=ACTIVE in the environment brings the spinning back."""
import os

os.environ.setdefault('OMP_WAIT_POLICY', 'PASSIVE')
