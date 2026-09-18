"""Reduce `crucible-sim run --json` output to a suite fingerprint digest.

    crucible-sim run --suite-dir S --planner pdm --repeat 3 --json | python digest.py --label linux-debian > out.json

The digest is sha256 over the sorted (scenario_id, fingerprint) pairs; two
platforms agree iff every scenario's rolling state fingerprint agrees.
"""

import argparse
import hashlib
import json
import platform
import sys


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--label", required=True)
    args = ap.parse_args()
    pairs = sorted((r["scenario_id"], r["fingerprint"]) for r in map(json.loads, sys.stdin) if r.get("scenario_id"))
    digest = hashlib.sha256("".join(a + b for a, b in pairs).encode()).hexdigest()
    json.dump({"label": args.label, "machine": platform.machine(), "scenarios": len(pairs), "digest": digest,
               "fingerprints": dict(pairs)}, sys.stdout)
    print()


if __name__ == "__main__":
    main()
