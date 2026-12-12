# Haze Early-Warning on QNX

SCSE 3143 assignment. Team: Sai Vajhra (lead), Kesava, Mahathevan.

A fake haze sensor produces PM2.5 readings. A security broker checks every message, and an
alarm thread reacts within a 20 ms deadline (Normal / Warning / Danger). We run it once with
two timing problems switched on (priority inversion and a race condition), then with the QNX
fixes switched on (`--mode baseline | fixed`), and compare the logged timings.

Design documents: [`Information/`](Information/).

## Layout

| Folder | What | Owner |
|---|---|---|
| `common/` | `msg.h` (shared message format, security checks), `haze_util.h` (priorities, `--mode`, time, threads), `qnx.mk` (shared build rules) | Sai |
| `broker/` | Program 2: security broker (P35) | Sai |
| `sensor/` | Program 1: sensor (P40), alarm (P50), watchdog (P45), reporter (P10), ring buffer | Kesava |
| `telemetry/` | Program 3: counters → JSON → UDP (P10) | Mahathevan |
| `faultinject/` | Test tool: CPU hog (P25) + forged messages | Mahathevan |
| `dashboard/` | Host-side displays: `dashboard.py` (simple UDP console), `web/` (C++ web dashboard) | Mahathevan |
| `tools/broker_ping/` | Broker integration test: 1 valid + 1 of each forgery | Sai |
| `scripts/` | `deploy.sh` (copy to VM), `run_all.sh` (start in order on VM) | Sai / Mahathevan |
| `results/` | `baseline/`, `fixed/` CSVs and logs, `traces/` `.kev` kernel traces | Mahathevan |
| `sandbox/hello_cpp/` | The original Hello World project (reference only) | — |

`TODO(name)` comments in the code mark the work each person still owns.

## Data flow

```
sensor thread --(1) write--> ring buffer <--(4) read-- alarm thread
     |                            ^                        ^
     |(2) MsgSend                 |(5) slow read           |(3) MsgSendPulse
     v                            |                        |
   broker  <--(8) forged msgs-- faultinject      reporter  |
     |  \______________________________________________ ___/
     |(6) MsgSend get counters
  telemetry --(7) UDP JSON--> dashboard.py / dashboard_web.exe (Windows)
```

## Web dashboard (`dashboard/web`, C++)

The C++ web dashboard replaces the console print-out for the demo: it receives the
same UDP JSON from `telemetry` and serves a live website with the PM2.5 gauge,
history chart, alarm-event timeline, baseline-vs-fixed comparison, broker security
counters and a raw-JSON inspector, refreshing every 2 s.

Build (no dependencies beyond g++/MSVC and Winsock):

```
cd dashboard/web
g++ -O2 -std=c++17 -Wall -o dashboard_web.exe dashboard_web.cpp -lws2_32
```

Run on Windows *before* starting telemetry on the VM:

```
dashboard_web.exe [--udp-port 5005] [--http-port 8080] [--log results/baseline/telemetry.jsonl]
```

Then open `http://localhost:8080` (use `--http-port 8081` if 8080 is reserved by
another service). Both run modes can be watched live: telemetry started with
`--mode baseline` fills the BASELINE card, `--mode fixed` fills the FIXED card,
and the comparison table shows the delta between the two runs.

## Build (Windows)

Open a terminal with the QNX environment loaded (`C:\Users\<you>\qnx800\qnxsdp-env.bat`,
or `source qnxsdp-env.sh` in Git Bash), then from the repo root:

```
make                  # all programs, x86_64 debug
make broker           # one program
make clean
```

Binaries go to `<program>/build/x86_64-debug/`. In VS Code, the **QNX: build debug** task runs
the same thing and the launch configs upload and run each program on the VM.

## Run (QNX VM, 1 CPU)

Order: broker → sensor → telemetry → faultinject.

```
# on Windows
python dashboard/dashboard.py --log results/baseline/telemetry.jsonl
sh scripts/deploy.sh <vm-ip>

# on the VM
cd /tmp/haze
./broker &
./broker_ping                      # expect 6/6 checks passed
sh run_all.sh baseline <windows-vmnet-ip> --stress
slay broker sensor telemetry faultinject
sh run_all.sh fixed    <windows-vmnet-ip> --stress
```

VMware does not use `10.0.2.2`: use the Windows host's VMware adapter IP (`ipconfig`, VMnet8).

## Message and security checks (`common/msg.h`)

`magic | sensor_id | seq | timestamp_ns | pm25 | token | checksum`

The broker rejects and counts a message when: size/type is wrong, magic is wrong, the
checksum (FNV-1a over all fields) does not match, the token (hash of seq + shared secret) is
wrong, sensor_id is out of range, or seq does not increase (replay).

## Baseline vs fixed

| Problem | Baseline | Fixed |
|---|---|---|
| Priority inversion | `PTHREAD_PRIO_NONE`; reporter holds the lock ~30 ms while the hog (25) starves it and the alarm (50) waits | `PTHREAD_PRIO_INHERIT`; short critical section |
| Race condition | sensor writes the ring buffer without the lock while the reporter reads | lock around every read and write |

Evidence: `alarm.csv` (`seq,detect_ns,done_ns,latency_us,missed`), reporter torn-read
counts, broker reject counters, one `.kev` trace per mode.

## Rules

Cite every source. Declare any AI help in the AI usage declaration. Keep the contribution
matrix and Git history honest.
