#!/usr/bin/env bash
# Runs the four scheduling modes ROUNDS times each on the Pi, rotating the
# order every round so no mode always runs first after a cold boot.
#
#   PI=vanshika@rpi4-freertos tools/bench_matrix.sh results/2026-12-04/bench
#   ONLY="baseline" ROUNDS=1 ...   runs just those modes (first check on hardware)
#
# A failed run is recorded in <out>/failures.txt and the matrix goes on.
set -uo pipefail

OUT="${1:?usage: $0 <out-dir>}"
ROUNDS="${ROUNDS:-5}"
HERE="$(cd "$(dirname "$0")" && pwd)"
IMAGES="$HERE/../FreeRTOS/Demo/CORTEX_A72_64-bit_Raspberrypi4/uart/ramlog-images"
read -r -a MODES <<< "${ONLY:-baseline ceiling threshold suspend}"
mkdir -p "$OUT"
shasum -a 256 "$IMAGES"/benchmark-*-ramlog.img > "$OUT/images.sha256"

for ((r = 1; r <= ROUNDS; r++)); do
  for ((i = 0; i < ${#MODES[@]}; i++)); do
    m="${MODES[$(((i + r - 1) % ${#MODES[@]}))]}"
    log="$OUT/$m-r$r.log"
    [[ -s "$log" ]] && { echo "skip $log (already there)"; continue; }
    echo "=== round $r: $m ($(date +%H:%M:%S))"
    "$HERE/pi_run.sh" log "$IMAGES/benchmark-$m-ramlog.img" "$log" 2> >(tee -a "$OUT/runner-stderr.txt" >&2)
    rc=$?
    if (( rc != 0 )); then
      echo "$(date +%F' '%T) $m r$r failed rc=$rc" | tee -a "$OUT/failures.txt"
      # rc 3: the Pi did not come back to Linux. Every later run would fail
      # too, so stop here; rerunning the script skips logs already saved.
      (( rc == 3 )) && { echo "Pi unreachable, stopping the matrix"; exit 3; }
    fi
  done
done
python3 "$HERE/analyze_benchmark.py" "$OUT"/*-r*.log --output "$OUT/summary.csv" && cat "$OUT/summary.csv"
