"""Train the learned planner by imitation and export it to ONNX.

    python planners/learned/train.py --data data/learned/nuplan-train.bin [--data more.bin] \
        --out planners/learned/model

Data files come from `crucible-sim features` (see features.hpp for the
layout). The model is a 3-layer MLP from the 228 ego-frame features to 16
future waypoints at 0.5 s spacing, in route coordinates (arc length along
the route, lateral offset). Validation holds out whole scenarios
(10%), so windows from the same drive never land on both sides of the split.
"""

from __future__ import annotations

import argparse
import json
import os
import struct
import time

import numpy as np
import torch
from torch import nn


def load(path: str):
    with open(path, "rb") as f:
        magic, n, nf, nt = struct.unpack("<4I", f.read(16))
        assert magic == 0x54465243, "not a crucible feature file"
        x = np.frombuffer(f.read(n * nf * 4), dtype=np.float32).reshape(n, nf)
        y = np.frombuffer(f.read(n * nt * 4), dtype=np.float32).reshape(n, nt)
        g = np.frombuffer(f.read(n * 4), dtype=np.uint32)
    return x, y, g


class Planner(nn.Module):
    def __init__(self, nf: int, nt: int, width: int = 256):
        super().__init__()
        self.net = nn.Sequential(nn.Linear(nf, width), nn.GELU(), nn.Linear(width, width), nn.GELU(),
                                 nn.Linear(width, width), nn.GELU(), nn.Linear(width, nt))

    def forward(self, x):
        return self.net(x)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", action="append", required=True)
    ap.add_argument("--out", default="planners/learned/model")
    ap.add_argument("--epochs", type=int, default=60)
    ap.add_argument("--width", type=int, default=256)
    ap.add_argument("--seed", type=int, default=7)
    args = ap.parse_args()
    torch.manual_seed(args.seed)
    rng = np.random.default_rng(args.seed)

    xs, ys, gs, off = [], [], [], 0
    for p in args.data:
        x, y, g = load(p)
        xs.append(x); ys.append(y); gs.append(g.astype(np.int64) + off)
        off += int(g.max()) + 1
    x, y, g = np.concatenate(xs), np.concatenate(ys), np.concatenate(gs)
    groups = np.unique(g)
    val_groups = set(rng.choice(groups, size=max(1, len(groups) // 10), replace=False).tolist())
    val = np.array([gi in val_groups for gi in g])
    xt, yt = torch.from_numpy(x[~val]), torch.from_numpy(y[~val])
    xv, yv = torch.from_numpy(x[val]), torch.from_numpy(y[val])
    print(f"{len(xt)} train / {len(xv)} val samples, {x.shape[1]} features")

    model = Planner(x.shape[1], y.shape[1], width=args.width)
    opt = torch.optim.AdamW(model.parameters(), lr=1e-3, weight_decay=1e-4)
    sched = torch.optim.lr_scheduler.CosineAnnealingLR(opt, T_max=args.epochs)
    # Later waypoints matter less for the next control cycle.
    w = torch.linspace(1.5, 0.5, y.shape[1] // 2).repeat_interleave(2)
    t0 = time.time()
    for ep in range(args.epochs):
        model.train()
        perm = torch.randperm(len(xt))
        for i in range(0, len(xt), 512):
            b = perm[i:i + 512]
            loss = ((model(xt[b]) - yt[b]).abs() * w).mean()
            opt.zero_grad()
            loss.backward()
            opt.step()
        sched.step()
        if ep % 10 == 9 or ep == args.epochs - 1:
            model.eval()
            with torch.no_grad():
                # Targets are (arc length / 50, lateral offset / 5): back to metres.
                err = (model(xv) - yv).reshape(len(xv), -1, 2) * torch.tensor([50.0, 5.0])
                ade = err.norm(dim=-1).mean().item()
                fde = err[:, -1].norm(dim=-1).mean().item()
            print(f"epoch {ep + 1}: val ADE {ade:.2f} m, FDE@8s {fde:.2f} m")

    os.makedirs(args.out, exist_ok=True)
    onnx_path = os.path.join(args.out, "planner.onnx")
    model.eval()
    torch.onnx.export(model, torch.zeros(1, x.shape[1]), onnx_path, input_names=["features"],
                      output_names=["waypoints"], opset_version=17, dynamo=False)
    meta = {"train_samples": len(xt), "val_samples": len(xv), "features": int(x.shape[1]), "epochs": args.epochs,
            "val_ade_m": ade, "val_fde_8s_m": fde, "train_seconds": time.time() - t0, "seed": args.seed,
            "width": args.width, "data": [os.path.basename(p) for p in args.data],
            "params": sum(p.numel() for p in model.parameters())}
    with open(os.path.join(args.out, "training.json"), "w") as f:
        json.dump(meta, f, indent=1)
    print(json.dumps(meta))


if __name__ == "__main__":
    main()
