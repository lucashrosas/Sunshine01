#!/usr/bin/env python3
"""
Sunshine01 input-to-photon: the latency of every button press, from the phone to the phone's screen.

Usage:
    python input_to_photon.py <host_session_dir> <client_session_dir> [--flash-dir <dir>] [--out <dir>]

Run it on a session where tools/latency/flash-test was on screen. That program keeps the screen
still and, on every press, replaces the whole picture. A still screen encodes to tiny frames and
the changed picture to a frame several times larger, so for each press the first large frame after
Sunshine injected the press is the frame that answers it. The client log then says when that frame
(or the next one the phone showed) reached the phone's screen.

For each press it reports, on one time line:
    A50 sent the press (input_sent)                       client log
    Legion received it (input_recv)                        host log
    Sunshine handed it to Windows (input_inject)           host log
    flash-test saw it / presented the answer               flash-test log (optional, --flash-dir)
    Windows presented the answer (t_present_us)            host_frames.csv, first large frame
    Sunshine captured / sent it                            host_frames.csv
    A50 received / decoded / showed it (c_render_us)       client_frames.csv

The total (A50 sent -> A50 showed) uses only the phone's clock, so it does not depend on the clock
sync. The split between phone and PC uses the clock sync from the client's time_sync events, and
the flash-test split uses t0_qpc_us from the host session.json.

Outputs (in --out, default: the host folder):
    input_to_photon.csv   one row per press with every time and stage
    input_to_photon.txt   per-stage median / p90 / p95 / max, what was skipped and why, error sources

Only the Python standard library is used. Every decision is also written to input_to_photon.log.
"""

import argparse
import csv
import json
import os
import statistics
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import join_logs  # noqa: E402

# moonlight-common-c MULTI_CONTROLLER tailA; logs written before the describe_input fix put it in the high 16 bits.
OLD_TAIL_A = 0x009C

STAGES = [
    # name, start column, end column, needs clock sync, explanation
    ("A50 queue", "c_queued_us", "c_sent_us", False, "Moonlight built the packet -> sent it"),
    ("input network", "h_sent_us", "h_recv_us", True, "A50 sent -> Legion received"),
    ("host inject", "h_recv_us", "h_inject_us", False, "Legion received -> Sunshine handed it to Windows"),
    ("app saw input", "h_inject_us", "f_seen_us", False, "injected -> flash-test read it (virtual pad + polling)"),
    ("app present", "f_seen_us", "f_present_return_us", False, "flash-test read it -> Present() returned"),
    ("app->Windows present", "f_render_us", "h_present_us", False, "flash-test started drawing -> Windows presented"),
    ("inject->Windows present", "h_inject_us", "h_present_us", False, "injected -> answer presented (app + compositor)"),
    ("present->capture", "h_present_us", "h_capture_us", False, "waiting for Sunshine's next capture"),
    ("capture->sent", "h_capture_us", "h_send_end_us", False, "convert + encode + packetize + send"),
    ("video network", "h_send_end_us", "h_complete_us", True, "last packet sent -> frame complete on the A50"),
    ("A50 decode", "c_complete_us", "c_decode_end_us", False, "complete -> decoded"),
    ("A50 display", "c_decode_end_us", "c_render_us", False, "decoded -> shown (MediaCodec render time)"),
    ("TOTAL A50 sent->shown", "c_sent_us", "c_render_us", False, "phone clock only"),
    ("TOTAL A50 built->shown", "c_queued_us", "c_render_us", False, "phone clock only"),
]

CSV_COLUMNS = [
    "press", "status", "notes", "source", "code", "new_bits", "hash", "merged_presses",
    "c_queued_us", "c_sent_us", "h_sent_us", "h_recv_us", "h_inject_us",
    "f_seq", "f_seen_us", "f_render_us", "f_present_return_us",
    "response_frame", "response_type", "response_bytes", "baseline_bytes", "threshold_bytes", "detect_method",
    "h_present_us", "h_capture_us", "h_send_end_us",
    "shown_frame", "frames_until_shown", "c_complete_us", "h_complete_us", "c_decode_end_us", "c_render_us", "h_render_us",
]


