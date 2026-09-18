BUILD ?= build
SIM := $(BUILD)/engine/cli/crucible-sim
PY := .venv/bin/python

.PHONY: all engine test py-schema venv nuplan synthetic-suites

all: engine

engine:
	cmake -S . -B $(BUILD) -DCMAKE_BUILD_TYPE=Release
	cmake --build $(BUILD) -j

test: engine
	ctest --test-dir $(BUILD) --output-on-failure

venv:
	python3.12 -m venv .venv
	.venv/bin/pip install -q -r aggregator/requirements.txt

py-schema:
	flatc --python -o pipelines/fbgen engine/schema/scenario.fbs

synthetic-suites: engine
	$(SIM) gen-suite --out data/suites/synthetic-200 --count 200 --seed-base 1000
	$(SIM) gen-suite --out data/suites/synthetic-1000 --count 1000 --seed-base 100000

nuplan: py-schema
	$(PY) pipelines/nuplan/fetch.py --out data/nuplan
	$(PY) pipelines/nuplan/convert.py --db-dir data/nuplan/db \
	  --map data/nuplan/maps/us-nv-las-vegas-strip.gpkg --out data/suites/nuplan-200 --count 200
