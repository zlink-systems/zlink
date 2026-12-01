#!/usr/bin/env python3
"""Aggregate the load harness CSVs into one auditable phase result."""
import csv
import glob
import math
import os
import statistics
import sys


def read(path):
    with open(path, newline="") as stream:
        return list(csv.DictReader(stream))


def percentile(values, p):
    values = sorted(values)
    return values[max(0, math.ceil(p * len(values)) - 1)] if values else 0


if len(sys.argv) > 3 and sys.argv[3] == "age":
    _, raw_path, output_path, _, rtt, loss, client_end, client_path = sys.argv
    client_end = float(client_end)
    client_rows = read(client_path)
    if not client_rows or int(float(client_rows[-1]["connected"])) < 1 or int(float(client_rows[-1]["connect_failures"])):
        raise SystemExit("age client did not stay connected or reported connection failures")
    ages = [int(row["state_age_us"]) for row in read(raw_path)
            if 6 <= float(row["elapsed_s"]) and float(row["monotonic_s"]) < client_end]
    with open(output_path, "w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(["rtt_ms", "loss_percent", "samples", "state_age_p95_us", "state_age_p99_us"])
        writer.writerow([rtt, loss, len(ages), percentile(ages, .95), percentile(ages, .99)])
    print(f"{rtt},{loss},{len(ages)},{percentile(ages,.95)},{percentile(ages,.99)}")
    raise SystemExit(0 if ages else 1)

job, suffix, label, expected = sys.argv[1:]
expected = int(expected) if len(sys.argv) > 4 else 0


clients = [read(path) for path in sorted(glob.glob(f"{job}/csv/client-{suffix}-*.csv"))]
servers = [read(path) for path in sorted(glob.glob(f"{job}/csv/server-{suffix}-*.csv"))]
process_rows = read(f"{job}/csv/process-{suffix}.csv")
if not clients or any(not rows for rows in clients) or not servers or any(not rows for rows in servers):
    raise SystemExit("aggregation failed: missing or empty client/server CSV")

client_fields = clients[0][0].keys()
rows = []
for idx in range(min(map(len, clients))):
    row = {key: clients[0][idx][key] for key in client_fields}
    for key in client_fields:
        if key in ("elapsed_s", "state_age_p95_us", "state_age_p99_us"):
            continue
        row[key] = str(sum(float(part[idx][key]) for part in clients))
    row["elapsed_s"] = clients[0][idx]["elapsed_s"]
    rows.append(row)
with open(f"{job}/load-{label}.csv", "w", newline="") as stream:
    writer = csv.DictWriter(stream, fieldnames=list(client_fields))
    writer.writeheader()
    writer.writerows(rows)

server_rows = [r for group in servers for r in group]
tick = [float(r["tick_ns"]) / 1000 for r in server_rows if 20 <= float(r["elapsed_s"]) <= 80]
measured_server_rows = [r for r in server_rows if 20 <= float(r["elapsed_s"]) <= 80]
measure_duration = max((float(r["elapsed_s"]) for r in measured_server_rows), default=20) - 20
server_cpu = {}
server_rss = {}
for row in process_rows:
    if row["role"].startswith("server") and 20 <= float(row["elapsed_s"]) <= 80:
        server_cpu.setdefault(row["elapsed_s"], [])
        server_cpu[row["elapsed_s"]].append(float(row["cpu_pct_one_core"]))
        server_rss.setdefault(row["elapsed_s"], 0.0)
        server_rss[row["elapsed_s"]] += float(row["rss_kib"])
cpu = [statistics.mean(values) for values in server_cpu.values()]
connected = sum(float(group[-1]["connected"]) for group in clients)
failed = sum(float(group[-1]["connect_failures"]) for group in clients)
disconnects = sum(float(group[-1]["disconnects"]) for group in clients)
if expected and connected < expected:
    raise SystemExit(f"target connections missed: expected={expected} connected={connected:g}")
if not rows or not server_rows or not process_rows:
    raise SystemExit("aggregation failed: no summary samples")

rss_kib = max(server_rss.values(), default=0)
server_samples = [r for r in process_rows if r["role"].startswith("server") and 20 <= float(r["elapsed_s"]) <= 80]
summary = {
    "phase": label,
    "connected": int(connected),
    "connect_failures": int(failed),
    "disconnects": int(disconnects),
    "server_cpu_p50_pct": round(percentile(cpu, .50), 2),
    "server_cpu_p99_pct": round(percentile(cpu, .99), 2),
    "server_cpu_p50_pct_per_1k": round(percentile(cpu, .50) * 1000 / connected, 2) if connected else 0,
    "server_cpu_p99_pct_per_1k": round(percentile(cpu, .99) * 1000 / connected, 2) if connected else 0,
    "tick_p50_us": round(percentile(tick, .50), 2),
    "tick_p99_us": round(percentile(tick, .99), 2),
    "rx_packets_per_s": round(sum(int(r["rx_packets"]) for r in measured_server_rows) / measure_duration, 2) if measure_duration > 0 else 0,
    "tx_packets_per_s": round(sum(int(r["tx_packets"]) for r in measured_server_rows) / measure_duration, 2) if measure_duration > 0 else 0,
    "rss_mib": round(rss_kib / 1024, 2),
    "rss_kib_per_connection": round(rss_kib / connected, 2) if connected else 0,
    "kernel_udp_drops": max(int(r["udp_socket_drops"]) for r in server_samples),
    "max_socket_queue_bytes": max(int(r["udp_rx_queue_bytes"]) for r in server_samples),
    "adapter_drops": max(int(r["adapter_drops"]) for r in server_rows),
}
summary_path = f"{job}/summary-{label}.csv"
with open(summary_path, "w", newline="") as stream:
    writer = csv.DictWriter(stream, fieldnames=list(summary))
    writer.writeheader()
    writer.writerow(summary)
print(",".join(map(str, summary.values())))
