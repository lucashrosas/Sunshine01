"""Unit tests for join_logs.py. Run with: python -m unittest tools/latency/test_join_logs.py"""

import csv
import json
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import join_logs  # noqa: E402

HOST_HEADER = [
    "frame", "type", "bytes", "t_present_us", "t_capture_us", "t_dequeue_us", "t_convert_end_us",
    "t_encode_start_us", "t_encode_end_us", "t_send_start_us", "t_send_end_us",
]
CLIENT_HEADER = ["frame", "type"] + join_logs.CLIENT_TIME_COLUMNS
OFFSET_US = 5_000_000  # host clock = client clock + 5 s


def read_text(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def write_session(folder, host=True, frames=120, drop=(), stutter_at=None):
    os.makedirs(folder, exist_ok=True)
    period = 16_667
    if host:
        with open(os.path.join(folder, "session.json"), "w") as f:
            json.dump({"session_id": "abc", "framerate": 60, "width": 1920, "height": 1080}, f)
        with open(os.path.join(folder, "host_frames.csv"), "w", newline="") as f:
            w = csv.writer(f)
            w.writerow(HOST_HEADER)
            t = 1_000_000
            for n in range(1, frames + 1):
                if stutter_at == n:
                    t += 3 * period
                w.writerow([n, "P", 50_000, t, t + 2_000, t + 2_100, t + 2_500, t + 2_600, t + 5_600, t + 5_700, t + 6_200])
                t += period
        events = [
            {"t_us": 2_000_000, "type": "input_recv", "kind": "key_down", "hash": "0000beef", "code": 65},
            {"t_us": 2_000_300, "type": "input_inject", "kind": "key_down", "hash": "0000beef", "code": 65, "batched": 0},
        ]
        with open(os.path.join(folder, "host_events.jsonl"), "w") as f:
            for e in events:
                f.write(json.dumps(e) + "\n")
    else:
        with open(os.path.join(folder, "session.json"), "w") as f:
            json.dump({"side": "client", "host_session_id": "abc"}, f)
        with open(os.path.join(folder, "client_frames.csv"), "w", newline="") as f:
            w = csv.writer(f)
            w.writerow(CLIENT_HEADER)
            t = 1_000_000 - OFFSET_US
            for n in range(1, frames + 1):
                if stutter_at == n:
                    t += 3 * period
                if n not in drop:
                    w.writerow([n, "P", t + 8_000, t + 9_000, t + 9_200, t + 14_000, t + 20_000])
                t += period
        with open(os.path.join(folder, "client_events.jsonl"), "w") as f:
            for i in range(20):
                t1 = 100_000 * i
                rtt_half = 3_000 + (i % 4) * 2_000
                t2 = t1 + OFFSET_US + rtt_half
                t3 = t2 + 100
                t4 = t3 - OFFSET_US + rtt_half
                f.write(json.dumps({"t_us": t4, "type": "time_sync", "t1": t1, "t2": t2, "t3": t3, "t4": t4}) + "\n")
            f.write(json.dumps({"t_us": 2_000_000 - OFFSET_US - 4_000, "t_queued_us": 2_000_000 - OFFSET_US - 4_200,
                                "type": "input_sent", "kind": "key_down", "hash": "0000beef", "code": 65}) + "\n")


class FitClockTest(unittest.TestCase):
    def test_recovers_offset_from_symmetric_samples(self):
        samples = [{"t1": 0, "t2": 5_003_000, "t3": 5_003_100, "t4": 6_100}]
        clock = join_logs.fit_clock(samples)
        self.assertAlmostEqual(clock["offset_us"], 5_000_000, delta=1)
        self.assertEqual(clock["rtt_us_min"], 6_000)

    def test_prefers_lowest_rtt_samples(self):
        good = [{"t1": i, "t2": i + 5_001_000, "t3": i + 5_001_000, "t4": i + 2_000} for i in range(0, 30, 10)]
        bad = [{"t1": 100 + i, "t2": 100 + i + 5_030_000, "t3": 100 + i + 5_030_000, "t4": 100 + i + 31_000}
               for i in range(9)]
        clock = join_logs.fit_clock(good + bad)
        self.assertAlmostEqual(clock["offset_us"], 5_000_000, delta=10)

    def test_returns_none_without_samples(self):
        self.assertIsNone(join_logs.fit_clock([]))
        self.assertIsNone(join_logs.fit_clock([{"t1": 1}]))


class StabilityTest(unittest.TestCase):
    def test_counts_stutters(self):
        times = [i * 16_667 for i in range(60)]
        times = times[:30] + [t + 50_000 for t in times[30:]]
        stab = join_logs.frame_stability(times, 16.667)
        self.assertEqual(stab["stutters"], 1)
        self.assertGreater(stab["max"], 60)

    def test_needs_two_frames(self):
        self.assertIsNone(join_logs.frame_stability([1.0], 16.667))


class PercentileTest(unittest.TestCase):
    def test_nearest_rank(self):
        self.assertEqual(join_logs.percentile([1, 2, 3, 4], 50), 2)
        self.assertEqual(join_logs.percentile([1, 2, 3, 4], 95), 4)
        self.assertIsNone(join_logs.percentile([], 50))


def write_host_system(folder, rows=10, bad_at=None):
    """host_system.csv with one sample a second from t=1.5 s; RSSI drops at sample bad_at."""
    header = ["t_us", "interval_ms", "gpu_util_pct", "gpu_throttle", "cpu_util_pct", "net_if_type",
              "wifi_rssi_dbm", "wifi_channel", "wifi_band_ghz", "wifi_phy", "power_source", "power_mode"]
    with open(os.path.join(folder, "host_system.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(header)
        for i in range(rows):
            rssi = -75 if i == bad_at else -50
            throttle = "sw_power_cap" if i == bad_at else "none"
            w.writerow([1_500_000 + i * 1_000_000, "" if i == 0 else 1000, 80, throttle, 30, "wifi", rssi, 52, 5, "ax",
                        "ac", "best_performance"])
    with open(os.path.join(folder, "host_system.json"), "w") as f:
        json.dump({"schema": 1, "gpu_name": "RTX 3050", "interval_ms": 1000}, f)


class HostStateTest(unittest.TestCase):
    def test_trouble_samples_are_compared(self):
        system_rows = [{"t_us": str(1_000_000 * i), "wifi_rssi_dbm": str(-75 if i == 3 else -50)} for i in range(1, 6)]
        events = [{"t_us": 2_600_000, "type": "rfi_request"}, {"t_us": 2_700_000, "type": "client_fec", "unrecoverable": False}]
        lines = join_logs.host_state_lines({}, system_rows, events, [], 16.667)
        text = "\n".join(lines)
        self.assertIn("trouble samples: 1 of 5", text)
        rssi = next(line for line in lines if "Wi-Fi RSSI" in line)
        self.assertTrue(rssi.rstrip().endswith("-75"), rssi)
        self.assertIn("-50", rssi.split()[-2])

    def test_stutters_count_as_trouble(self):
        joined = [{"t_send_end_us": t} for t in (1_000_000, 1_016_667, 1_100_000, 1_116_667)]
        self.assertEqual(join_logs.trouble_times([], joined, 16.667), [1_100_000])

    def test_without_file(self):
        lines = join_logs.host_state_lines({}, [], [], [], 16.667)
        self.assertIn("no host_system.csv", lines[1])
        lines = join_logs.host_state_lines({}, [], [{"type": "host_telemetry", "available": False}], [], 16.667)
        self.assertIn("no counters could be read", lines[1])


class EndToEndTest(unittest.TestCase):
    def test_host_only(self):
        with tempfile.TemporaryDirectory() as tmp:
            host = os.path.join(tmp, "host")
            write_session(host)
            self.assertEqual(join_logs.main([host]), 0)
            summary = read_text(os.path.join(host, "summary.txt"))
            self.assertIn("Host only", summary)
            self.assertIn("encode", summary)
            self.assertIn("host recv->inject", summary)

    def test_joined(self):
        with tempfile.TemporaryDirectory() as tmp:
            host, client, out = (os.path.join(tmp, n) for n in ("host", "client", "out"))
            write_session(host, stutter_at=50)
            write_session(client, host=False, drop={7, 8}, stutter_at=50)
            self.assertEqual(join_logs.main([host, client, "--out", out]), 0)
            summary = read_text(os.path.join(out, "summary.txt"))
            self.assertIn("not logged by the client: 2", summary)
            self.assertIn("stutters 1", summary)
            with open(os.path.join(out, "joined_frames.csv")) as f:
                rows = list(csv.DictReader(f))
            self.assertEqual(len(rows), 120)
            total = float(rows[0]["TOTAL present->render ms"])
            self.assertAlmostEqual(total, 20.0, delta=0.5)
            network = float(rows[0]["network (first packet) ms"])
            self.assertAlmostEqual(network, 8.0 - 5.7, delta=0.5)

            host_events = join_logs.read_jsonl(os.path.join(host, "host_events.jsonl"))
            client_events = join_logs.read_jsonl(os.path.join(client, "client_events.jsonl"))
            clock = join_logs.fit_clock(join_logs.time_sync_samples(client_events))
            matches = join_logs.match_inputs(host_events, client_events, clock)
            self.assertEqual(len(matches), 1)
            self.assertAlmostEqual(matches[0]["network_ms"], 4.0, delta=0.5)
            self.assertAlmostEqual(matches[0]["inject_ms"], 0.3, delta=0.01)
            self.assertAlmostEqual(matches[0]["queued_ms"], 0.2, delta=0.01)

    def test_host_system_report(self):
        with tempfile.TemporaryDirectory() as tmp:
            host = os.path.join(tmp, "host")
            write_session(host)
            write_host_system(host, bad_at=1)
            with open(os.path.join(host, "host_events.jsonl"), "a") as f:
                f.write(json.dumps({"t_us": 2_000_000, "type": "idr_request"}) + "\n")
                f.write(json.dumps({"t_us": 2_100_000, "type": "wifi_roam", "from_ap": 1, "to_ap": 2}) + "\n")
            self.assertEqual(join_logs.main([host]), 0)
            summary = read_text(os.path.join(host, "summary.txt"))
            self.assertIn("Host state (host_system.csv)", summary)
            self.assertIn("gpu_name RTX 3050", summary)
            self.assertIn("samples 10 every 1000 ms", summary)
            self.assertIn("trouble samples: 1 of 10", summary)
            self.assertIn("GPU clock limits: sw_power_cap in 1 samples", summary)
            self.assertIn("link: wifi, 802.11ax, 5 GHz, channel 52", summary)
            self.assertIn("power: ac best_performance", summary)
            self.assertIn("wifi_roam (from_ap 1, to_ap 2)", summary)

    def test_missing_host_rows_is_an_error(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(join_logs.main([tmp]), 2)


if __name__ == "__main__":
    unittest.main()
