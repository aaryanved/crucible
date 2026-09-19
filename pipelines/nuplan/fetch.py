"""Fetch a subset of the public nuPlan v1.1 mini split plus one city map.

Usage: python pipelines/nuplan/fetch.py --out data/nuplan [--logs N] [--city us-nv-las-vegas-strip]

Only the selected members are downloaded (HTTP range reads into the remote
zip), about 2.5 GB for the default selection. nuPlan is licensed CC BY-NC-SA
4.0; see docs/decisions/0005.
"""

from __future__ import annotations

import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(__file__))
from remote_zip import extract, open_remote_zip  # noqa: E402

# Mini-split logs used for the default converted suite (all Las Vegas).
DEFAULT_LOGS = [
    "2021.06.03.12.02.06_veh-35_00233_00609",
    "2021.06.09.12.39.51_veh-26_01943_02303",
    "2021.06.08.14.35.24_veh-26_02555_03004",
    "2021.06.14.18.33.41_veh-35_03901_04264",
    "2021.07.16.20.45.29_veh-35_01095_01486",
    "2021.05.12.23.36.44_veh-35_01133_01535",
    "2021.06.28.15.02.02_veh-38_02398_02848",
    "2021.06.09.17.23.18_veh-38_00773_01140",
    "2021.06.14.16.48.02_veh-12_04978_05337",
    "2021.06.09.11.54.15_veh-12_04366_04810",
]
# Disjoint logs used only to train the learned planner (no overlap with the
# evaluation suite above).
TRAIN_LOGS = [
    "2021.06.07.12.54.00_veh-35_01843_02314",
    "2021.07.16.18.19.22_veh-35_00440_00858",
    "2021.07.09.20.59.12_veh-38_01208_01692",
    "2021.06.14.17.26.26_veh-38_04544_04920",
    "2021.07.16.18.06.21_veh-38_03231_03712",
    "2021.06.14.18.42.45_veh-12_03445_03902",
    "2021.06.09.14.03.17_veh-12_02584_02970",
    "2021.06.14.16.32.09_veh-35_05038_05402",
    "2021.05.12.22.00.38_veh-35_01008_01518",
    "2021.06.28.16.29.11_veh-38_03263_03766",
]
MAPS = {
    "us-nv-las-vegas-strip": "maps/us-nv-las-vegas-strip/9.15.1915/map.gpkg",
    "us-pa-pittsburgh-hazelwood": "maps/us-pa-pittsburgh-hazelwood/9.17.1937/map.gpkg",
    "us-ma-boston": "maps/us-ma-boston/9.12.1817/map.gpkg",
    "sg-one-north": "maps/sg-one-north/9.17.1964/map.gpkg",
}


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="data/nuplan")
    ap.add_argument("--logs", type=int, default=len(DEFAULT_LOGS))
    ap.add_argument("--city", default="us-nv-las-vegas-strip")
    ap.add_argument("--train", action="store_true", help="fetch the training logs into <out>/train-db")
    args = ap.parse_args()
    os.makedirs(os.path.join(args.out, "db"), exist_ok=True)
    os.makedirs(os.path.join(args.out, "maps"), exist_ok=True)

    map_dest = os.path.join(args.out, "maps", f"{args.city}.gpkg")
    if not os.path.exists(map_dest):
        print(f"fetching map {args.city}", flush=True)
        extract(open_remote_zip("nuplan-maps-v1.0.zip"), MAPS[args.city], map_dest + ".part")
        os.rename(map_dest + ".part", map_dest)

    mini = open_remote_zip("nuplan-v1.1_mini.zip")
    logs, sub = (TRAIN_LOGS, "train-db") if args.train else (DEFAULT_LOGS[: args.logs], "db")
    os.makedirs(os.path.join(args.out, sub), exist_ok=True)
    for name in logs:
        dest = os.path.join(args.out, sub, name + ".db")
        if os.path.exists(dest):
            continue
        print(f"fetching {name}", flush=True)
        extract(mini, f"data/cache/mini/{name}.db", dest + ".part")
        os.rename(dest + ".part", dest)
    print("done", flush=True)


if __name__ == "__main__":
    main()