class Logger:
    """Detailed log of every decision (input_to_photon.log), plus warnings on stderr."""

    def __init__(self, path=None):
        self.lines = []
        self.path = path

    def info(self, text):
        self.lines.append("INFO  " + text)

    def warn(self, text):
        self.lines.append("WARN  " + text)
        print("warning: " + text, file=sys.stderr)

    def save(self):
        if self.path:
            with open(self.path, "w", encoding="utf-8") as f:
                f.write("\n".join(self.lines) + "\n")


def f(value):
    return join_logs.to_float(value)


# ---------------------------------------------------------------- presses


def pad_buttons(code, mask_old_tail):
    low = code & 0xFFFF
    high = (code >> 16) & 0xFFFF
    if mask_old_tail and high == OLD_TAIL_A:
        high = 0
    return low | (high << 16)


def find_presses(host_events, sources, dedupe_ms, log):
    """
    Button-down moments on the host, from input_recv.
    pad: a button bit that was clear in the previous gamepad packet; key_down; mouse_down.
    Presses closer than dedupe_ms to the previous kept press are merged into it, because
    flash-test shows one change for them.
    """
    recv = sorted((e for e in host_events if e.get("type") == "input_recv"), key=lambda e: float(e["t_us"]))
    pad_codes = [int(e.get("code", 0)) for e in recv if e.get("kind") == "pad"]
    mask_old_tail = bool(pad_codes) and all(((c >> 16) & 0xFFFF) == OLD_TAIL_A for c in pad_codes)
    if mask_old_tail:
        log.info("gamepad codes carry the old 0x9C tail in the high 16 bits (log made before the describe_input fix); ignoring it")

    presses = []
    previous_pad = 0  # buttons up when the session starts
    merged = 0
    for e in recv:
        kind = e.get("kind")
        t = float(e["t_us"])
        new_bits = 0
        if kind == "pad":
            buttons = pad_buttons(int(e.get("code", 0)), mask_old_tail)
            new_bits = buttons & ~previous_pad
            previous_pad = buttons
            if "pad" not in sources or not new_bits:
                continue
        elif kind == "key_down":
            if "key" not in sources:
                continue
        elif kind == "mouse_down":
            if "mouse" not in sources:
                continue
        else:
            continue
        if presses and (t - presses[-1]["h_recv_us"]) < dedupe_ms * 1000:
            presses[-1]["merged_presses"] += 1
            merged += 1
            continue
        presses.append({
            "source": kind,
            "code": e.get("code"),
            "new_bits": f"0x{new_bits:04x}" if kind == "pad" else "",
            "hash": e.get("hash"),
            "h_recv_us": t,
            "merged_presses": 0,
            "_recv_event": e,
        })
    log.info(f"found {len(presses)} presses ({merged} merged into an earlier press within {dedupe_ms:.0f} ms)")
    return presses


def attach_injects(presses, host_events, log):
    by_hash = {}
    for e in host_events:
        if e.get("type") == "input_inject":
            by_hash.setdefault(e.get("hash"), []).append(e)
    for queue in by_hash.values():
        queue.sort(key=lambda e: float(e["t_us"]))
    missing = 0
    for p in presses:
        queue = by_hash.get(p["hash"], [])
        match = next((e for e in queue if not e.get("_used") and float(e["t_us"]) >= p["h_recv_us"]), None)
        if match is None:
            missing += 1
            p["h_inject_us"] = None
            continue
        match["_used"] = True
        p["h_inject_us"] = float(match["t_us"])
    if missing:
        log.warn(f"{missing} presses have no input_inject with the same hash (batched with an earlier packet?)")


