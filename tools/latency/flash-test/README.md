# Input-to-photon test (button press -> phone screen)

Measures, for every button press, the time from the moment Moonlight S01 sends it on the phone
to the moment the phone shows the answer, and splits it into stages. No camera.

## Pieces

| Piece | Where | What it records |
| --- | --- | --- |
| Moonlight S01 latency log | phone | `input_sent` (hash of each input packet), `client_frames.csv` with `c_render_us`, `time_sync` |
| Sunshine01 latency log | PC | `input_recv` / `input_inject` (same hash), `host_frames.csv` (size and times of every frame), `t0_qpc_us` |
| `flash-test.exe` | PC | still grey screen; each press shows a new random tile pattern at once; `flash_events.csv` in QPC time |
| `input_to_photon.py` | anywhere with Python 3 | joins the three logs per press |

The answer frame is found by size: with nothing moving, the encoder sends tiny frames, and the
frame with the new pattern is many times larger. The flash-test log confirms the frame (first frame
Windows presented after flash-test drew the answer) and splits the PC side.

## Running it

1. Build once: `powershell -ExecutionPolicy Bypass -File tools\latency\flash-test\build-flash-test.ps1`
   (output: `C:\AI Environment\Sunshine01\flash-test\flash-test.exe`).
2. In Sunshine's web UI, add an application named `Flash test` whose command is that exe.
3. Start Sunshine01 as usual (`tools\dev\sunshine-dev.ps1`), with `latency_log` on, and on the phone
   turn on "Sunshine01: write latency logs" in Moonlight S01.
4. Start `Flash test` from the phone. Press A (or any button) about once a second, 60 to 100 times.
   Don't touch the sticks or the touchscreen. Hold Back+Start for 2 s to quit.
5. Collect the three folders: the host session (`config\latency_logs\<date>_<id>`), the phone session,
   and `flash-test\logs\flash_<date>`.
6. `python tools\latency\input_to_photon.py <host folder> <phone folder> --flash-dir <flash folder>`
   writes `input_to_photon.txt`, `input_to_photon.csv` and `input_to_photon.log` into the host folder.

Options of `flash-test.exe`: `--fps N` renders every frame at N fps and reads input once per frame,
like a game (default: answers each press at once); `--vsync`; `--monitor <index>`; `--out <folder>`.

If nothing happens on a press, Sunshine may be emulating a PlayStation pad, which XInput cannot
see: set the emulated gamepad type to Xbox 360 in Sunshine, or use Space or a click.

## What is not in the numbers

- Controller -> Android -> Moonlight (the GameSir and Android input path).
- The phone panel's pixel response after the frame is latched (`c_render_us` is MediaCodec's render time).
- A real game's own reaction time; flash-test answers within one input poll (0.5 ms by default).
