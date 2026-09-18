"""python -m crucible_agg <command>

  compare --a RUN --b RUN [--save ID] [--json FILE] [--resamples N]
  compare --jsonl-a FILE --jsonl-b FILE          (engine --json output, no database)
  smoke   --runs R1,R2,... --k N --from SUITE_DIR --out SUITE_DIR
"""

from __future__ import annotations

import argparse
import os
import sys

from . import data
from .compare import compare, format_report, to_json
from .sensitivity import sensitivity, smoke_suite


def main() -> None:
    ap = argparse.ArgumentParser(prog="crucible_agg")
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("compare")
    c.add_argument("--a")
    c.add_argument("--b")
    c.add_argument("--jsonl-a")
    c.add_argument("--jsonl-b")
    c.add_argument("--save", help="store the report in Postgres under this comparison id")
    c.add_argument("--json", help="write the full report here")
    c.add_argument("--resamples", type=int, default=10_000)
    c.add_argument("--quiet", action="store_true")
    s = sub.add_parser("smoke")
    s.add_argument("--runs", required=True)
    s.add_argument("--k", type=int, default=40)
    s.add_argument("--from", dest="src", required=True)
    s.add_argument("--out", required=True)
    args = ap.parse_args()

    if args.cmd == "compare":
        if args.jsonl_a:
            ra, rb = data.load_jsonl(args.jsonl_a), data.load_jsonl(args.jsonl_b)
            meta = {}
        else:
            ra, rb = data.load_run(args.a), data.load_run(args.b)
            meta = {"run_a": data.run_meta(args.a), "run_b": data.run_meta(args.b)}
        rep = compare(ra, rb, resamples=args.resamples)
        rep.update(meta)
        if args.save:
            rep["id"] = args.save
            data.save_comparison(args.save, args.a, args.b, rep)
        if args.json:
            with open(args.json, "w") as f:
                f.write(to_json(rep))
        if not args.quiet:
            print(format_report(rep))
        sys.exit(0)

    if args.cmd == "smoke":
        runs = [data.load_run(r) for r in args.runs.split(",")]
        chosen = smoke_suite(runs, args.k)
        sens = sensitivity(runs)
        os.makedirs(args.out, exist_ok=True)
        rel = os.path.relpath(args.src, args.out)
        with open(os.path.join(args.out, "manifest.txt"), "w") as f:
            for sid in chosen:
                f.write(f"{rel}/{sid}.crsc\n")
        for sid in chosen[:10]:
            print(f"{sens[sid]:10.3f}  {sid}")
        print(f"smoke suite of {len(chosen)} scenarios -> {args.out}")


if __name__ == "__main__":
    main()
