"""Check that every number quoted in README.md appears in bench/RESULTS.md.

    python bench/check_readme.py

Numbers with a unit or a multiplier in the README (e.g. "553×", "3 µs",
"14.9 s", "0.12", "32%") are extracted from the lines between the
<!-- results --> markers and each must occur verbatim in RESULTS.md.
Exit status 1 lists any that do not.
"""

import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
readme = open(os.path.join(ROOT, "README.md")).read()
results = open(os.path.join(ROOT, "bench", "RESULTS.md")).read()
m = re.search(r"<!-- results -->(.*?)<!-- /results -->", readme, re.S)
if not m:
    sys.exit("README has no <!-- results --> block")
numbers = re.findall(r"\d[\d,]*(?:\.\d+)?\s?(?:×|µs|ms|s\b|KB|MB|%)", m.group(1))
missing = [n for n in numbers if n not in results]
for n in numbers:
    print(("ok      " if n not in missing else "MISSING ") + n)
sys.exit(1 if missing else 0)
