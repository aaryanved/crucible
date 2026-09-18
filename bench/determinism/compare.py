"""Compare digests produced by digest.py on several platforms; exit 1 on any
disagreement and name the first diverging scenarios."""

import json
import sys


def main() -> None:
    runs = [json.load(open(p)) for p in sys.argv[1:]]
    if len(runs) < 2:
        sys.exit("need at least two digest files")
    ref = runs[0]
    ok = True
    print(f"{'platform':<24} {'machine':<10} {'scenarios':>9}  digest")
    for r in runs:
        print(f"{r['label']:<24} {r['machine']:<10} {r['scenarios']:>9}  {r['digest'][:16]}")
        if r["digest"] != ref["digest"]:
            ok = False
            diff = [s for s, f in r["fingerprints"].items() if ref["fingerprints"].get(s) != f]
            print(f"  MISMATCH vs {ref['label']}: {len(diff)} scenarios, e.g. {diff[:5]}")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