def attach_client_sends(presses, host_events, client_events, clock, log):
    """
    Find the A50's input_sent for each press.
    With a clock sync: the same hash, sent at most 500 ms before the host received it (latest one).
    Without: the n-th host packet with a hash is the n-th client packet with it (the control
    stream is reliable and ordered), which only works if the client log lost no events.
    """
    sent_by_hash = {}
    for e in client_events:
        if e.get("type") == "input_sent":
            sent_by_hash.setdefault(e.get("hash"), []).append(e)
    recv_index = {}
    occurrence = {}
    for e in sorted((e for e in host_events if e.get("type") == "input_recv"), key=lambda e: float(e["t_us"])):
        n = occurrence.get(e.get("hash"), 0)
        occurrence[e.get("hash")] = n + 1
        recv_index[id(e)] = n
    unmatched = 0
    for p in presses:
        candidates = sent_by_hash.get(p["hash"], [])
        chosen = None
        if clock:
            best = None
            for e in candidates:
                t_host = join_logs.client_to_host(f(e.get("t_us")), clock)
                if t_host is None:
                    continue
                if p["h_recv_us"] - 500_000 <= t_host <= p["h_recv_us"] + 20_000:
                    if best is None or t_host > best[0]:
                        best = (t_host, e)
            chosen = best[1] if best else None
        else:
            n = recv_index.get(id(p["_recv_event"]))
            if n is not None and n < len(candidates):
                chosen = candidates[n]
        if chosen is None:
            unmatched += 1
            p["c_sent_us"] = p["c_queued_us"] = p["h_sent_us"] = None
            continue
        p["c_sent_us"] = f(chosen.get("t_us"))
        p["c_queued_us"] = f(chosen.get("t_queued_us"))
        p["h_sent_us"] = join_logs.client_to_host(p["c_sent_us"], clock) if clock else None
    if client_events and unmatched:
        log.warn(f"{unmatched} presses have no matching input_sent in the client log")
    if not clock and client_events:
        log.warn("no clock sync in the client log: phone and PC stages cannot be split, presses matched by order")


# ---------------------------------------------------------------- flash-test log


def read_flash(flash_dir, host_meta, log):
    if not flash_dir:
        return []
    meta = join_logs.read_json(os.path.join(flash_dir, "session_flash.json"))
    rows = join_logs.read_csv(os.path.join(flash_dir, "flash_events.csv"))
    t0_qpc = host_meta.get("t0_qpc_us")
    if t0_qpc in (None, -1):
        log.warn("host session.json has no t0_qpc_us (host built before input-to-photon?), flash-test log not used")
        return []
    events = []
    for r in rows:
        seen = f(r.get("t_seen_qpc_us"))
        if seen is None:
            continue
        events.append({
            "seq": r.get("seq"),
            "f_seen_us": seen - t0_qpc,
            "f_render_us": f(r.get("t_render_qpc_us")) - t0_qpc,
            "f_present_return_us": f(r.get("t_present_return_qpc_us")) - t0_qpc,
            "source": r.get("source"),
        })
    log.info(f"flash-test log: {len(events)} presses, mode {meta.get('mode', '?')}, tearing {meta.get('tearing', '?')}, "
             f"display {meta.get('width', '?')}x{meta.get('height', '?')}@{meta.get('refresh_hz', '?')} Hz")
    return sorted(events, key=lambda e: e["f_seen_us"])


def attach_flash(presses, flash_events, window_ms, log):
    if not flash_events:
        return
    start = 0
    matched = 0
    for p in presses:
        anchor = p.get("h_inject_us") or p["h_recv_us"]
        for i in range(start, len(flash_events)):
            e = flash_events[i]
            if e["f_seen_us"] < anchor - 2_000:  # 2 ms tolerance for QPC vs steady_clock reading order
                continue
            if e["f_seen_us"] > anchor + window_ms * 1000:
                break
            p.update({k: e[k] for k in ("f_seen_us", "f_render_us", "f_present_return_us")})
            p["f_seq"] = e["seq"]
            start = i + 1
            matched += 1
            break
    log.info(f"flash-test: {matched} of {len(presses)} presses matched to a flash-test press")


