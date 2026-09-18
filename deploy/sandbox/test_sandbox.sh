#!/bin/sh
# Sandbox acceptance test. Runs inside the worker image with the docker
# socket mounted, --ipc=shareable and CRUCIBLE_ENGINE_CONTAINER set to the
# container's own name, with a suite mounted at /suite. Each check prints
# one line; any failure exits non-zero.
set -u
S=/suite/$(head -1 /suite/manifest.txt)
IMG=${PLANNER_IMAGE:-crucible-planner:dev}
SEC=/etc/crucible/seccomp-planner.json
fail=0

field() { grep -o "\"$1\":\"[a-z0-9_]*\"" | head -1 | cut -d'"' -f4; }
run() { crucible-sim run --scenario "$S" --json --image "$IMG" --seccomp "$SEC" "$@" 2>/dev/null; }
check() {  # name expected actual
  if [ "$2" = "$3" ]; then echo "ok    $1 ($3)"; else echo "FAIL  $1: expected '$2' got '$3'"; fail=1; fi
}

# Escape attempts are all denied inside the sandbox (and succeed outside it).
check "probe outside sandbox crashes" planner_crash "$(run --planner probe --isolation process | field fault)"
check "probe inside sandbox is contained" "" "$(run --planner probe --isolation container | field fault)"
# Sandboxing does not change results.
a=$(run --planner pdm --isolation process | field fingerprint)
b=$(run --planner pdm --isolation container --cpu-cores 1 --mem-mb 512 | field fingerprint)
check "same fingerprint in and out of the sandbox" "$a" "$b"
# Hard wall-clock kill reaches into the container.
check "hung planner is killed" planner_timeout "$(run --planner sleep:ms=-1 --isolation container --hard-kill-ms 300 | field fault)"
# Container memory limit is enforced and reported.
check "OOM is detected" planner_oom "$(run --planner hog:mb=48 --isolation container --mem-mb 128 | field fault)"
# No sandbox containers are left behind.
left=$(docker ps -aq --filter name=crucible-planner | wc -l | tr -d ' ')
check "no leftover planner containers" 0 "$left"
exit $fail
