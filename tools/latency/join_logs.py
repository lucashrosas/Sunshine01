#!/usr/bin/env python3
"""
Join Sunshine01 latency logs from the host (Sunshine) and the client (Moonlight).

Usage:
    python join_logs.py <host_session_dir> [<client_session_dir>] [--out <dir>] [--period-ms 16.67]

The host folder holds session.json, host_frames.csv and host_events.jsonl.
The client folder (optional) holds session.json, client_frames.csv and client_events.jsonl.

Outputs (in --out, default: the host folder):
    joined_frames.csv  one row per frame with every stage on the host clock
    summary.txt        per-stage p50/p95/p99/max, frame-time stability and input latency

Only the Python standard library is used.
"""

import argparse
import csv
import json
import math
import os
import statistics
import sys

STAGES_HOST = [
    ("present->capture", "t_present_us", "t_capture_us"),
    ("capture->encoder", "t_capture_us", "t_encode_start_us"),
    ("encode", "t_encode_start_us", "t_encode_end_us"),
    ("encode->send", "t_encode_end_us", "t_send_start_us"),
    ("send", "t_send_start_us", "t_send_end_us"),
]

STAGES_JOINED = STAGES_HOST + [
    ("network (first packet)", "t_send_start_us", "c_first_packet_us"),
    ("network (frame complete)", "t_send_end_us", "c_complete_us"),
    ("complete->decoder", "c_complete_us", "c_decode_submit_us"),
    ("decode", "c_decode_submit_us", "c_decode_end_us"),
    ("decoded->render", "c_decode_end_us", "c_render_us"),
    ("TOTAL present->render", "t_present_us", "c_render_us"),
    ("TOTAL capture->render", "t_capture_us", "c_render_us"),
]

CLIENT_TIME_COLUMNS = [
    "c_first_packet_us",
    "c_complete_us",
    "c_decode_submit_us",
    "c_decode_end_us",
    "c_render_us",
]

MAX_SANE_MS = 1000.0


def read_csv(path):
    if not os.path.exists(path):
        return []
    with open(path, newline="", encoding="utf-8") as f:
        return list(csv.DictReader(f))


def read_jsonl(path):
    events = []
    if not os.path.exists(path):
        return events
    with open(path, encoding="utf-8") as f:
        for number, line in enumerate(f, 1):
            line = line.strip()
            if not line:
                continue
            try:
                events.append(json.loads(line))
            except json.JSONDecodeError:
                print(f"warning: {path}:{number} is not valid JSON, skipped", file=sys.stderr)
    return events


def read_json(path):
    if not os.path.exists(path):
        return {}
    with open(path, encoding="utf-8") as f:
        return json.load(f)


def to_float(value):
    if value is None or value == "":
        return None
    try:
        return float(value)
    except ValueError:
        return None


def percentile(values, p):
    """Nearest-rank percentile, same rule as the host summary."""
    if not values:
        return None
    ordered = sorted(values)
    rank = max(1, math.ceil(p / 100.0 * len(ordered)))
    return ordered[min(rank, len(ordered)) - 1]


