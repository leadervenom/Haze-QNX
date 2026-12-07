#!/bin/sh
# run_all.sh - start the whole system on the QNX VM, in the agreed order:
#   broker -> sensor -> telemetry -> (faultinject, by hand or with --stress)
#
# Usage (on the VM, from the folder holding the binaries):
#   sh run_all.sh baseline <windows-ip> [--stress]
#   sh run_all.sh fixed    <windows-ip> [--stress]
#
# Stop everything with:  slay broker sensor telemetry faultinject
#
# Copy the binaries over first with scripts/deploy.sh (from Windows).

MODE=${1:-baseline}
HOST=${2:?usage: run_all.sh baseline|fixed <windows-ip> [--stress]}
STRESS=$3
OUT=/tmp/haze_$MODE
mkdir -p "$OUT"

./broker                                   > "$OUT/broker.log"    2>&1 &
sleep 1
./sensor --mode "$MODE" --csv "$OUT/alarm.csv" > "$OUT/sensor.log" 2>&1 &
sleep 1
./telemetry --mode "$MODE" --host "$HOST"  > "$OUT/telemetry.log" 2>&1 &

if [ "$STRESS" = "--stress" ]; then
    sleep 3
    ./faultinject --hog 30 --forge magic --count 10 > "$OUT/faultinject.log" 2>&1 &
fi

echo "running in $MODE mode, logs in $OUT"
echo "TODO(Mahathevan): add 'tracelogger' here to capture the .kev kernel trace"
