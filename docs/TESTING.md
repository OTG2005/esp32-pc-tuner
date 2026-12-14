# Dual-ESP32 build: testing and release gate

**Branch:** `dual-esp32-wifi`
**Firmware marker:** `dual-esp32-udp-3` (printed at boot by both boards)

This is a test candidate. It is not an approved `main` release.

## Release gate

- Commit and push this work only to `dual-esp32-wifi` (or a branch made from it).
- Do not merge, fast-forward, cherry-pick or push these changes to `main`
  until the project owner explicitly confirms that the hardware checklist passes
  and authorizes the promotion. A passing compile and test run is not that
  confirmation.
- Do not force-push either branch.
- Never commit `controller_node/LocalConfig.h`, `private/`, `.local/`, logs,
  ELF/map files or firmware images.

## Local verification (no hardware)

```powershell
python tools/sync_shared.py --check
python tools/run_local_tests.py
python tools/compile_firmware.py
git diff --check
```

Results for this candidate:
- Native: 1,589 checks.
- HTTP and tooling: 17 tests (1 skipped without a private config).
- Both sketches compile with no project warnings on core 2.0.10.

## Hardware acceptance checklist

Power off before changing any wiring. Record your results here.

### Power and boot
- [ ] Measure the supply at the matrix input under full rainbow: at least 4.75 V.
- [ ] Both boards cold-boot from the shared 5 V supply with everything connected. Neither resets, and the Serial Monitor shows no `ALLOCATION FAILED`.
- [ ] Both boards print the `dual-esp32-udp-3` marker.

### Stereo audio (Board 1)
- [ ] The left amplifier's `SD` reads above 1.4 V; the right amplifier's `SD` reads 0.77–1.4 V.
- [ ] A left/right test track plays on the correct speakers.
- [ ] `downmix mono` makes both speakers play everything; `downmix stereo` restores L/R.
- [ ] Volume, mute, AVRCP play/pause/next/previous and the phone's volume slider work.
- [ ] No audible buzz from LED animations at normal brightness.
- [ ] 30 minutes of music plus web plus BLE use with no Bluetooth dropouts.

### Wi-Fi and web (Board 1)
- [ ] The setup hotspot accepts router details and closes after the router connects.
- [ ] Saved credentials survive a reboot. The hotspot returns about 30 s after the router fails.
- [ ] `http://pc-tuner.local`: every button works; Status shows `LED node=online`.

### Board link (UDP over the router)
- [ ] The LED board's setup hotspot `PC-Tuner-LED-XXXX` accepts the router details and closes after it connects.
- [ ] The LED board finds the controller within about 5 s of both being on the router (`[link] controller found at <IP>`).
- [ ] Power-cycle the LED board: the web status goes `offline`, then `online` again without touching the main board, and the current settings are re-applied.
- [ ] While the LED board is off, a lighting button answers "LED board not connected: setting saved…", and the web page, Bluetooth and BLE keep working.
- [ ] Reboot the router: both boards reconnect by themselves, and the link comes back without a reset.
- [ ] 30 minutes of normal use: no `[link] LED node offline` messages while both boards are on the network.
- [ ] Power off Board 1: the LED board keeps its effect, and IR still works. Change the color by IR, then power Board 1 on again: the web status shows the IR color, so the change was adopted.

### Lighting inputs (Board 2)
- [ ] `source bluetooth`: spectrum, pulse, wave and sparkle follow the music; the lights go dark within about 0.5 s of pausing.
- [ ] `source microphone`: clapping and speech light the matrix. A quiet room goes dark within about 3 s. Status shows `mic=ok`.
- [ ] `source auto`: playing music follows Bluetooth; pausing switches to the microphone (Serial: `[audio] lighting input: microphone`).
- [ ] The microphone does not react to the speakers' own amplifier hiss at idle.
- [ ] `calibrate audio` resets the meters without errors.

### LED matrix, IR and persistence
- [ ] All 10 effects and 23 colors display correctly; the serpentine layout is right.
- [ ] At full-white static and maximum brightness, the measured matrix current stays at or below about 2.6 A (current limiter).
- [ ] All 41 IR buttons work and appear in the web status.
- [ ] Both boards restore their settings (effect, color, brightness, input, volume, stereo) after a power cycle.

When every box is checked, tell the assistant explicitly that the candidate is approved for `main`.
