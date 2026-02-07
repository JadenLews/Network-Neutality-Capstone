#!/usr/bin/env python3
import sys
import csv
from collections import defaultdict
PURGE_OLDER_THAN_S = 5.0   # anything pending >5s is stale for UDP in your sim

if len(sys.argv) != 3:
    print(f"Usage: {sys.argv[0]} drops.log client_tiers.csv")
    sys.exit(1)

log_file = sys.argv[1]
tier_file = sys.argv[2]

# --- Load IP -> tier map from client_tiers.csv ---
ip_to_tier = {}
with open(tier_file, newline='') as f:
    reader = csv.DictReader(f)
    for row in reader:
        ip = row['ip'].strip()
        tier = row['tier'].strip().lower()
        ip_to_tier[ip] = tier

tiers = ['basic', 'mid', 'premium']
kinds = ['video', 'voice']

# UDP stats (same structure as before)
udp_stats = {
    tier: {
        'send': 0,
        'drop': 0,
        'kinds': {kind: {'send': 0, 'drop': 0} for kind in kinds}
    }
    for tier in tiers
}

# For UDP latency: track send times per (tier, kind, src_ip)
# Robust UDP latency matching: (src_ip, seq) -> (tier, kind, t_send)
udp_pending = {}

udp_latencies_ms = {
    tier: {'all': [], 'by_kind': {kind: [] for kind in kinds}}
    for tier in tiers
}

udp_total_send = 0
udp_total_drop = 0

# --- TCP session tracking ---
# session key = (src_ip, session_id)  [session_id is unique globally in your sim, but keep src_ip too]
tcp_sessions = {}  # (src, sid) -> dict(start_time, dst, planned_bytes, tier)
tcp_bytes_sent = defaultdict(int)  # (src, sid) -> total SEND_TCP bytes
tcp_done = {}  # (src, sid) -> dict(done_time, dur, bytes)

# Aggregates per tier
tcp_started_by_tier = defaultdict(int)
tcp_completed_by_tier = defaultdict(int)

tcp_durs_by_tier = defaultdict(list)      # seconds
tcp_goodput_mbps_by_tier = defaultdict(list)
tcp_sentbytes_by_tier = defaultdict(list) # bytes summed from SEND_TCP per session (sanity)

def parse_line(line):
    """
    Parses tags:
      DROP, SEND, RECV (UDP)
      TCP_START, SEND_TCP, TCP_DONE (TCP)
    """
    line = line.strip()
    if not line:
        return None, None

    parts = line.split(',')
    tag = parts[0].strip().upper()

    valid = {'DROP', 'SEND', 'RECV', 'TCP_START', 'SEND_TCP', 'TCP_DONE'}
    if tag not in valid:
        return None, None

    fields = {}
    for p in parts[1:]:
        p = p.strip()
        if '=' in p:
            k, v = p.split('=', 1)
            fields[k.strip()] = v.strip()
    return tag, fields

