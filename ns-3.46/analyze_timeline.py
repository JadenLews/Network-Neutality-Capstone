#!/usr/bin/env python3
import sys
import csv
from collections import defaultdict, deque
import math

import matplotlib.pyplot as plt

if len(sys.argv) != 3:
    print(f"Usage: {sys.argv[0]} drops.log client_tiers.csv")
    sys.exit(1)

log_file = sys.argv[1]
tier_file = sys.argv[2]

# ------------------------------------------------------------
# Load IP -> tier map from client_tiers.csv
# ------------------------------------------------------------
ip_to_tier = {}
with open(tier_file, newline='') as f:
    reader = csv.DictReader(f)
    for row in reader:
        ip = row['ip'].strip()
        tier = row['tier'].strip().lower()
        ip_to_tier[ip] = tier

tiers = ['basic', 'mid', 'premium']

# ------------------------------------------------------------
# Helpers
# ------------------------------------------------------------
def safe_float(x):
    try:
        return float(x)
    except Exception:
        return None

def safe_int(x):
    try:
        return int(x)
    except Exception:
        return None

def parse_line(line):
    """
    Accepts tags:
      DROP,SEND,RECV (UDP-like)
      SEND_TCP,TCP_START,TCP_DONE (TCP)
    Returns (tag, fields) or (None, None).
    """
    line = line.strip()
    if not line:
        return None, None

    parts = line.split(',')
    tag = parts[0].strip().upper()

    valid = {'DROP', 'SEND', 'RECV', 'SEND_TCP', 'TCP_START', 'TCP_DONE'}
    if tag not in valid:
        return None, None

    fields = {}
    for p in parts[1:]:
        p = p.strip()
        if '=' in p:
            k, v = p.split('=', 1)
            fields[k.strip()] = v.strip()
    return tag, fields

def make_bins(t_min, t_max, bin_w):
    """Return bin edges from t_min to t_max inclusive."""
    if t_max <= t_min:
        t_max = t_min + bin_w
    n = int(math.ceil((t_max - t_min) / bin_w))
    edges = [t_min + i * bin_w for i in range(n + 1)]
    return edges