# ---------------------------------------------------------------- response frame


def find_response(p, frames, args, log):
    """First large frame captured after the press was injected (or received)."""
    anchor = p.get("h_inject_us") or p["h_recv_us"]
    base = [r for r in frames if anchor - args.baseline_ms * 1000 <= r["capture"] < anchor]
    if not base:
        return None, "no frames before the press"
    baseline = statistics.median(r["bytes"] for r in base)
    threshold = max(args.ratio * baseline, baseline + args.min_jump_bytes)
    p["baseline_bytes"] = round(baseline)
    p["threshold_bytes"] = round(threshold)
    for r in frames:
        if r["capture"] <= anchor:
            continue
        if r["capture"] > anchor + args.window_ms * 1000:
            break
        if r["bytes"] >= threshold:
            return r, None
    return None, f"no frame above {threshold:.0f} bytes within {args.window_ms:.0f} ms"


def find_by_flash(p, frames):
    """First frame Windows presented after flash-test started drawing the answer."""
    if p.get("f_render_us") is None:
        return None
    for r in frames:
        if r["present"] is not None and r["present"] >= p["f_render_us"] and r["capture"] > p["f_render_us"]:
            return r
    return None


def attach_responses(presses, host_rows, args, log):
    frames = []
    for row in host_rows:
        capture = f(row.get("t_capture_us"))
        if capture is None:
            continue
        frames.append({
            "frame": int(row["frame"]),
            "type": row.get("type", ""),
            "bytes": int(float(row.get("bytes") or 0)),
            "present": f(row.get("t_present_us")),
            "capture": capture,
            "send_end": f(row.get("t_send_end_us")),
        })
    frames.sort(key=lambda r: r["capture"])
    for p in presses:
        notes = []
        r, why = find_response(p, frames, args, log)
        method = "size"
        if r is not None and r["type"] in ("I", "R"):
            notes.append(f"large frame {r['frame']} is a {'keyframe' if r['type'] == 'I' else 'recovery frame'}")
            if p.get("f_render_us") is None:
                p["status"] = "skipped"
                p["notes"] = "; ".join(notes + ["no flash-test log to confirm it"])
                continue
        if r is not None and r["present"] is not None and r["present"] < (p.get("h_inject_us") or p["h_recv_us"]):
            notes.append(f"large frame {r['frame']} was presented before the press")
            r = None
        flash_frame = find_by_flash(p, frames)
        if flash_frame is not None:
            if r is None:
                r, method = flash_frame, "flash_log"
                notes.append("found by the flash-test log, not by size")
            elif r["frame"] != flash_frame["frame"]:
                notes.append(f"size says frame {r['frame']}, flash-test log says {flash_frame['frame']}")
                p["size_vs_flash_frames"] = r["frame"] - flash_frame["frame"]
            else:
                p["size_vs_flash_frames"] = 0
        if r is None:
            p["status"] = "no_response"
            p["notes"] = "; ".join(notes + [why or "no response frame"])
            continue
        p.update({
            "response_frame": r["frame"],
            "response_type": r["type"],
            "response_bytes": r["bytes"],
            "detect_method": method,
            "h_present_us": r["present"],
            "h_capture_us": r["capture"],
            "h_send_end_us": r["send_end"],
            "status": "ok",
            "notes": "; ".join(notes),
        })


# ---------------------------------------------------------------- photon


