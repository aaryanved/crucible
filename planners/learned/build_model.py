"""Reproduce planners/learned/model/planner.onnx from scratch.

    python planners/learned/build_model.py

1. Convert the nuPlan training logs (pipelines/nuplan/fetch.py --train) into
   data/suites/nuplan-train; generate disjoint synthetic training suites.
   None of these scenarios is in any evaluation suite.
2. Behaviour cloning on logged expert frames (crucible-sim features).
3. DAgger: roll the current model out in closed loop, label every visited
   state with the PDM planner's plan (crucible-sim dagger), aggregate,
   retrain. beta (probability of executing the teacher's plan during
   collection) decays 0.5, 0.25, then 0 for four more rounds. A synthetic
   signalised-junction suite is included throughout so the model sees red
   lights in both its training data and its own rollouts.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SIM = os.path.join(ROOT, "build", "bin", "crucible-sim")
PY = sys.executable
DATA = os.path.join(ROOT, "data", "learned")
SUITES = os.path.join(ROOT, "data", "suites")
OUT = os.path.join(ROOT, "planners", "learned", "model")
BETAS = [0.5, 0.25, 0.0, 0.0, 0.0, 0.0]


def sh(*args: str) -> None:
    print("+", " ".join(os.path.relpath(a, ROOT) if a.startswith(ROOT) else a for a in args), flush=True)
    subprocess.run(args, check=True, cwd=ROOT)


def suite(name: str) -> str:
    return os.path.join(SUITES, name)


# Width and epochs were chosen by closed-loop driving on held-out training
# suites, not by validation error: a wider net trained longer collides less
# and covers more ground (see planners/learned/model/training.json).
WIDTH, EPOCHS = 512, 120


def train(data: list[str], out: str) -> None:
    args = [PY, os.path.join(ROOT, "planners", "learned", "train.py"), "--epochs", str(EPOCHS),
            "--width", str(WIDTH), "--out", out]
    for d in data:
        args += ["--data", d]
    sh(*args)


def main() -> None:
    os.makedirs(DATA, exist_ok=True)
    if not os.path.exists(os.path.join(suite("nuplan-train"), "manifest.txt")):
        sh(PY, "pipelines/nuplan/convert.py", "--db-dir", "data/nuplan/train-db",
           "--map", "data/nuplan/maps/us-nv-las-vegas-strip.gpkg", "--out", suite("nuplan-train"),
           "--count", "400", "--stride", "50")
    for name, count, base, cats in (("synthetic-train", 2000, 500000, None), ("synthetic-dagger", 600, 700000, None),
                                    ("signal-train", 300, 800000, "signal_stop")):
        if not os.path.exists(os.path.join(suite(name), "manifest.txt")):
            extra = ["--categories", cats] if cats else []
            sh(SIM, "gen-suite", "--out", suite(name), "--count", str(count), "--seed-base", str(base), *extra)

    bc = [os.path.join(DATA, f"{s}.bin") for s in ("synthetic-train", "nuplan-train", "signal-train")]
    for s, out in zip(("synthetic-train", "nuplan-train", "signal-train"), bc):
        sh(SIM, "features", "--suite-dir", suite(s), "--out", out, "--stride", "1")
    work = os.path.join(DATA, "work")
    train(bc, work)

    aggregate = list(bc)
    for i, beta in enumerate(BETAS, start=1):
        model = os.path.join(DATA, f"it{i - 1}.onnx")
        shutil.copy(os.path.join(work, "planner.onnx"), model)
        for s in ("synthetic-dagger", "nuplan-train", "signal-train"):
            out = os.path.join(DATA, f"dagger-{s}-{i}.bin")
            sh(SIM, "dagger", "--suite-dir", suite(s), "--policy", f"learned:model={model}", "--teacher", "pdm",
               "--beta", str(beta), "--out", out)
            aggregate.append(out)
        train(aggregate, work)

    os.makedirs(OUT, exist_ok=True)
    shutil.copy(os.path.join(work, "planner.onnx"), os.path.join(OUT, "planner.onnx"))
    meta = json.load(open(os.path.join(work, "training.json")))
    meta["dagger_betas"] = BETAS
    meta["teacher"] = "pdm"
    with open(os.path.join(OUT, "training.json"), "w") as f:
        json.dump(meta, f, indent=1)
    print("model ->", os.path.relpath(OUT, ROOT))


if __name__ == "__main__":
    main()
