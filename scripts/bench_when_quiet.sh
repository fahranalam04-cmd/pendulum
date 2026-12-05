#!/usr/bin/env bash
# Runs the benchmark set and then the ablation, each as soon as the machine
# is quiet, and each under the machine's benchmark lock. Meant to be started
# once and left alone (overnight, on a laptop someone else is using): it
# waits for hours if it has to, never measures on a busy machine, and keeps
# a status file so that anyone can see what it is doing.
#
#   scripts/bench_when_quiet.sh <state-dir> [hours-to-wait, default 14]
#
# Run it from the checkout whose build is to be measured (it uses
# ./build/pendulum and writes ./reports/benchmarks.json and ablation.json).
# The baselines come from the environment: WASM3, IWASM_CLASSIC, IWASM_FAST,
# WASMI, and wasmtime on PATH.
#
# In <state-dir>:
#   status.json     what is happening now (written by scripts/bench.py)
#   benchmarks.log, ablation.log
#   pid             the running instance; a second start does nothing
#   done            written at the end, with both exit codes
set -u
state="${1:?state directory}"
hours="${2:-14}"
mkdir -p "$state"
if [ -f "$state/pid" ] && kill -0 "$(cat "$state/pid")" 2>/dev/null; then
  echo "already running as process $(cat "$state/pid"); see $state/status.json"
  exit 0
fi
echo $$ > "$state/pid"
rm -f "$state/done"
trap 'rm -f "$state/pid"' EXIT

run() {  # run <name> <extra bench.py arguments...>
  local name="$1"
  shift
  python -I scripts/bench.py --pendulum build/pendulum --status-file "$state/status.json" \
    --quiet-wait-hours "$hours" --if-never-quiet abort "$@" > "$state/$name.log" 2>&1
}

run benchmarks
set_rc=$?
abl_rc=skipped
if [ "$set_rc" = 0 ]; then
  run ablation --ablation
  abl_rc=$?
fi
echo "benchmarks=$set_rc ablation=$abl_rc finished=$(date -Is)" > "$state/done"