def attach_photons(presses, client_rows, clock, log):
    if not client_rows:
        return
    by_frame = {}
    for row in client_rows:
        try:
            by_frame[int(row["frame"])] = row
        except (KeyError, ValueError):
            continue
    next_shown = 0
    for p in presses:
        if p.get("status") != "ok":
            continue
        start = p["response_frame"]
        for frame in range(start, start + 60):
            row = by_frame.get(frame)
            if row is None:
                continue
            render = f(row.get("c_render_us"))
            if render is None or str(row.get("rendered", "1")) == "0":
                continue
            p["shown_frame"] = frame
            p["frames_until_shown"] = frame - start
            p["c_render_us"] = render
            p["c_complete_us"] = f(by_frame[start].get("c_complete_us")) if start in by_frame else f(row.get("c_complete_us"))
            p["c_decode_end_us"] = f(by_frame[start].get("c_decode_end_us")) if start in by_frame else f(row.get("c_decode_end_us"))
            if frame != start:
                next_shown += 1
                reason = "not received" if start not in by_frame else "no render time"
                p["notes"] = "; ".join(x for x in (p.get("notes"), f"answer frame {reason} on the A50, shown with frame {frame}") if x)
                # Stages after the answer frame belong to the frame that was shown.
                p["c_complete_us"] = f(row.get("c_complete_us"))
                p["c_decode_end_us"] = f(row.get("c_decode_end_us"))
            break
        else:
            p["status"] = "not_shown"
            p["notes"] = "; ".join(x for x in (p.get("notes"), "no shown frame on the A50 within 60 frames") if x)
            continue
        if clock:
            p["h_complete_us"] = join_logs.client_to_host(p.get("c_complete_us"), clock)
            p["h_render_us"] = join_logs.client_to_host(p.get("c_render_us"), clock)
    if next_shown:
        log.info(f"{next_shown} presses: the answer frame had no render time on the A50, the next shown frame was used")


# ---------------------------------------------------------------- report


def stage_ms(p, start, end):
    a, b = p.get(start), p.get(end)
    if a is None or b is None:
        return None
    return (b - a) / 1000.0


def stats_line(name, values, explanation):
    if not values:
        return f"{name:<24}{0:>5}{'-':>9}{'-':>9}{'-':>9}{'-':>9}{'-':>9}  {explanation}"
    return (f"{name:<24}{len(values):>5}{statistics.median(values):>9.2f}{join_logs.percentile(values, 90):>9.2f}"
            f"{join_logs.percentile(values, 95):>9.2f}{max(values):>9.2f}{statistics.fmean(values):>9.2f}  {explanation}")


