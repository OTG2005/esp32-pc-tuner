# Test results: dual-ESP32 build (UDP board link)

**Date:** 2026-12-14. **Branch:** `dual-esp32-wifi`. **Marker:** `dual-esp32-udp-3`.

The first part ran on the development PC. The hardware findings at the end were
measured on both boards, with only the LED matrix connected (no speakers, no mic).
[TESTING.md](TESTING.md) has the full hardware checklist.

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
| Native C++ tests (MSVC, `/W4 /WX`) | **PASS, 1,592 checks** |
| Web simulator and tooling tests | **PASS, 17 tests**, 1 skipped (no private `LocalConfig.h`) |
| Web page and IR command cases through the simulator | PASS, 119 cases |
| `controller_node` compile (core 2.0.10, Huge APP) | PASS, 0 project warnings. Flash 1,762,985 B (56 %), static RAM 67,816 B |
| `led_node` compile (core 2.0.10, Huge APP) | PASS, 0 project warnings. Flash 826,805 B (26 %), static RAM 48,780 B |

## What the tests cover

- Command parsing and state for every color, effect, level, `source auto/bluetooth/microphone`,
  `downmix stereo/mono`, reset defaults (auto, stereo), invalid input and BLE line framing.
- All 41 IR bindings.
- Board-link protocol v2: Beacon, NodeAnnounce (telemetry plus the local-changes flag),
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
- I2S timing to the amplifiers and from the microphone, and which slot the microphone uses.
- Matrix current measurements.
- Audio quality and buzz.
- NVS persistence across power cycles.

## Hardware findings (2026-12-14, main board on COM11, LED board on COM12)

Measured with serial logs on both boards and a web probe that sent a command
plus a status request about every 2 s.

| Build | Result |
|---|---|
| ESP-NOW link, original Wi-Fi buffers | After about 100 s, 8 ESP-NOW frames never completed and every later send failed with `ESP_ERR_ESPNOW_NO_MEM`. The main board stopped answering the web page, ARP and router re-authentication, and only a reset recovered it. |
| ESP-NOW, Wi-Fi TX cache 0 | Wi-Fi could not transmit at all (router handshake timeout). |
| ESP-NOW, library default TX cache 16 | About 37 KB of extra RAM; allocations failed and the router scan failed. |
| ESP-NOW, at most 2 frames in flight, only while the router link is stable | Still jammed about 20 s after connecting; the web page died. |
| ESP-NOW off (control test) | Web page healthy for 3 minutes: 76 of 78 replies, median 139 ms. |
| **UDP over the router (current)** | Main board healthy: 28 of 31 replies, median 140 ms; the 3 misses were during one router reconnect. While the LED board had no router details, lighting commands answered "LED board not connected…" correctly. |

Conclusion: on the main board (A2DP + BLE + Wi-Fi station on one radio), ESP-NOW
transmissions jam the Wi-Fi transmit path, while ordinary router traffic is
reliable. The board link therefore uses UDP through the router.

### Two-board UDP link (both boards on the router)

Router signal at both boards was weak, −76 to −93 dBm.

| Test | Result |
|---|---|
| Link start-up | The LED board found the main board within seconds of joining the router. |
| Commands with the link up | 60 of 63 applied with HTTP 200. Median 138 ms; 90 % under 450 ms; slowest 2.3 s. The 3 misses: 2 while the main board was still joining the router after its reset, 1 during the `wifi reconnect` call. |
| LED board held in reset for 20 s | The main board marked it offline after 5 s. Every command in the outage answered HTTP 503 "LED board not connected: setting saved and will be applied when it reconnects (still trying)", and the web page kept working. When it was released, the LED board rebooted, rejoined and was online again with no reset of the main board. |
| `wifi reconnect` on the main board | First run: back with the LED board online in about 8 s. Second run: the router timed out the sign-in (reason 2, weak signal), so the main board opened its setup hotspot, then rejoined by itself after about 45 s, and the link came back without help. The LED board kept running throughout. |
