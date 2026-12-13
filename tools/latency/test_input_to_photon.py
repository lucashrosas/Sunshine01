"""Unit tests for input_to_photon.py. Run with: python -m unittest tools/latency/test_input_to_photon.py"""

import csv
import json
import os
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import input_to_photon  # noqa: E402
import join_logs  # noqa: E402

PERIOD = 16_667
OFFSET_US = 5_000_000  # host clock = client clock + 5 s (plus drift)
DRIFT_PPM = 20.0
T0_QPC_US = 1_000_000_000
A_BUTTON = 0x1000
OLD_TAIL = 0x009C << 16


def host_to_client(t_host):
    # Inverse of client_to_host with the anchor at 0: host = client + offset + drift * client.
    return (t_host - OFFSET_US) / (1 + DRIFT_PPM / 1e6)


class Scenario:
    """Builds host, client and flash-test logs with known delays and remembers the expected numbers."""

    def __init__(self, root, presses_at_ms, old_tail=True, unrendered=(), idr_for=(), with_flash=True, double_at=None):
        self.root = root
        self.host_dir = os.path.join(root, "host")
        self.client_dir = os.path.join(root, "client")
        self.flash_dir = os.path.join(root, "flash")
        for d in (self.host_dir, self.client_dir, self.flash_dir):
            os.makedirs(d, exist_ok=True)
        self.expected = []
        tail = OLD_TAIL if old_tail else 0
        duration = 12_000_000
        host_events, client_events, flash_rows = [], [], []

        # Clock sync every 200 ms, RTT 4 ms.
        for i, t in enumerate(range(100_000, duration, 200_000)):
            c1 = host_to_client(t)
            half = 2_000 + (i * 7919 % 13) * 300  # 2 to 5.6 ms each way, symmetric
            host_mid = t + half
            client_events.append({"t_us": c1 + 2 * half, "type": "time_sync", "seq": i, "t1": c1, "t2": host_mid,
                                  "t3": host_mid, "t4": c1 + 2 * half, "host_session_id": "abc"})

        # Presses: A down then A up 80 ms later. Every A-down packet has the same bytes (same hash).
        answers = {}  # capture frame index -> press index
        press_list = list(presses_at_ms)
        if double_at is not None:
            press_list.append(double_at)
        press_list.sort()
        for n, at_ms in enumerate(press_list):
            recv = at_ms * 1000
            sent_client = host_to_client(recv - 3_000)  # 3 ms network
            inject = recv + 150
            is_double = double_at is not None and at_ms == double_at
            down = (0x2000 | tail, "bbbb0001") if is_double else (A_BUTTON | tail, "aaaa0001")  # B for the quick second press
            for t_host, code, h in ((recv, down[0], down[1]), (recv + 80_000, 0 | tail, "aaaa0000")):
                host_events.append({"t_us": t_host, "type": "input_recv", "kind": "pad", "hash": h, "code": code, "magic": "0000000c"})
                host_events.append({"t_us": t_host + 150, "type": "input_inject", "kind": "pad", "hash": h, "code": code, "batched": 0})
                c_sent = host_to_client(t_host - 3_000)
                client_events.append({"t_us": c_sent, "type": "input_sent", "t_queued_us": c_sent - 200, "hash": h, "magic": "0000000c", "size": 34})
            if is_double:
                continue  # merged into the previous press: no screen change of its own
            seen = inject + 700
            render = seen + 50
            present_return = render + 300
            dwm_present = render + 4_000
            flash_rows.append({"seq": n + 1, "source": "pad", "user": 0, "buttons": "A", "new_buttons": "A", "packet": n,
                               "t_seen_qpc_us": seen + T0_QPC_US, "t_render_qpc_us": render + T0_QPC_US,
                               "t_present_return_qpc_us": present_return + T0_QPC_US, "pattern": 1, "present_hr": "0x0",
                               "since_last_poll_us": 500})
            frame_index = dwm_present // PERIOD + 1  # first capture after Windows presented it
            answers[frame_index] = len(self.expected)
            self.expected.append({"sent_client": sent_client, "recv": recv, "inject": inject, "frame": frame_index + 1,
                                  "dwm_present": dwm_present, "idr": len(self.expected) in idr_for,
                                  "unrendered": len(self.expected) in unrendered})

        # Host frames: one per period, 300 bytes when still, 40 KB on the answer, then a short tail.
        host_rows, client_rows = [], []
        last_present = 0
        tail_left = 0
        for i in range(duration // PERIOD):
            capture = i * PERIOD + 500
            frame = i + 1
            kind, size, present = "P", 300, last_present
            if i in answers:
                exp = self.expected[answers[i]]
                size, present = 40_000, exp["dwm_present"]
                kind = "I" if exp["idr"] else "P"
                tail_left = 2
                exp["capture"] = capture
            elif tail_left:
                size = 2_000
                tail_left -= 1
            last_present = present
            send_end = capture + 6_000
            host_rows.append({"frame": frame, "type": kind, "bytes": size, "t_present_us": present, "t_capture_us": capture,
                              "t_encode_start_us": capture + 1_000, "t_encode_end_us": capture + 4_000,
                              "t_send_start_us": capture + 4_100, "t_send_end_us": send_end})
            complete = send_end + 5_000
            decode_end = complete + 4_000
            render = decode_end + 20_000
            rendered = True
            for exp in self.expected:
                if exp["frame"] == frame:
                    exp["send_end"] = send_end
                    if exp["unrendered"]:
                        rendered = False
            row = {"frame": frame, "type": kind, "c_first_packet_us": host_to_client(send_end - 2_000) ,
                   "c_complete_us": host_to_client(complete), "c_decode_submit_us": host_to_client(complete + 200),
                   "c_decode_end_us": host_to_client(decode_end), "c_render_us": host_to_client(render) if rendered else "",
                   "rendered": 1 if rendered else 0}
            client_rows.append(row)
            for exp in self.expected:
                if exp["frame"] == frame and rendered:
                    exp["shown_frame"] = frame
                    exp["render_client"] = row["c_render_us"]
                elif exp["frame"] == frame - 1 and exp["unrendered"] and "shown_frame" not in exp:
                    exp["shown_frame"] = frame
                    exp["render_client"] = row["c_render_us"]

        host_events.sort(key=lambda e: e["t_us"])
        self._write_json(self.host_dir, "session.json", {"session_id": "abc", "framerate": 60, "width": 1920, "height": 1080,
                                                         "codec": "hevc", "bitrate_kbps": 20000, "t0_qpc_us": T0_QPC_US})
        self._write_csv(self.host_dir, "host_frames.csv", host_rows)
        self._write_jsonl(self.host_dir, "host_events.jsonl", host_events)
        self._write_json(self.client_dir, "session.json", {"host_session_id": "abc"})
        self._write_csv(self.client_dir, "client_frames.csv", client_rows)
        self._write_jsonl(self.client_dir, "client_events.jsonl", client_events)
        if with_flash:
            self._write_json(self.flash_dir, "session_flash.json", {"mode": "event", "tearing": True, "width": 2560, "height": 1600, "refresh_hz": 165})
            self._write_csv(self.flash_dir, "flash_events.csv", flash_rows)

    @staticmethod
    def _write_json(folder, name, data):
        with open(os.path.join(folder, name), "w", encoding="utf-8") as fh:
            json.dump(data, fh)

    @staticmethod
    def _write_jsonl(folder, name, events):
        with open(os.path.join(folder, name), "w", encoding="utf-8") as fh:
            for e in events:
                fh.write(json.dumps(e) + "\n")

    @staticmethod
    def _write_csv(folder, name, rows):
        with open(os.path.join(folder, name), "w", newline="", encoding="utf-8") as fh:
            writer = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
            writer.writeheader()
            writer.writerows(rows)

    def run(self, *extra, flash=True):
        argv = [self.host_dir, self.client_dir, "--out", os.path.join(self.root, "out")] + list(extra)
        if flash:
            argv += ["--flash-dir", self.flash_dir]
        presses, lines, code = input_to_photon.analyze(input_to_photon.build_parser().parse_args(argv))
        assert code == 0
        return presses, lines


class InputToPhotonTest(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.mkdtemp(prefix="i2p_")

    def tearDown(self):
        shutil.rmtree(self.root, ignore_errors=True)

    def test_every_press_finds_its_frame_and_total(self):
        s = Scenario(self.root, [1000, 2000, 3000, 4000, 5000])
        presses, lines = s.run()
        self.assertEqual(len(presses), 5)
        for p, exp in zip(presses, s.expected):
            self.assertEqual(p["status"], "ok", p.get("notes"))
            self.assertEqual(p["response_frame"], exp["frame"])
            self.assertEqual(p["detect_method"], "size")
            self.assertEqual(p.get("size_vs_flash_frames"), 0)
            total = (p["c_render_us"] - p["c_sent_us"]) / 1000
            self.assertAlmostEqual(total, (exp["render_client"] - exp["sent_client"]) / 1000, places=3)
            # Host-clock stages land on the generated delays.
            self.assertAlmostEqual(input_to_photon.stage_ms(p, "h_sent_us", "h_recv_us"), 3.0, delta=0.2)
            self.assertAlmostEqual(input_to_photon.stage_ms(p, "h_recv_us", "h_inject_us"), 0.15, delta=0.001)
            self.assertAlmostEqual(input_to_photon.stage_ms(p, "h_inject_us", "f_seen_us"), 0.7, delta=0.001)
            self.assertAlmostEqual(input_to_photon.stage_ms(p, "f_render_us", "h_present_us"), 4.0, delta=0.001)
            self.assertAlmostEqual(input_to_photon.stage_ms(p, "h_send_end_us", "h_complete_us"), 5.0, delta=0.2)
        text = "\n".join(lines)
        self.assertIn("TOTAL A50 sent->shown", text)
        self.assertIn("agree on the answer frame: 5 of 5", text)
        self.assertTrue(os.path.exists(os.path.join(self.root, "out", "input_to_photon.csv")))
        self.assertTrue(os.path.exists(os.path.join(self.root, "out", "input_to_photon.log")))

    def test_old_tail_bits_do_not_create_presses(self):
        s = Scenario(self.root, [1000, 2000], old_tail=True)
        presses, _ = s.run()
        self.assertEqual(len(presses), 2)
        self.assertEqual(presses[0]["new_bits"], "0x1000")

    def test_new_logs_without_tail(self):
        s = Scenario(self.root, [1000, 2000], old_tail=False)
        presses, _ = s.run()
        self.assertEqual([p["status"] for p in presses], ["ok", "ok"])

    def test_answer_frame_without_render_uses_next_shown_frame(self):
        s = Scenario(self.root, [1000, 2000, 3000], unrendered=(1,))
        presses, lines = s.run()
        p = presses[1]
        self.assertEqual(p["status"], "ok")
        self.assertEqual(p["frames_until_shown"], 1)
        self.assertEqual(p["shown_frame"], s.expected[1]["frame"] + 1)
        self.assertIn("shown with frame", p["notes"])
        self.assertIn("shown with a later frame: 1", "\n".join(lines))

    def test_keyframe_needs_flash_log(self):
        s = Scenario(self.root, [1000, 2000, 3000], idr_for=(2,))
        presses, _ = s.run(flash=False)
        self.assertEqual(presses[2]["status"], "skipped")
        self.assertIn("keyframe", presses[2]["notes"])
        presses, _ = s.run(flash=True)
        self.assertEqual(presses[2]["status"], "ok")
        self.assertEqual(presses[2]["response_frame"], s.expected[2]["frame"])

    def test_double_press_is_merged(self):
        s = Scenario(self.root, [1000, 2000], double_at=1040)
        presses, _ = s.run()
        self.assertEqual(len(presses), 2)
        self.assertEqual(presses[0]["merged_presses"], 1)

    def test_without_flash_log(self):
        s = Scenario(self.root, [1000, 2000], with_flash=False)
        presses, lines = s.run(flash=False)
        self.assertTrue(all(p["status"] == "ok" for p in presses))
        text = "\n".join(lines)
        self.assertNotIn("app saw input", text)
        self.assertIn("inject->Windows present", text)

    def test_without_clock_sync_matches_by_order(self):
        s = Scenario(self.root, [1000, 2000, 3000])
        path = os.path.join(s.client_dir, "client_events.jsonl")
        with open(path, encoding="utf-8") as fh:
            events = [json.loads(line) for line in fh if '"time_sync"' not in line]
        Scenario._write_jsonl(s.client_dir, "client_events.jsonl", events)
        presses, lines = s.run()
        for p, exp in zip(presses, s.expected):
            self.assertAlmostEqual(p["c_sent_us"], exp["sent_client"], places=3)
            self.assertIsNone(p.get("h_sent_us"))
        self.assertNotIn("input network", "\n".join(lines))

    def test_no_change_on_screen_is_reported(self):
        s = Scenario(self.root, [1000])
        # Remove the answer: every frame still.
        path = os.path.join(s.host_dir, "host_frames.csv")
        with open(path, newline="", encoding="utf-8") as fh:
            rows = list(csv.DictReader(fh))
        for r in rows:
            r["bytes"] = 300
        Scenario._write_csv(s.host_dir, "host_frames.csv", rows)
        presses, _ = s.run(flash=False)
        self.assertEqual(presses[0]["status"], "no_response")

    def test_cli_writes_report(self):
        s = Scenario(self.root, [1000, 2000])
        out = os.path.join(self.root, "cli")
        code = input_to_photon.main([s.host_dir, s.client_dir, "--flash-dir", s.flash_dir, "--out", out])
        self.assertEqual(code, 0)
        with open(os.path.join(out, "input_to_photon.txt"), encoding="utf-8") as fh:
            self.assertIn("Presses: 2 found, 2 measured end to end", fh.read())


class ClockHelperTest(unittest.TestCase):
    def test_drift_is_fitted_when_best_samples_cluster(self):
        # Every sample has the same RTT, so a plain "lowest RTT" pick keeps only the first quarter (5 s)
        # and could not see the 20 ppm drift. join_logs keeps the best samples of each time slice instead.
        samples = []
        for t in range(100_000, 20_000_000, 200_000):
            c1 = host_to_client(t)
            samples.append({"t1": c1, "t2": t + 2_000, "t3": t + 2_000, "t4": c1 + 4_000})
        clock = join_logs.fit_clock(samples)
        self.assertAlmostEqual(clock["drift_ppm"], DRIFT_PPM, delta=0.5)
        self.assertAlmostEqual(join_logs.client_to_host(host_to_client(19_000_000), clock), 19_000_000, delta=5)

    def test_host_to_client_inverts_fit(self):
        samples = []
        for t in range(100_000, 20_000_000, 200_000):
            c1 = host_to_client(t)
            samples.append({"t1": c1, "t2": t + 2_000, "t3": t + 2_000, "t4": c1 + 4_000})
        clock = join_logs.fit_clock(samples)
        self.assertAlmostEqual(join_logs.client_to_host(host_to_client(7_000_000), clock), 7_000_000, delta=50)


if __name__ == "__main__":
    unittest.main()
