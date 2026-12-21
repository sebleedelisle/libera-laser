# Controller QA

Run from a Libera Laser checkout with Python 3.10+, CMake 3.20+ and a C++17 compiler. Initialise the library's normal submodules first. In Liberation the same folder is at `localAddons/ofxLaserPrivate/libs/libera-laser/qa`. The application runner in `scripts/qa` handles those paths.

```sh
cmake -S qa -B build/laser-qa -DCMAKE_BUILD_TYPE=Release
cmake --build build/laser-qa --config Release --parallel 4
ctest --test-dir build/laser-qa -C Release --output-on-failure
python3 qa/laser_test.py run --suite quick
python3 qa/laser_test.py run --suite comprehensive
python3 qa/laser_test.py run --suite endurance
python3 qa/laser_test.py run --driver helios --devices 8 --duration 60s
python3 qa/laser_test.py run --driver idn --scenario reorder --seed 74
python3 qa/laser_test.py run --driver lasercube-net --pps 60000 --duration 15s
python3 qa/laser_test.py compare --baseline OLD_RUN --current NEW_RUN
```

On Windows use `py -3` in place of `python3`. The worker is a separate executable. Its source list excludes the discovery managers, physical libusb implementation, system audio backend and NDI runtime. Its listeners use IPv4 loopback and ephemeral ports. Fake USB symbols and test port overrides are confined to this target. Never link it into an application. No physical controller or laser is needed.

## How the cases work

One process owns each simulated controller. A seeded deterministic input crosses the real controller's scheduler and conversion path. A separate reader reconstructs expected values from point indices, including initial RGB suppression and periodic black points. The start index, channel order, quantisation, signed ranges and packet fields depend on the driver. A blank RGB point can still have auxiliary channel values.

| Selection | Exercised path and observations |
|---|---|
| helios | USB status, busy pacing, wire length, 12-bit XY, 8-bit RGB and intensity, flags, PPS, firmware trim and recovery |
| lasercube-usb | Bulk commands and samples, rate, FIFO backpressure, retry and disconnect |
| lasercube-net | UDP commands, packet numbering, XY and RGB, simulated 4,096-point queue and ACK feedback |
| etherdream | TCP prepare, begin and data, control word, XY, RGB, intensity, user channels and buffer status |
| idn | IDN controller and SDK packer to a loopback UDP receiver. Check descriptor, sequence, timestamp, duration, XY and eight channels. The fixture supplies a single SDK device |
| libera, libera-raw | TCP session through the protocol receiver, record sequence and independent channel checks. Framed mode also checks rate, frame IDs and point counts |
| avb | AVB runtime, simulated 16-channel stream, variable callback block sizes, eight output channels and silent adjacent bank |
| plugin, plugin-frame | Streaming and frame callbacks through the plugin controller, with local fixtures for the ABI. Vendor binaries are not loaded |
| ndi | Available in the ofxLaser checkout. Render colour and blank frames through the NDI controller and stroke rasterizer. Check BGRA layout, position, channels and 60 Hz cadence before the SDK |

The TCP and LaserCube Network receivers wait for socket readability between packets. The ten-millisecond wait timeout only allows an idle receiver to check for shutdown. It does not delay a ready packet. The measurements still include local scheduling, decoding and loopback transport costs. The raw Libera fixture starts draining with the first record and assumes no startup buffer. The reported empty intervals describe that model.

LightSpace Net is excluded. No test measures physical USB timing, network switches, actual converters, beam quality, optical blanking, electrical output or hardware safety.

## Runs and evidence

- Quick runs each path for two seconds. Comprehensive runs clean cases at 10, 20, 30, 40 and 60 kPPS for 15 seconds each. Audio uses 44.1 and 48 kHz. NDI runs a single frame-rate case. Fault cases run for three seconds.
- Use `--duration 10s`, `--duration 5m` or `--duration 8h` to override the time **per case**. Endurance defaults to eight hours on all controllers concurrently. `--parallel` caps concurrency. Each worker models an independent device. They share the host scheduler, without a common USB bus or hardware clock.
- `--scenario` accepts clean, corrupt, duplicate, blanking, jitter, disconnect, timeout, stall, delay, bad_buffer, lost_ack, loss, reorder or drift. See `FAULTS` in `laser_test.py` for supported combinations. Repeat `--driver` to restrict the selection. The seed controls point values and fault selection. Wall-clock scheduling varies between runs.
- The simulated AVB host requests user-initiated scheduling on macOS and above-normal thread priority on Windows. The capture distinguishes the maximum host wake delay (`audio_wake_max_ms`) from the longest call into the audio renderer (`audio_render_max_ms`). Both count towards the same arrival timing checks.
- A passing corruption test requires the intended defect to be reported, followed by continued data. A 90 ms stall must create a visible empty interval. Drift speeds the simulated drain clock by 2%. Disconnect and timeout cases model the response of the relevant USB implementation. Continued packets establish resumed delivery, without guaranteeing transparent recovery of lost samples.
- A clean case fails on invalid data, driver errors, queue overflow, missing delivery, a simulated empty interval over 5 ms or more than 2% aggregate empty time exceeding 10 ms. NDI uses a two-frame gap at 60 Hz. These are local test budgets. Empty time is an estimate based on receiver arrival times, sample counts and configured rate. Arrival rate can be biased by initial buffering and burst size. Use longer runs for diagnosis.
- For cases of at least 10 seconds, a background writer saves progress every five seconds. Use `python3 qa/laser_test.py progress RUN_DIRECTORY` during a run. Each row shows elapsed time, packets, points or video frames checked, errors, cumulative empty time, largest empty interval, largest gap and checkpoint age. These preliminary snapshots can lag by one second. They persist after an interruption. Only the final report decides pass or fail.
- Each run directory contains `summary.json`, `report.md` and a JSON capture per completed case with exact command, counters, bounded driver logs and timestamped events. Request and wire rings hold 4,096 events apiece. The first data error freezes the surrounding trace after a short tail. Gap histograms have 0.1 ms bins with a final overflow bin. Timings are measured on the host monotonic clock. A timeout retains partial worker output when available.
- Exit 0 means the requested checks passed, 1 reports failing cases and 2 indicates a CLI or setup error. Compare like-for-like runs on one machine. Comparison flags failed or missing cases, changed duration or seed and increased clean-case gaps, empty time and callback time. It uses 20% plus an absolute noise floor, requiring both to be exceeded. Inspect the JSON for the first mismatched field or timing reason before deciding whether a device driver has regressed.