def summarize(values):
    if not values:
        return 0.0, 0.0, 0.0
    vals = sorted(values)
    n = len(vals)
    mean = sum(vals) / n
    median = vals[n // 2] if n % 2 == 1 else 0.5 * (vals[n//2 - 1] + vals[n//2])
    idx95 = int(0.95 * (n - 1))
    p95 = vals[idx95]
    return mean, median, p95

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

# --- Parse log file ---
with open(log_file) as f:
    for line in f:
        tag, fields = parse_line(line)
        if not tag:
            continue

        src_ip = fields.get('src', '').strip()
        if not src_ip:
            continue

        tier = ip_to_tier.get(src_ip)
        if tier not in tiers:
            # only analyze client-originated flows (recognized tiers)
            continue

        kind = fields.get('kind', 'unknown').lower()

        # For UDP-like stats, ignore web entirely (TCP packets can show up as kind=web)
        if kind == 'web':
            kind = 'unknown'

        if kind not in kinds:
            kind = 'unknown'

        # ---------------- UDP ----------------
        if tag == 'SEND':
            # Only count UDP-like app sends (video/voice). Unknown is allowed if you want.
            if kind not in ('video', 'voice'):
                continue

            udp_stats[tier]['send'] += 1
            udp_stats[tier]['kinds'][kind]['send'] += 1
            udp_total_send += 1

            t = safe_float(fields.get('time'))
            if t is not None and len(udp_pending) > 200000:
                cutoff = t - PURGE_OLDER_THAN_S
                for k, v in list(udp_pending.items())[:50000]:
                    _, _, t_send = v
                    if t_send < cutoff:
                        udp_pending.pop(k, None)
                        
            seq = safe_int(fields.get('seq'))
            if t is None or seq is None:
                continue

            udp_pending[(src_ip, kind, seq)] = (tier, kind, t)

        elif tag == 'DROP':
            # Only count drops for UDP-like traffic (video/voice). Skip "web" (TCP) entirely.
            if kind not in ('video', 'voice'):
                continue

            udp_stats[tier]['drop'] += 1
            udp_stats[tier]['kinds'][kind]['drop'] += 1
            udp_total_drop += 1

            # latency accounting: assume dropped packet corresponds to earliest send


        elif tag == 'RECV':
            if kind not in ('video', 'voice'):
                continue

            t_recv = safe_float(fields.get('time'))
            if t_recv is None:
                continue

            t_recv = safe_float(fields.get('time'))
            seq = safe_int(fields.get('seq'))
            if t_recv is None or seq is None:
                continue

            key = (src_ip, kind, seq)
            info = udp_pending.pop(key, None)
            if info is None:
                continue

            tier_s, kind_s, t_send = info

            dt = t_recv - t_send
            if dt < 0:
                continue

            dt_ms = dt * 1000.0
            udp_latencies_ms[tier_s]['all'].append(dt_ms)
            udp_latencies_ms[tier_s]['by_kind'][kind_s].append(dt_ms)

        # ---------------- TCP ----------------
        elif tag == 'TCP_START':
            # Expect fields: time, src, dst, session, bytes
            sid = safe_int(fields.get('session'))
            t0 = safe_float(fields.get('time'))
            planned = safe_int(fields.get('bytes'))
            dst = fields.get('dst', '').strip()

            if sid is None or t0 is None or planned is None:
                continue

            key = (src_ip, sid)
            tcp_sessions[key] = {
                'tier': tier,
                'start': t0,
                'dst': dst,
                'planned_bytes': planned
            }
            tcp_started_by_tier[tier] += 1

        elif tag == 'SEND_TCP':
            sid = safe_int(fields.get('session'))
            size = safe_int(fields.get('size'))
            if sid is None or size is None or size <= 0:
                continue
            key = (src_ip, sid)
            tcp_bytes_sent[key] += size

        elif tag == 'TCP_DONE':
            # Fields: time, src, port, session, bytes, dur
            sid = safe_int(fields.get('session'))
            t1 = safe_float(fields.get('time'))
            dur = safe_float(fields.get('dur'))
            b = safe_int(fields.get('bytes'))

            if sid is None or t1 is None or dur is None or b is None:
                continue

            key = (src_ip, sid)
            tcp_done[key] = {'done_time': t1, 'dur': dur, 'bytes': b}

# --- Aggregate TCP session metrics ---
for key, done_info in tcp_done.items():
    sess = tcp_sessions.get(key)
    if not sess:
        # Done without matching start (could happen if you logged start wrong / ordering issues)
        continue

    tier = sess['tier']
    tcp_completed_by_tier[tier] += 1

    dur = done_info['dur']
    bytes_payload = done_info['bytes']

    if dur > 0:
        mbps = (bytes_payload * 8.0) / (dur * 1e6)
        tcp_goodput_mbps_by_tier[tier].append(mbps)
        tcp_durs_by_tier[tier].append(dur)

    sent_bytes = tcp_bytes_sent.get(key)
    if sent_bytes is not None:
        tcp_sentbytes_by_tier[tier].append(float(sent_bytes))

# ----------------- PRINT UDP SUMMARY -----------------
print("=== UDP-like packet stats (based on SEND/DROP/RECV) ===\n")
print(f"Total sends (recognized tiers): {udp_total_send}")
print(f"Total drops (recognized tiers): {udp_total_drop}")
if udp_total_send > 0:
    print(f"Overall drop rate: {100.0 * udp_total_drop / udp_total_send:6.2f}%")
print()

for tier in tiers:
    s = udp_stats[tier]['send']
    d = udp_stats[tier]['drop']
    rate = (100.0 * d / s) if s > 0 else 0.0
    print(f"Tier: {tier}")
    print(f"  Sends: {s}")
    print(f"  Drops: {d}")
    print(f"  Drop rate: {rate:6.2f}%")
    print(f"  By traffic kind:")
    for kind in kinds:
        ks = udp_stats[tier]['kinds'][kind]['send']
        kd = udp_stats[tier]['kinds'][kind]['drop']
        if ks == 0 and kd == 0:
            continue
        kr = (100.0 * kd / ks) if ks > 0 else 0.0
        print(f"    {kind:7s}: sends={ks:6d}, drops={kd:6d}, rate={kr:6.2f}%")
    print()

print("Latency stats (milliseconds, delivered packets only):\n")
for tier in tiers:
    all_vals = udp_latencies_ms[tier]['all']
    mean, median, p95 = summarize(all_vals)
    print(f"Tier: {tier}")
    print(f"  Samples: {len(all_vals)}")
    print(f"  Mean latency  : {mean:8.3f} ms")
    print(f"  Median latency: {median:8.3f} ms")
    print(f"  95th percentile: {p95:8.3f} ms")
    print(f"  By traffic kind:")
    for kind in kinds:
        vals = udp_latencies_ms[tier]['by_kind'][kind]
        if not vals:
            continue
        m, med, p = summarize(vals)
        print(f"    {kind:7s}: n={len(vals):6d}, mean={m:8.3f}, median={med:8.3f}, p95={p:8.3f}")
    print()

# ----------------- PRINT TCP SUMMARY -----------------
print("\n=== TCP web session stats (based on TCP_START/TCP_DONE/SEND_TCP) ===\n")

for tier in tiers:
    started = tcp_started_by_tier.get(tier, 0)
    completed = tcp_completed_by_tier.get(tier, 0)
    comp_rate = (100.0 * completed / started) if started > 0 else 0.0

    print(f"Tier: {tier}")
    print(f"  Sessions started  : {started}")
    print(f"  Sessions completed: {completed}")
    print(f"  Completion rate   : {comp_rate:6.2f}%")

    durs = tcp_durs_by_tier.get(tier, [])
    gputs = tcp_goodput_mbps_by_tier.get(tier, [])
    sbytes = tcp_sentbytes_by_tier.get(tier, [])

    m, med, p95 = summarize(durs)
    print(f"  Completion time (s): n={len(durs)}, mean={m:.4f}, median={med:.4f}, p95={p95:.4f}")

    m, med, p95 = summarize(gputs)
    print(f"  Goodput (Mbps)     : n={len(gputs)}, mean={m:.4f}, median={med:.4f}, p95={p95:.4f}")

    # Sanity: how many bytes did app get accepted by socket per session?
    m, med, p95 = summarize(sbytes)
    if len(sbytes) > 0:
        print(f"  SEND_TCP bytes/session (sanity): n={len(sbytes)}, mean={m:.1f}, median={med:.1f}, p95={p95:.1f}")
    print()