def bin_index(t, t0, bin_w):
    return int((t - t0) // bin_w)

# ------------------------------------------------------------
# Data we’ll collect
# ------------------------------------------------------------
# DROP timeline (ignore kind=web so TCP drops don't pollute)
drop_times = {tier: [] for tier in tiers}

# UDP latency timeline:
# We'll FIFO-match SEND->RECV by (tier, kind, src_ip)
udp_kinds = {'voice', 'video'}
pending_send = {
    tier: {k: defaultdict(deque) for k in udp_kinds}
    for tier in tiers
}

# We'll store latency samples as (t_recv, latency_ms) per tier (and per kind optionally)
udp_latency_samples = {tier: [] for tier in tiers}
udp_latency_samples_by_kind = {tier: {k: [] for k in udp_kinds} for tier in tiers}

# TCP throughput timeline: accumulate SEND_TCP bytes by (tier, time)
tcp_send_events = {tier: [] for tier in tiers}  # list of (time, bytes)

# We also want global min/max time for plotting
global_t_min = None
global_t_max = None

def update_global_time(t):
    global global_t_min, global_t_max
    if t is None:
        return
    if global_t_min is None or t < global_t_min:
        global_t_min = t
    if global_t_max is None or t > global_t_max:
        global_t_max = t

# ------------------------------------------------------------
# Parse log
# ------------------------------------------------------------
with open(log_file) as f:
    for line in f:
        tag, fields = parse_line(line)
        if not tag:
            continue

        t = safe_float(fields.get('time'))
        update_global_time(t)

        src_ip = fields.get('src', '').strip()
        if not src_ip:
            continue

        tier = ip_to_tier.get(src_ip)
        if tier not in tiers:
            continue  # only client-originated traffic

        kind = fields.get('kind', 'unknown').strip().lower()

        # ---------------- DROPS ----------------
        if tag == 'DROP':
            # ignore web drops so your drop timeline is UDP-only
            if kind == 'web':
                continue

            # Drop timeline
            if t is not None:
                drop_times[tier].append(t)

            # CRITICAL: keep SEND->RECV matching aligned by removing the oldest
            # pending UDP send for that (tier, kind, src_ip)
            if kind in udp_kinds:
                q = pending_send[tier][kind][src_ip]
                if q:
                    q.popleft()

        # ---------------- UDP SEND/RECV -> latency ----------------
        elif tag == 'SEND':
            # only track UDP-like app traffic
            if kind not in udp_kinds:
                continue
            if t is None:
                continue
            pending_send[tier][kind][src_ip].append(t)

        elif tag == 'RECV':
            if kind not in udp_kinds:
                continue
            if t is None:
                continue
            q = pending_send[tier][kind][src_ip]
            if not q:
                continue
            t_send = q.popleft()
            dt = t - t_send
            if dt < 0:
                continue
            dt_ms = dt * 1000.0
            udp_latency_samples[tier].append((t, dt_ms))  # plot vs receive time
            udp_latency_samples_by_kind[tier][kind].append((t, dt_ms))

        # ---------------- TCP throughput over time ----------------
        elif tag == 'SEND_TCP':
            # log has: time, src, dst, session, size, kind=web
            size = safe_int(fields.get('size'))
            if t is None or size is None or size <= 0:
                continue
            tcp_send_events[tier].append((t, size))

# ------------------------------------------------------------
# Sanity: if no timing info
# ------------------------------------------------------------
if global_t_min is None or global_t_max is None:
    print("No usable timestamps found; nothing to plot.")
    sys.exit(0)

# ------------------------------------------------------------
# Choose bin width
#   - For 30s sims, 0.5s or 1.0s usually looks good.
#   - If you have huge runs, increase to reduce noise.
# ------------------------------------------------------------
BIN_W = 0.5  # seconds (tweak this)

t0 = global_t_min
edges = make_bins(global_t_min, global_t_max, BIN_W)
n_bins = len(edges) - 1

# ------------------------------------------------------------
# Build binned series:
#   1) Drops per bin (counts)
#   2) Avg UDP latency per bin (ms)
#   3) TCP throughput per bin (Mbps)
# ------------------------------------------------------------
drops_series = {tier: [0] * n_bins for tier in tiers}

udp_lat_sum = {tier: [0.0] * n_bins for tier in tiers}
udp_lat_cnt = {tier: [0] * n_bins for tier in tiers}
udp_lat_avg = {tier: [None] * n_bins for tier in tiers}

tcp_bytes = {tier: [0] * n_bins for tier in tiers}
tcp_mbps = {tier: [0.0] * n_bins for tier in tiers}

# Drops -> counts
for tier in tiers:
    for t in drop_times[tier]:
        bi = bin_index(t, t0, BIN_W)
        if 0 <= bi < n_bins:
            drops_series[tier][bi] += 1

# UDP latency -> avg per bin
for tier in tiers:
    for (t_recv, dt_ms) in udp_latency_samples[tier]:
        bi = bin_index(t_recv, t0, BIN_W)
        if 0 <= bi < n_bins:
            udp_lat_sum[tier][bi] += dt_ms
            udp_lat_cnt[tier][bi] += 1

    for i in range(n_bins):
        if udp_lat_cnt[tier][i] > 0:
            udp_lat_avg[tier][i] = udp_lat_sum[tier][i] / udp_lat_cnt[tier][i]
        else:
            udp_lat_avg[tier][i] = None  # gaps (no samples)

# TCP throughput -> Mbps per bin
# Mbps = (bytes * 8) / (bin_w * 1e6)
for tier in tiers:
    for (t_send, sz) in tcp_send_events[tier]:
        bi = bin_index(t_send, t0, BIN_W)
        if 0 <= bi < n_bins:
            tcp_bytes[tier][bi] += sz
    for i in range(n_bins):
        tcp_mbps[tier][i] = (tcp_bytes[tier][i] * 8.0) / (BIN_W * 1e6)

# X axis as bin centers
x = [edges[i] + 0.5 * BIN_W for i in range(n_bins)]

# ------------------------------------------------------------
# Plot 1: Drop timeline (counts per bin)
# ------------------------------------------------------------
plt.figure(figsize=(11, 4))
for tier in tiers:
    if sum(drops_series[tier]) == 0:
        continue
    plt.plot(x, drops_series[tier], label=f"{tier} drops/bin")

plt.xlabel("Simulation time (s)")
plt.ylabel(f"Drops per {BIN_W:.2f}s bin")
plt.title("Packet drop timeline (UDP-only)")
plt.grid(True, alpha=0.3)
plt.legend()
plt.tight_layout()

# ------------------------------------------------------------
# Plot 2: UDP average latency timeline (ms)
# ------------------------------------------------------------
plt.figure(figsize=(11, 4))
for tier in tiers:
    # Convert None gaps to NaN so matplotlib breaks the line
    y = [v if v is not None else float('nan') for v in udp_lat_avg[tier]]
    if all(math.isnan(v) for v in y):
        continue
    plt.plot(x, y, label=f"{tier} avg UDP latency")

plt.xlabel("Simulation time (s)")
plt.ylabel(f"Avg one way latency (ms) per {BIN_W:.2f}s bin")
plt.title("UDP latency timeline (average over delivered packets)")
plt.grid(True, alpha=0.3)
plt.legend()
plt.tight_layout()

# ------------------------------------------------------------
# Plot 3: TCP throughput timeline (Mbps)
# ------------------------------------------------------------
plt.figure(figsize=(11, 4))
for tier in tiers:
    if sum(tcp_bytes[tier]) == 0:
        continue
    plt.plot(x, tcp_mbps[tier], label=f"{tier} TCP send rate")

plt.xlabel("Simulation time (s)")
plt.ylabel(f"TCP send rate (Mbps) per {BIN_W:.2f}s bin")
plt.title("TCP throughput timeline")
plt.grid(True, alpha=0.3)
plt.legend()
plt.tight_layout()

plt.show()