def fit_clock(samples, keep_fraction=0.25):
    """
    Estimate host_us = client_us + offset (+ drift * client_us).

    samples: list of dicts with t1 (client send), t2 (host receive), t3 (host send), t4 (client receive).
    Keeps the lowest-RTT samples, which are the least disturbed by queuing.
    Returns dict(offset_us, drift_ppm, rtt_us_min, rtt_us_median, used, total) or None.
    """
    rows = []
    for s in samples:
        try:
            t1, t2, t3, t4 = (float(s[k]) for k in ("t1", "t2", "t3", "t4"))
        except (KeyError, TypeError, ValueError):
            continue
        rtt = (t4 - t1) - (t3 - t2)
        if rtt < 0:
            continue
        offset = ((t2 - t1) + (t3 - t4)) / 2.0
        rows.append(((t1 + t4) / 2.0, offset, rtt))
    if not rows:
        return None
    # Keep the lowest-RTT samples of each time slice, not of the whole session: if the quiet moments
    # all fall in one part of the session, a global pick cannot see the drift between the clocks.
    rows.sort(key=lambda r: r[0])
    slices = min(10, max(1, len(rows) // 8))
    used = []
    for k in range(slices):
        part = sorted(rows[k * len(rows) // slices:(k + 1) * len(rows) // slices], key=lambda r: r[2])
        used.extend(part[: max(1, int(math.ceil(len(part) * keep_fraction)))])
    used.sort(key=lambda r: r[0])
    rows.sort(key=lambda r: r[2])
    offsets = [r[1] for r in used]
    result = {
        "offset_us": statistics.median(offsets),
        "drift_ppm": 0.0,
        "anchor_us": statistics.median([r[0] for r in used]),
        "rtt_us_min": rows[0][2],
        "rtt_us_median": statistics.median([r[2] for r in rows]),
        "used": len(used),
        "total": len(rows),
    }
    if len(used) >= 8:
        xs = [r[0] for r in used]
        span = max(xs) - min(xs)
        if span > 10_000_000:  # at least 10 s of samples
            mean_x = statistics.fmean(xs)
            mean_y = statistics.fmean(offsets)
            num = sum((x - mean_x) * (y - mean_y) for x, y in zip(xs, offsets))
            den = sum((x - mean_x) ** 2 for x in xs)
            if den > 0:
                slope = num / den
                result["drift_ppm"] = slope * 1e6
                result["offset_us"] = mean_y - slope * mean_x + slope * result["anchor_us"]
    return result


def client_to_host(t_us, clock):
    if t_us is None or clock is None:
        return None
    drift = clock["drift_ppm"] / 1e6
    return t_us + clock["offset_us"] + drift * (t_us - clock["anchor_us"])


def time_sync_samples(client_events):
    samples = []
    for e in client_events:
        if e.get("type") == "time_sync" and all(k in e for k in ("t1", "t2", "t3", "t4")):
            samples.append(e)
    return samples


def join_frames(host_rows, client_rows, clock):
    client_by_frame = {}
    for row in client_rows:
        frame = row.get("frame")
        if frame not in (None, ""):
            client_by_frame[frame] = row
    joined = []
    for row in host_rows:
        out = {"frame": row.get("frame"), "type": row.get("type"), "bytes": row.get("bytes")}
        for _, start, end in STAGES_HOST:
            out[start] = to_float(row.get(start))
            out[end] = to_float(row.get(end))
        client = client_by_frame.get(row.get("frame"))
        out["client_seen"] = client is not None
        for column in CLIENT_TIME_COLUMNS:
            value = to_float(client.get(column)) if client else None
            out[column] = client_to_host(value, clock)
        joined.append(out)
    return joined


def stage_values(rows, start, end):
    values = []
    for row in rows:
        a, b = row.get(start), row.get(end)
        if a is None or b is None:
            continue
        ms = (b - a) / 1000.0
        if -MAX_SANE_MS <= ms <= MAX_SANE_MS:
            values.append(ms)
    return values


def stage_table(rows, stages):
    lines = [f"{'stage':<26}{'n':>7}{'p50':>9}{'p95':>9}{'p99':>9}{'max':>9}  (ms)"]
    for name, start, end in stages:
        values = stage_values(rows, start, end)
        if not values:
            lines.append(f"{name:<26}{0:>7}{'-':>9}{'-':>9}{'-':>9}{'-':>9}")
            continue
        lines.append(
            f"{name:<26}{len(values):>7}{percentile(values, 50):>9.2f}{percentile(values, 95):>9.2f}"
            f"{percentile(values, 99):>9.2f}{max(values):>9.2f}"
        )
    return lines


def frame_stability(times_us, period_ms):
    """Intervals between consecutive frames and stutters (> 1.5x the frame period)."""
    times = sorted(t for t in times_us if t is not None)
    if len(times) < 2:
        return None
    intervals = [(b - a) / 1000.0 for a, b in zip(times, times[1:])]
    stutters = [i for i in intervals if i > 1.5 * period_ms]
    return {
        "frames": len(times),
        "p50": percentile(intervals, 50),
        "p95": percentile(intervals, 95),
        "p99": percentile(intervals, 99),
        "max": max(intervals),
        "stdev": statistics.pstdev(intervals),
        "stutters": len(stutters),
        "stutters_per_min": len(stutters) / max((times[-1] - times[0]) / 60e6, 1e-9),
        "worst": sorted(intervals, reverse=True)[:5],
    }


def match_inputs(host_events, client_events, clock):
    """Match client input_sent to host input_recv/input_inject by packet hash, in order."""
    recv, inject = {}, {}
    for e in host_events:
        kind = e.get("type")
        if kind == "input_recv":
            recv.setdefault(e.get("hash"), []).append(e)
        elif kind == "input_inject":
            inject.setdefault(e.get("hash"), []).append(e)
    matches = []
    for e in client_events:
        if e.get("type") != "input_sent":
            continue
        h = e.get("hash")
        sent = client_to_host(to_float(e.get("t_us")), clock)
        if sent is None:
            continue
        r = next((x for x in recv.get(h, []) if not x.get("_used") and float(x["t_us"]) >= sent - 50_000), None)
        if r is None:
            continue
        r["_used"] = True
        i = next((x for x in inject.get(h, []) if not x.get("_used") and float(x["t_us"]) >= float(r["t_us"])), None)
        if i is not None:
            i["_used"] = True
        matches.append({
            "kind": e.get("kind"),
            "queued_ms": (to_float(e.get("t_us")) - to_float(e.get("t_queued_us"))) / 1000.0
            if e.get("t_queued_us") not in (None, "") else None,
            "network_ms": (float(r["t_us"]) - sent) / 1000.0,
            "inject_ms": (float(i["t_us"]) - float(r["t_us"])) / 1000.0 if i else None,
        })
    return matches


def host_input_delays(host_events):
    recv = {}
    delays = []
    for e in host_events:
        if e.get("type") == "input_recv":
            recv.setdefault(e.get("hash"), []).append(float(e["t_us"]))
        elif e.get("type") == "input_inject":
            queue = recv.get(e.get("hash"))
            if queue:
                delays.append((float(e["t_us"]) - queue.pop(0)) / 1000.0)
    return delays


def count_events(events):
    counts = {}
    for e in events:
        counts[e.get("type", "?")] = counts.get(e.get("type", "?"), 0) + 1
    return counts


def fmt(value, digits=2):
    return "-" if value is None else f"{value:.{digits}f}"


def build_summary(host_meta, host_rows, host_events, client_meta, client_rows, client_events, clock, period_ms):
    lines = []
    lines.append(f"Sunshine01 latency report, session {host_meta.get('session_id', '?')}")
    lines.append(
        f"Stream: {host_meta.get('width', '?')}x{host_meta.get('height', '?')}@{host_meta.get('framerate', '?')} "
        f"{host_meta.get('codec', '?')} {host_meta.get('bitrate_kbps', '?')} kbps, "
        f"FEC {host_meta.get('fec_percentage', '?')}%, adaptive {host_meta.get('adaptive_bitrate', '?')}"
    )
    lines.append(f"Host frames: {len(host_rows)}   Client frames: {len(client_rows)}")
    if client_meta and client_meta.get("host_session_id") not in (None, "", host_meta.get("session_id")):
        lines.append(
            f"WARNING: the client log belongs to host session {client_meta.get('host_session_id')}, not this one."
        )
    lines.append("")

    if clock:
        lines.append(
            f"Clock sync: offset {clock['offset_us'] / 1000:.3f} ms, drift {clock['drift_ppm']:.1f} ppm, "
            f"RTT min {clock['rtt_us_min'] / 1000:.2f} ms / median {clock['rtt_us_median'] / 1000:.2f} ms, "
            f"{clock['used']} of {clock['total']} samples used"
        )
        lines.append("Accuracy of one-way network numbers is about +/- half of the minimum RTT.")
    elif client_rows:
        lines.append("Clock sync: no time_sync samples in the client log, so client stages are not joined.")
    else:
        lines.append("Host only: no client log given.")
    lines.append("")

    joined = join_frames(host_rows, client_rows, clock)
    lines.append("Per-stage latency")
    lines.extend(stage_table(joined, STAGES_JOINED if clock else STAGES_HOST))
    lines.append("")

    if clock:
        missing = sum(1 for r in joined if not r["client_seen"])
        lines.append(f"Frames sent by the host but not logged by the client: {missing}")
        lines.append("")

    host_stab = frame_stability([r.get("t_send_end_us") for r in joined], period_ms)
    client_stab = frame_stability([r.get("c_render_us") for r in joined], period_ms) if clock else None
    if not client_stab and client_rows:
        client_stab = frame_stability([to_float(r.get("c_render_us")) for r in client_rows], period_ms)
    lines.append(f"Frame-time stability (stutter = interval > {1.5 * period_ms:.1f} ms)")
    for label, stab in (("host send", host_stab), ("client render", client_stab)):
        if not stab:
            continue
        worst = ", ".join(f"{w:.1f}" for w in stab["worst"])
        lines.append(
            f"  {label:<14} p50 {stab['p50']:.2f}  p95 {stab['p95']:.2f}  p99 {stab['p99']:.2f}  "
            f"max {stab['max']:.2f}  stdev {stab['stdev']:.2f} ms  stutters {stab['stutters']} "
            f"({stab['stutters_per_min']:.1f}/min)  worst: {worst}"
        )
    lines.append("")

    lines.append("Input path")
    if clock:
        matches = match_inputs(host_events, client_events, clock)
        if matches:
            for label, key in (("client queue", "queued_ms"), ("network", "network_ms"), ("host inject", "inject_ms")):
                values = [m[key] for m in matches if m[key] is not None]
                if values:
                    lines.append(
                        f"  {label:<14} n {len(values):>6}  p50 {percentile(values, 50):.2f}  "
                        f"p95 {percentile(values, 95):.2f}  max {max(values):.2f} ms"
                    )
        else:
            lines.append("  no client input matched a host input (check the hashes and clock sync)")
    delays = host_input_delays(host_events)
    if delays:
        lines.append(
            f"  host recv->inject n {len(delays)}  p50 {fmt(percentile(delays, 50))}  "
            f"p95 {fmt(percentile(delays, 95))}  max {fmt(max(delays))} ms"
        )
    lines.append("")

    lines.append("Input-to-photon estimate (game reaction time not measured)")
    lines.append(estimate_input_to_photon(joined, host_events, client_events, clock, period_ms))
    lines.append("")

    lines.append("Host events: " + ", ".join(f"{k} {v}" for k, v in sorted(count_events(host_events).items())))
    if client_events:
        lines.append("Client events: " + ", ".join(f"{k} {v}" for k, v in sorted(count_events(client_events).items())))
    return lines, joined


def estimate_input_to_photon(joined, host_events, client_events, clock, period_ms):
    """
    p50 estimate = input network + host inject + half a game frame (waiting for the next game frame)
                   + present->render of the video path.
    The game's own reaction time and the panel's response time are not measured.
    """
    parts = []
    if clock:
        matches = match_inputs([dict(e, _used=False) for e in host_events], client_events, clock)
        net = [m["network_ms"] for m in matches]
        inj = [m["inject_ms"] for m in matches if m["inject_ms"] is not None]
        video = stage_values(joined, "t_present_us", "c_render_us")
        if net and video:
            total = percentile(net, 50) + (percentile(inj, 50) or 0.0) + period_ms / 2 + percentile(video, 50)
            parts.append(
                f"  about {total:.1f} ms = input network {percentile(net, 50):.1f} + inject "
                f"{fmt(percentile(inj, 50), 1)} + half a frame {period_ms / 2:.1f} + video {percentile(video, 50):.1f}"
            )
    if not parts:
        video_host = stage_values(joined, "t_present_us", "t_send_end_us")
        if video_host:
            parts.append(
                f"  host part only: present->send end p50 {percentile(video_host, 50):.1f} ms "
                "(add network, decode, render and input once the client log is joined)"
            )
        else:
            parts.append("  not enough data")
    return "\n".join(parts)


def write_joined(path, joined):
    columns = ["frame", "type", "bytes", "client_seen"]
    for _, start, end in STAGES_HOST:
        for c in (start, end):
            if c not in columns:
                columns.append(c)
    columns += CLIENT_TIME_COLUMNS
    stage_columns = [(name, start, end) for name, start, end in STAGES_JOINED]
    with open(path, "w", newline="", encoding="utf-8") as f:
        writer = csv.writer(f)
        writer.writerow(columns + [f"{name} ms" for name, _, _ in stage_columns])
        for row in joined:
            values = []
            for c in columns:
                v = row.get(c)
                values.append("" if v is None else (f"{v:.0f}" if isinstance(v, float) else v))
            for _, start, end in stage_columns:
                a, b = row.get(start), row.get(end)
                values.append("" if a is None or b is None else f"{(b - a) / 1000.0:.3f}")
            writer.writerow(values)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("host_dir", help="host session folder (from Sunshine's latency_logs)")
    parser.add_argument("client_dir", nargs="?", help="client session folder (from Moonlight's latency_logs)")
    parser.add_argument("--out", help="output folder (default: the host folder)")
    parser.add_argument("--period-ms", type=float, help="frame period in ms (default: from the host session.json)")
    args = parser.parse_args(argv)

    host_meta = read_json(os.path.join(args.host_dir, "session.json"))
    host_rows = read_csv(os.path.join(args.host_dir, "host_frames.csv"))
    host_events = read_jsonl(os.path.join(args.host_dir, "host_events.jsonl"))
    if not host_rows:
        print(f"error: no host_frames.csv rows in {args.host_dir}", file=sys.stderr)
        return 2

    client_meta, client_rows, client_events = {}, [], []
    if args.client_dir:
        client_meta = read_json(os.path.join(args.client_dir, "session.json"))
        client_rows = read_csv(os.path.join(args.client_dir, "client_frames.csv"))
        client_events = read_jsonl(os.path.join(args.client_dir, "client_events.jsonl"))
        if not client_rows:
            print(f"warning: no client_frames.csv rows in {args.client_dir}", file=sys.stderr)

    period_ms = args.period_ms
    if not period_ms:
        fps = host_meta.get("framerate") or 60
        period_ms = 1000.0 / float(fps)

    clock = fit_clock(time_sync_samples(client_events)) if client_events else None
    lines, joined = build_summary(
        host_meta, host_rows, host_events, client_meta, client_rows, client_events, clock, period_ms
    )

    out_dir = args.out or args.host_dir
    os.makedirs(out_dir, exist_ok=True)
    write_joined(os.path.join(out_dir, "joined_frames.csv"), joined)
    with open(os.path.join(out_dir, "summary.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))
    print(f"\nWrote {os.path.join(out_dir, 'joined_frames.csv')} and summary.txt")
    return 0


if __name__ == "__main__":
    sys.exit(main())