def build_report(presses, host_meta, client_meta, clock, flash_events, args):
    ok = [p for p in presses if p.get("status") == "ok" and p.get("c_render_us") is not None]
    lines = [f"Sunshine01 input-to-photon, host session {host_meta.get('session_id', '?')}"]
    lines.append(
        f"Stream {host_meta.get('width', '?')}x{host_meta.get('height', '?')}@{host_meta.get('framerate', '?')} "
        f"{host_meta.get('codec', '?')} {host_meta.get('bitrate_kbps', '?')} kbps, adaptive {host_meta.get('adaptive_bitrate', '?')}"
    )
    if client_meta and client_meta.get("host_session_id") not in (None, "", host_meta.get("session_id")):
        lines.append(f"WARNING: client log belongs to host session {client_meta.get('host_session_id')}, not this one.")
    counts = {}
    for p in presses:
        counts[p.get("status", "?")] = counts.get(p.get("status", "?"), 0) + 1
    lines.append(f"Presses: {len(presses)} found, {len(ok)} measured end to end; " + ", ".join(f"{k} {v}" for k, v in sorted(counts.items())))
    lines.append("")
    lines.append(f"{'stage':<24}{'n':>5}{'median':>9}{'p90':>9}{'p95':>9}{'max':>9}{'mean':>9}  (ms)")
    measured = [p for p in presses if p.get("status") == "ok"]
    for name, start, end, needs_clock, explanation in STAGES:
        if needs_clock and not clock:
            continue
        if start.startswith("f_") or end.startswith("f_"):
            if not flash_events:
                continue
        values = [v for v in (stage_ms(p, start, end) for p in measured) if v is not None]
        lines.append(stats_line(name, values, explanation))
    lines.append("")

    shown_next = sum(1 for p in ok if p.get("frames_until_shown"))
    if ok:
        lines.append(f"Answer frame shown itself on the A50: {len(ok) - shown_next} of {len(ok)}; "
                     f"shown with a later frame: {shown_next} (adds up to one frame to those presses)")
    by_method = {}
    for p in measured:
        by_method[p.get("detect_method")] = by_method.get(p.get("detect_method"), 0) + 1
    lines.append("Answer frame found by: " + ", ".join(f"{k} {v}" for k, v in sorted(by_method.items())))
    agree = [p["size_vs_flash_frames"] for p in presses if "size_vs_flash_frames" in p]
    if agree:
        same = sum(1 for d in agree if d == 0)
        lines.append(f"Frame size and flash-test log agree on the answer frame: {same} of {len(agree)}")
    lines.append("")

    lines.append("How precise this is")
    if clock:
        lines.append(f"- Clock sync: offset {clock['offset_us'] / 1000:.3f} ms, drift {clock['drift_ppm']:.1f} ppm, "
                     f"RTT min {clock['rtt_us_min'] / 1000:.2f} ms. Stages that cross devices (input network, video network) "
                     f"are good to about +/- {clock['rtt_us_min'] / 2000:.2f} ms. The TOTAL lines use only the phone clock.")
    else:
        lines.append("- No clock sync: only phone-only and PC-only stages are shown.")
    lines.append("- A50 display time is MediaCodec's render timestamp: when the frame was latched for the screen, "
                 "about one 16.7 ms refresh of uncertainty, and not the panel's pixel response.")
    lines.append("- present->capture is real waiting (Sunshine captures at the stream rate), not measurement error.")
    lines.append("- Not in the numbers: controller -> Android -> Moonlight (GameSir G8 and Android input), the A50 panel's "
                 "response, and a real game's own reaction time (flash-test answers within one poll period).")
    lines.append(f"- Detection: large frame = at least {args.ratio:g}x the median of the {args.baseline_ms:.0f} ms before the "
                 f"press and {args.min_jump_bytes} bytes more. Keep flash-test alone on screen and wait about a second between presses.")
    lines.append("")

    problems = [p for p in presses if p.get("status") != "ok" or p.get("notes")]
    if problems:
        lines.append("Presses with notes (all are in input_to_photon.csv)")
        for p in problems[:40]:
            lines.append(f"  press {p['press']}: {p.get('status')} - {p.get('notes')}")
        if len(problems) > 40:
            lines.append(f"  ... {len(problems) - 40} more")
    return lines


def write_csv(path, presses):
    with open(path, "w", newline="", encoding="utf-8") as fh:
        writer = csv.writer(fh)
        stage_names = [name for name, *_ in STAGES]
        writer.writerow(CSV_COLUMNS + [f"{n} ms" for n in stage_names])
        for p in presses:
            row = []
            for c in CSV_COLUMNS:
                v = p.get(c)
                row.append("" if v is None else (f"{v:.0f}" if isinstance(v, float) else v))
            for _, start, end, *_ in STAGES:
                v = stage_ms(p, start, end)
                row.append("" if v is None else f"{v:.3f}")
            writer.writerow(row)


