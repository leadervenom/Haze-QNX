"""
dashboard.py - Python UDP listener on the Windows laptop.   Owner: Mahathevan

Receives the JSON reports sent by telemetry on the QNX VM and prints haze levels.

Usage:  python dashboard.py [--port 5005] [--log results/baseline/telemetry.jsonl]

Windows Firewall may block the first run: allow Python on private networks.
"""
import argparse
import json
import socket

WARNING = 35.0   # keep in step with HAZE_PM25_WARNING in common/msg.h
DANGER = 75.0    # keep in step with HAZE_PM25_DANGER


def level(pm25: float) -> str:
    if pm25 >= DANGER:
        return "DANGER"
    if pm25 >= WARNING:
        return "WARNING"
    return "NORMAL"


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=5005)
    ap.add_argument("--log", help="append every report to this .jsonl file")
    args = ap.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("0.0.0.0", args.port))
    print(f"listening on UDP {args.port} ...")

    log = open(args.log, "a", encoding="utf-8") if args.log else None
    try:
        while True:
            data, addr = sock.recvfrom(2048)
            try:
                r = json.loads(data)
            except json.JSONDecodeError:
                print(f"bad packet from {addr}: {data!r}")
                continue
            if log:
                log.write(json.dumps(r) + "\n")
                log.flush()
            # TODO(Mahathevan): nicer display (bar, colours, deadline misses) if time allows
            print(f"[{r.get('mode')}] seq={r.get('last_seq')} PM2.5={r.get('pm25'):6.1f} "
                  f"{level(r.get('pm25', 0.0)):7s} accepted={r.get('accepted')} "
                  f"rejected={r.get('rejected')}")
    except KeyboardInterrupt:
        pass
    finally:
        if log:
            log.close()


if __name__ == "__main__":
    main()
