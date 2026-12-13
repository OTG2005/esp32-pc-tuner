# Local test results: dual-ESP32 ESP-NOW build

**Date:** 2026-12-14. **Branch:** `dual-esp32-wifi`. **Marker:** `dual-esp32-espnow-2`.

These tests ran on the development PC. **No firmware was uploaded**, and
nothing below was checked on real hardware. Use [TESTING.md](TESTING.md) for that.

## Commands

```powershell
python tools/sync_shared.py --check
python tools/run_local_tests.py
python tools/compile_firmware.py
```

## Results

| Check | Result |
|---|---|
| Shared sources identical in both sketches | PASS |
| Native C++ tests (MSVC, `/W4 /WX`) | **PASS, 1,589 checks** |
| Web simulator and tooling tests | **PASS, 17 tests**, 1 skipped (no private `LocalConfig.h`) |
| Web page and IR command cases through the simulator | PASS, 119 cases |
| `controller_node` compile (core 2.0.10, Huge APP) | PASS, 0 project warnings. Flash 1,769,953 B (56 %), static RAM 67,912 B |
| `led_node` compile (core 2.0.10, Huge APP) | PASS, 0 project warnings. Flash 790,537 B (25 %), static RAM 47,228 B |

## What the tests cover

- Command parsing and state for every color, effect, level, `source auto/bluetooth/microphone`,
  `downmix stereo/mono`, reset defaults (auto, stereo), invalid input and BLE line framing.
- All 41 IR bindings.
- ESP-NOW protocol v2: Beacon, NodeAnnounce (telemetry plus the local-changes flag),
  LedCommand (with calibrate), AudioFeatures, LedStateSync and Ack round trips. Also
  rejection of a bad magic, protocol v1, truncation, an invalid mode or source, an
  out-of-range sensitivity, channel 14 and oversize packets.
- Audio: the source-selection truth table, freshness with millis() wraparound, DC removal,
  bass/treble separation, meter level and beat detection, the microphone learning
  steady hiss as its noise floor (it goes dark) while a loud sound still lights the matrix.
- The effect renderer for all four music effects and for the cleared/inactive cases.
- Board roles: speaker, Bluetooth and web code only in `controller_node`; microphone,
  matrix and IR only in `led_node`; no leftover UDP transport; stereo follows `controls.mono`.

## Not covered locally

The following need real hardware:
- Radio behavior: ESP-NOW alongside A2DP, BLE and Wi-Fi on Board 1, and channel following
  after the router changes channel.
- I2S timing to the amplifiers and from the microphone, and which slot the microphone uses.
- Matrix current measurements.
- Audio quality and buzz.
- NVS persistence across power cycles.
