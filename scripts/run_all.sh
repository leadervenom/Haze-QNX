#!/bin/sh
# run_all.sh - start the whole system on the QNX VM, in the agreed order:
#   broker -> sensor -> telemetry -> (faultinject with --stress)
# and record a kernel event trace (.kev) for the QNX System Profiler.
#                                             Owners: Sai (start order), Mahathevan (stress, trace)
#
# Usage (on the VM, as root, from the folder holding the binaries):
#   sh run.sh baseline <windows-ip> [--stress] [seconds]
#   sh run.sh fixed    <windows-ip> [--stress] [seconds]
#
#   seconds   run this long, then stop everything and print a summary
#             (default 0 = keep running until: slay broker sensor telemetry faultinject)
#
# Example used for the results:  sh run.sh baseline 192.168.56.1 --stress 120
#
# Output in /tmp/haze_<mode>/ (old results for that mode are deleted first):
#   alarm.csv  sensor.log  broker.log  telemetry.log  faultinject.log  trace.kev
#
# Copy the binaries over first (scripts/deploy.bat or scripts/deploy.sh from Windows),
# and copy the results back with scripts/collect.bat.

MODE=${1:-baseline}
HOST=${2:?usage: run.sh baseline|fixed <windows-ip> [--stress] [seconds]}
STRESS=$3
DURATION=${4:-0}

HOG_SECS=30          # CPU hog length (faultinject --hog)
HOG_DELAY=3          # start the stress this long after telemetry
TRACE_SECS=20        # kernel trace length; starts with the hog, so it covers the inversion

case "$MODE" in
    baseline|fixed) ;;
    *) echo "mode must be baseline or fixed"; exit 1 ;;
esac

OUT=/tmp/haze_$MODE
rm -rf "$OUT"
mkdir -p "$OUT"

# Leftovers from an earlier run would hold the names / port: stop them quietly.
slay broker sensor telemetry faultinject tracelogger > /dev/null 2>&1
sleep 1

./broker                                       > "$OUT/broker.log"    2>&1 &
sleep 1
./sensor --mode "$MODE" --csv "$OUT/alarm.csv" > "$OUT/sensor.log"    2>&1 &
sleep 1
./telemetry --mode "$MODE" --host "$HOST"      > "$OUT/telemetry.log" 2>&1 &

echo "running in $MODE mode, logs in $OUT"

if [ "$STRESS" = "--stress" ]; then
    sleep $HOG_DELAY

    # Kernel event trace for the System Profiler. Start it just before the hog so
    # the trace shows the alarm thread blocked on the mutex (baseline) or the
    # reporter boosted by priority inheritance (fixed).
    #   -w  wide mode: full detail (thread states, priorities, mutex events)
    #   -n 0 -s N  no buffer limit, stop after N seconds
    if command -v tracelogger > /dev/null 2>&1; then
        tracelogger -w -n 0 -s $TRACE_SECS -f "$OUT/trace.kev" > "$OUT/tracelogger.log" 2>&1 &
        echo "kernel trace: $TRACE_SECS s -> $OUT/trace.kev"
        sleep 1
    else
        echo "WARNING: tracelogger not found on this image - no .kev trace."
        echo "         Use Momentics: Target Navigator > right-click vm1 > Log Kernel Events."
    fi

    # Every forgery kind, twice each (magic, checksum, token, replay, sensor).
    ./faultinject --hog $HOG_SECS --forge all --count 10 > "$OUT/faultinject.log" 2>&1 &
    echo "stress: CPU hog ${HOG_SECS} s at P25 + 10 forged messages"
fi

if [ "$DURATION" -gt 0 ] 2>/dev/null; then
    echo "running for $DURATION s ..."
    sleep "$DURATION"
    slay broker sensor telemetry faultinject > /dev/null 2>&1
    sleep 2     # let the sensor write its [timing] summary line
    echo
    echo "===== $MODE summary ====="
    grep "\[timing\]" "$OUT/sensor.log"
    grep "forged messages blocked" "$OUT/faultinject.log" 2>/dev/null
    echo "alarm events: $(($(wc -l < "$OUT/alarm.csv") - 1)),  deadline misses: $(grep -c ',1$' "$OUT/alarm.csv")"
    if [ -f "$OUT/trace.kev" ]; then
        ls -l "$OUT/trace.kev"
    fi
    echo "copy to Windows with: scripts\\collect.bat"
else
    echo "stop with: slay broker sensor telemetry faultinject"
fi