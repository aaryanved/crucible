BUILD ?= build
SIM := $(BUILD)/bin/crucible-sim
PY := .venv/bin/python

.PHONY: all engine go test venv py-schema synthetic-suites nuplan nuplan-long model demo demo-data web deploy bench results

all: engine go

engine:
	cmake -S . -B $(BUILD) -DCMAKE_BUILD_TYPE=Release
	cmake --build $(BUILD) -j

go:
	go build -o bin/crucible ./orchestrator/cmd/crucible

test: engine go
	ctest --test-dir $(BUILD) --output-on-failure
	go test ./...
	cd aggregator && ../$(PY) -m pytest -q

venv:
	python3.12 -m venv .venv
	.venv/bin/pip install -q -r aggregator/requirements.txt cma

py-schema:
	flatc --python -o pipelines/fbgen engine/schema/scenario.fbs

synthetic-suites: engine
	$(SIM) gen-suite --out data/suites/synthetic-200 --count 200 --seed-base 1000
	$(SIM) gen-suite --out data/suites/synthetic-1000 --count 1000 --seed-base 100000

# ~2.5 GB of public nuPlan mini-split logs and the Las Vegas map (CC BY-NC-SA 4.0).
nuplan: py-schema
	$(PY) pipelines/nuplan/fetch.py --out data/nuplan
	$(PY) pipelines/nuplan/convert.py --db-dir data/nuplan/db \
	  --map data/nuplan/maps/us-nv-las-vegas-strip.gpkg --out data/suites/nuplan-200 --count 200

# 50 drives of 90 s each from the same logs (the demo's long-drive suite).
nuplan-long: py-schema
	$(PY) pipelines/nuplan/convert.py --db-dir data/nuplan/db \
	  --map data/nuplan/maps/us-nv-las-vegas-strip.gpkg --out data/suites/nuplan-long \
	  --count 50 --seconds 90 --stride 600 --min-progress 150 --max-agents 250

# Retrain the learned planner from scratch (needs `make nuplan` and the training logs).
model: engine py-schema
	$(PY) pipelines/nuplan/fetch.py --out data/nuplan --train
	$(PY) planners/learned/build_model.py

# A small comparison end to end with no dataset download and no database:
# 60 synthetic scenarios, PDM against PDM with an injected perception-latency
# regression, paired statistics in the terminal, and the report + replay in
# the browser at http://localhost:4173.
demo: engine go venv py-schema
	$(SIM) gen-suite --out data/suites/demo-60 --count 60 --seed-base 42000
	$(PY) bench/export_demo.py --suite demo-60 --a pdm --b "pdm:affect=0.5,stale_ms=1500" \
	  --label-b "pdm + 1.5 s perception lag" --title "demo" --top 12 --improved 3
	cd aggregator && ../$(PY) -c "import json; from crucible_agg.compare import format_report; \
	  print(format_report(json.load(open('../web/public/data/flagship.json'))))"
	cd web && npm ci && npm run build && npx vite preview --port 4173

# The public demo dataset: PDM against its high-fidelity configuration under
# a 0.1-core quota and a 30 ms budget. Two comparisons are published — fifty
# 90 s drives to watch, and 200 short scenarios for the statistics.
demo-data: engine go
	$(PY) bench/export_demo.py --docker --record --suite nuplan-long --id flagship \
	  --a pdm --b "pdm:speeds=8,offsets=5,check_substeps=10,check_horizon=8" \
	  --label-a "pdm" --label-b "pdm, high-fidelity search" \
	  --run-args "--isolation process --cpu-cores 0.1 --budget-ms 30" \
	  --top 10 --improved 3 \
	  --title "More search, same compute budget, on 90-second drives"
	$(PY) bench/export_demo.py --docker --record --suite nuplan-200 --id short \
	  --a pdm --b "pdm:speeds=8,offsets=5,check_substeps=10,check_horizon=8" \
	  --label-a "pdm" --label-b "pdm, high-fidelity search" \
	  --run-args "--isolation process --cpu-cores 0.1 --budget-ms 30" \
	  --top 16 --improved 4 \
	  --title "The same regression over 200 short scenarios"

web:
	cd web && npm ci && npm run build

# Publish web/dist to the Vercel project named by CRUCIBLE_VERCEL_PROJECT
# (default: crucible). The build empties dist/, so the project link is made
# again each time; without it Vercel would create a project called "dist".
deploy: web
	cd web/dist && rm -rf .vercel \
	  && vercel link --yes --project $${CRUCIBLE_VERCEL_PROJECT:-crucible} \
	  && vercel deploy --prod --yes

bench:
	$(PY) bench/throughput.py --suite synthetic-1000
	$(PY) bench/throughput.py --suite nuplan-200
	$(PY) bench/budget_sweep.py
	$(PY) bench/budget_sweep.py --planner learned
	$(PY) bench/policies.py
	$(PY) bench/detection.py
	$(PY) bench/determinism.py
	$(PY) bench/falsify.py
	$(PY) bench/suite_latency.py
	$(PY) bench/perf_targets.py
	$(PY) bench/make_results.py

results:
	$(PY) bench/make_results.py
	$(PY) bench/check_readme.py
