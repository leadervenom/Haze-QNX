"""
timing_table.py - Build the timing table (T, C, D, P) and the baseline vs fixed
comparison from the measured run results.                  Owner: Kesava

Reads, for each mode:
    results/<mode>/alarm.csv     seq,detect_ns,done_ns,latency_us,missed
    results/<mode>/sensor.log    the "[timing] ..." line printed when the sensor stops

Writes results/timing_table.md (paste it into the report) and prints it.

Usage (on Windows, from the repo root, after copying the results off the VM):
    python tools/timing_table.py
    python tools/timing_table.py --results results --out results/timing_table.md
"""
import argparse
import csv
import re
import statistics
from pathlib import Path

DEADLINE_US = 20_000          # HAZE_ALARM_DEADLINE_NS in common/msg.h
MODES = ("baseline", "fixed")


def read_alarm_csv(path: Path) -> list[dict]:
    if not path.exists():
        return []
    with path.open(newline="", encoding="utf-8", errors="replace") as f:
        rows = []
        for r in csv.DictReader(f):
            try:
                rows.append({"latency_us": int(r["latency_us"]), "missed": int(r["missed"])})
            except (KeyError, TypeError, ValueError):
                continue      # skip a half-written last line
        return rows


def read_timing_line(path: Path) -> dict:
    """Parse '[timing] mode=fixed sensor_max_us=12 ...' into a dict of ints."""
    if not path.exists():
        return {}
    found = {}
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("[timing]"):
            found = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", line)}
    return found


def pct(values: list[int], p: float) -> int:
    if not values:
        return 0
    s = sorted(values)
    return s[min(len(s) - 1, int(round(p / 100 * (len(s) - 1))))]


def fmt_ms(us) -> str:
    return "-" if us is None else f"{us / 1000:.3f} ms"


def summarise(results: Path, mode: str) -> dict:
    rows = read_alarm_csv(results / mode / "alarm.csv")
    timing = read_timing_line(results / mode / "sensor.log")
    lat = [r["latency_us"] for r in rows]
    misses = sum(r["missed"] for r in rows)
    return {
        "events": len(rows),
        "misses": misses,
        "miss_pct": 100 * misses / len(rows) if rows else 0.0,
        "lat_min": min(lat) if lat else None,
        "lat_avg": int(statistics.mean(lat)) if lat else None,
        "lat_p99": pct(lat, 99) if lat else None,
        "lat_max": max(lat) if lat else None,
        "timing": timing,
    }


def build(results: Path) -> str:
    s = {m: summarise(results, m) for m in MODES}
    fx = s["fixed"]["timing"]

    def c(key):
        v = fx.get(key)
        return fmt_ms(v) if v is not None else "see .kev trace"

    out = []
    out.append("## Timing parameters (T, C, D, P)\n")
    out.append("C is the largest execution time measured in the **fixed** run (1-CPU QNX VM, "
               "CLOCK_MONOTONIC). Higher P = more urgent (QNX SCHED_FIFO).\n")
    out.append("| Task | Thread / process | T (period) | C (measured max) | D (deadline) | P |")
    out.append("|---|---|---|---|---|---|")
    out.append(f"| Alarm + actuator | sensor: alarm | sporadic, min 100 ms | {c('alarm_exec_max_us')} | 20 ms | 50 |")
    out.append("| Watchdog | sensor: watchdog | 500 ms | see .kev trace | 500 ms | 45 |")
    out.append(f"| Sensor read + filter + buffer | sensor: sensor | 100 ms | {c('sensor_max_us')} | 100 ms | 40 |")
    out.append(f"| Send to broker (IPC round trip) | sensor -> broker | 100 ms | {c('ipc_max_us')} | 100 ms | 35 |")
    out.append("| CPU hog (test load only) | faultinject | one-off, 30 s | 30 s | - | 25 |")
    out.append(f"| Reporter | sensor: reporter | 1000 ms | {c('reporter_max_us')} | 1000 ms | 10 |")
    out.append("| Telemetry JSON/UDP | telemetry | 1000 ms | see .kev trace | 1000 ms | 10 |")
    out.append("")
    out.append(f"End-to-end alarm response (reading taken -> actuator done), worst case in the fixed run: "
               f"**{fmt_ms(s['fixed']['lat_max'])}** against D = 20 ms.\n")

    out.append("## Baseline vs fixed (same stress: CPU hog + forged messages)\n")
    out.append("| Measure | Baseline (no fix) | Fixed (QNX fix) |")
    out.append("|---|---|---|")
    b, f = s["baseline"], s["fixed"]
    out.append(f"| Alarm events | {b['events']} | {f['events']} |")
    out.append(f"| Deadline misses (> 20 ms) | {b['misses']} ({b['miss_pct']:.2f} %) | "
               f"{f['misses']} ({f['miss_pct']:.2f} %) |")
    for label, key in (("Alarm latency min", "lat_min"), ("Alarm latency average", "lat_avg"),
                       ("Alarm latency 99th percentile", "lat_p99"), ("Alarm latency max", "lat_max")):
        out.append(f"| {label} | {fmt_ms(b[key])} | {fmt_ms(f[key])} |")
    for label, key in (("Torn reads (race condition)", "torn"), ("Lost readings", "lost")):
        out.append(f"| {label} | {b['timing'].get(key, '-')} | {f['timing'].get(key, '-')} |")
    out.append(f"| Reporter worst run time | {fmt_ms(b['timing'].get('reporter_max_us'))} | "
               f"{fmt_ms(f['timing'].get('reporter_max_us'))} |")
    out.append("")

    missing = [f"{m}/{n}" for m in MODES for n in ("alarm.csv", "sensor.log")
               if not (results / m / n).exists()]
    if missing:
        out.append("> Missing input files: " + ", ".join(missing))
    return "\n".join(out) + "\n"


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--results", default="results", help="folder holding baseline/ and fixed/")
    ap.add_argument("--out", default="results/timing_table.md")
    args = ap.parse_args()

    text = build(Path(args.results))
    Path(args.out).write_text(text, encoding="utf-8")
    print(text)
    print(f"written to {args.out}")


if __name__ == "__main__":
    main()