def analyze(args):
    out_dir = args.out or args.host_dir
    os.makedirs(out_dir, exist_ok=True)
    log = Logger(os.path.join(out_dir, "input_to_photon.log"))

    host_meta = join_logs.read_json(os.path.join(args.host_dir, "session.json"))
    host_rows = join_logs.read_csv(os.path.join(args.host_dir, "host_frames.csv"))
    host_events = join_logs.read_jsonl(os.path.join(args.host_dir, "host_events.jsonl"))
    log.info(f"host {args.host_dir}: {len(host_rows)} frames, {len(host_events)} events")
    if not host_rows:
        print(f"error: no host_frames.csv rows in {args.host_dir}", file=sys.stderr)
        return None, None, 2

    client_meta, client_rows, client_events = {}, [], []
    if args.client_dir:
        client_meta = join_logs.read_json(os.path.join(args.client_dir, "session.json"))
        client_rows = join_logs.read_csv(os.path.join(args.client_dir, "client_frames.csv"))
        client_events = join_logs.read_jsonl(os.path.join(args.client_dir, "client_events.jsonl"))
        log.info(f"client {args.client_dir}: {len(client_rows)} frames, {len(client_events)} events")
    clock = join_logs.fit_clock(join_logs.time_sync_samples(client_events)) if client_events else None
    if clock:
        log.info(f"clock sync: offset {clock['offset_us']:.0f} us, drift {clock['drift_ppm']:.2f} ppm, rtt min {clock['rtt_us_min']:.0f} us, "
                 f"{clock['used']}/{clock['total']} samples")

    sources = {s.strip() for s in args.sources.split(",") if s.strip()}
    presses = find_presses(host_events, sources, args.dedupe_ms, log)
    attach_injects(presses, host_events, log)
    attach_client_sends(presses, host_events, client_events, clock, log)
    flash_events = read_flash(args.flash_dir, host_meta, log)
    attach_flash(presses, flash_events, args.window_ms, log)
    attach_responses(presses, host_rows, args, log)
    attach_photons(presses, client_rows, clock, log)
    for i, p in enumerate(presses, 1):
        p["press"] = i
        p.pop("_recv_event", None)
        log.info(f"press {i}: {p.get('status')} frame={p.get('response_frame')} bytes={p.get('response_bytes')} "
                 f"baseline={p.get('baseline_bytes')} shown={p.get('shown_frame')} "
                 f"total={stage_ms(p, 'c_sent_us', 'c_render_us')} ms {p.get('notes') or ''}")

    lines = build_report(presses, host_meta, client_meta, clock, flash_events, args)
    write_csv(os.path.join(out_dir, "input_to_photon.csv"), presses)
    with open(os.path.join(out_dir, "input_to_photon.txt"), "w", encoding="utf-8") as fh:
        fh.write("\n".join(lines) + "\n")
    log.save()
    return presses, lines, 0


def build_parser():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("host_dir", help="host session folder (Sunshine's latency_logs\\<session>)")
    parser.add_argument("client_dir", nargs="?", help="client session folder (Moonlight S01's latency_logs\\<session>)")
    parser.add_argument("--flash-dir", help="flash-test log folder (flash-test\\logs\\flash_<date>)")
    parser.add_argument("--out", help="output folder (default: the host folder)")
    parser.add_argument("--sources", default="pad,key,mouse", help="which presses count: pad,key,mouse (default all)")
    parser.add_argument("--window-ms", type=float, default=500.0, help="how long after a press to look for the answer frame")
    parser.add_argument("--baseline-ms", type=float, default=300.0, help="frames before the press used as the 'still screen' size")
    parser.add_argument("--ratio", type=float, default=3.0, help="answer frame must be this many times the still-screen size")
    parser.add_argument("--min-jump-bytes", type=int, default=3000, help="and at least this many bytes bigger")
    parser.add_argument("--dedupe-ms", type=float, default=100.0, help="presses closer than this count as one")
    return parser


def main(argv=None):
    args = build_parser().parse_args(argv)

    presses, lines, code = analyze(args)
    if code:
        return code
    print("\n".join(lines))
    out_dir = args.out or args.host_dir
    print(f"\nWrote {os.path.join(out_dir, 'input_to_photon.csv')}, input_to_photon.txt and input_to_photon.log")
    return 0


if __name__ == "__main__":
    sys.exit(main())
