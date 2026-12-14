# ESP32 PC Tuner: dual-ESP32 stereo Bluetooth speaker with a sound-reactive 8×8 RGB matrix

PC Tuner is a desk speaker and light built from two ESP32 boards.

- **Board 1, the main ESP32 (`controller_node/`).** It receives music over Bluetooth and plays it in **stereo** through two MAX98357A amplifiers. It also hosts the Wi-Fi web control page, provides BLE controls, and manages the system.
- **Board 2, the LED ESP32 (`led_node/`).** It drives the 8×8 RGB matrix and the IR remote receiver. Its **INMP441 microphone** lets the lights react to sound in the room as well as to Bluetooth music.

Both boards join your **2.4 GHz home Wi-Fi** and talk to each other over **UDP through the router**. They find each other automatically, with no IP addresses to configure. If the link drops, both boards keep working: the main board keeps playing music and serving the web page, and the LED board keeps its lights, IR remote and microphone effects. Lighting changes made meanwhile are applied as soon as the boards reconnect.

> **Status: under hardware test.** Both sketches compile without warnings on Arduino-ESP32 core 2.0.10, and the native and web test suites pass. The main board has been run on real hardware with the UDP link (web page and offline handling verified). The full two-board link still has to be checked once the LED board has its Wi-Fi details. Work through [docs/TESTING.md](docs/TESTING.md) before relying on it. `main` stays unchanged until you approve this build.

---

## Contents

1. [Features](#features)
2. [How it works](#how-it-works)
3. [Hardware guide](#hardware-guide)
   - [Bill of materials](#bill-of-materials)
   - [Board 1 wiring: main ESP32 (38-pin)](#board-1-wiring-main-esp32-38-pin)
   - [Stereo amplifier setup](#stereo-amplifier-setup)
   - [Board 2 wiring: LED ESP32 (30-pin)](#board-2-wiring-led-esp32-30-pin)
   - [Power distribution (one 5 V supply)](#power-distribution-one-5-v-supply)
   - [Power budget](#power-budget)
   - [Specifications](#specifications)
4. [Software setup](#software-setup)
5. [First start](#first-start)
6. [Using PC Tuner](#using-pc-tuner)
7. [Configuration](#configuration)
8. [Troubleshooting](#troubleshooting)
9. [Development and tests](#development-and-tests)
10. [Project layout](#project-layout)
11. [Roadmap](#roadmap)
12. [Safety notes](#safety-notes)

---

## Features

### Audio (main ESP32)
- **Bluetooth Classic A2DP speaker** named `OTL PC Tuner`, with auto-reconnect.
- **True stereo**: two MAX98357A class-D amplifiers share one I2S bus. Each amplifier plays one channel, selected by its SD pin. A **Mono (both)** option is available for single-speaker or party setups.
- Volume (0–127, synchronized with the phone through AVRCP), mute, play, pause, stop, next and previous track.
- Lights never mute the music, and the music never depends on the lights.

### Lighting (LED ESP32)
- 8×8 WS2812B / NeoPixel matrix, with serpentine or progressive wiring.
- **10 effects**: static color, rainbow, RGB blink, color blend, 3-color fade, 7-color fade, and the music effects sparkle, pulse, wave and spectrum.
- **23 named colors** (including the original IR remote tints) plus any `#RRGGBB`.
- **Three lighting inputs for the music effects**:
  | Input | Behavior |
  |---|---|
  | `bluetooth` | Reacts to the Bluetooth music on the speakers. The main ESP32 measures the decoded audio and streams its levels about 33 times a second over Wi-Fi. |
  | `microphone` | Reacts to sound in the room through the INMP441 on the LED board: voice, instruments, a TV or another speaker. |
  | `auto` *(default)* | Uses Bluetooth while music plays and switches to the microphone when the music stops. |
- Adaptive gain, beat detection and bass/mid/treble estimation, shared by both inputs.
- The microphone learns the room's background noise (fans, hum) and ignores it within a few seconds.
- **Current limiting**: frames estimated above 2.5 A are dimmed automatically, so the shared supply is never overloaded.

### Control
- **No-login web page** at `http://pc-tuner.local` (or the board's IP). It covers lights, colors, effects, lighting input, sensitivity, speaker, playback, stereo/mono, Wi-Fi and status.
- **BLE UART** (Nordic UART Service) named `OTL PC Tuner BLE`, using readable commands such as `effect spectrum` or `source microphone`.
- **IR remote** (all 41 original buttons) on the LED board. Changes are synced back so the web page and BLE status stay correct.
- **Settings persist** across reboots on both boards (NVS).

### Networking
- Each board has its own open setup hotspot for entering your router details at `http://192.168.4.1`: `PC-Tuner-Setup-XXXX` (main board) and `PC-Tuner-LED-XXXX` (LED board). Each hotspot closes once its board reaches the router.
- Router credentials stored in NVS, automatic retries, and mDNS (`pc-tuner.local`, `pc-tuner-led.local`).
- **Board link over the router (UDP port 4210)**:
  - Automatic discovery: the main board broadcasts every 2 s, and the LED board announces itself every second.
  - Lighting commands and IR changes are acknowledged and retried.
  - If the LED board is unreachable, commands still work and are saved. The web page answers *"LED board not connected: setting saved and will be applied when it reconnects"* (HTTP 503), and the change is sent when the LED board returns. No reset is needed.
- Optional HTTPS remote access through a home `cloudflared` connector protected by an email gate. See [docs/WEB_AND_INTERNET.md](docs/WEB_AND_INTERNET.md).

---

## How it works

```text
 Phone / PC ──Bluetooth A2DP (music)──┐   ┌── BLE UART commands
 Browser ────Wi-Fi HTTP (web page)───┐│   │
                                     ▼▼   ▼
 ┌─────────────────────── Board 1: main ESP32 (38-pin) ─────────────────────────┐
 │ A2DP sink ─► I2S0 (BCLK 26, LRC 25, DIN 22) ─► MAX98357A L ─► Left speaker   │
 │      │                                    └─► MAX98357A R ─► Right speaker  │
 │      └─► band analyzer (bass/mid/treble/level)                               │
 │ Web server · Wi-Fi STA/setup AP · BLE UART · settings (NVS)                   │
 └───────────────┬──────────────────────────────────────────────────────────────┘
                 │ Wi-Fi UDP through the home router (port 4210)
                 │  ▸ discovery broadcast every 2 s ▸ lighting commands (ACK + retry)
                 │  ▸ Bluetooth audio levels ~33 Hz ◂ heartbeat + telemetry 1×/s
                 ▼                                  ◂ IR changes (ACK + retry)
 ┌─────────────────────── Board 2: LED ESP32 (30-pin) ──────────────────────────┐
 │ INMP441 mic ─► I2S0 RX (SCK 33, WS 32, SD 35) ─► DC block ─► band analyzer   │
 │ Input select (bluetooth / microphone / auto) ─► meter + beat ─► effects      │
 │ 8×8 WS2812B (GPIO 4) ◄── current limiter ◄── renderer        IR (GPIO 34)    │
 └───────────────────────────────────────────────────────────────────────────────┘
```

- **Speakers live on the main board only.** The LED board never outputs sound. The microphone is only a lighting input.
- **Why the router and not ESP-NOW?** This version first used ESP-NOW, a direct board-to-board radio link. On the real hardware, the main board runs Bluetooth audio, BLE and Wi-Fi on one radio, and sending ESP-NOW jammed its Wi-Fi transmitter within seconds. The web page then froze, and the LED link only came back after a reset. Ordinary router traffic stayed healthy in the same tests. The router also holds packets for the main board while its radio naps between beacons, which Bluetooth forces it to do.
- **Small packets.** The main board sends only audio levels (27 bytes, about 33 per second, and only while Bluetooth music drives a music effect) instead of whole video frames. The LED board draws the effects itself.
- **Offline behavior.**
  - If the LED board is unreachable, the main board keeps working, keeps trying, and says so in every lighting reply.
  - If the main board is off, the LED board keeps running its saved effect, the IR remote and the microphone effects.
  - IR changes made while offline are sent to the main board when it comes back.

---

## Hardware guide

### Bill of materials

| Qty | Part | Specification | Notes |
|---:|---|---|---|
| 1 | **ESP32 DevKitC (38-pin)**, Board 1 | Original ESP32 (ESP32-WROOM-32 / -32E / -32UE), 4 MB flash | Must be an **original ESP32**: ESP32-S2/S3/C3/C6 have no Bluetooth Classic, which A2DP needs. |
| 1 | **ESP32 DevKit V1 (30-pin)**, Board 2 | Original ESP32 (WROOM-32), 4 MB flash | Any original ESP32 works. |
| 2 | **MAX98357A** I2S class-D amplifier breakout | 2.5–5.5 V; about 3 W into 4 Ω at 5 V (10 % THD), about 2.5 W at 1 % THD | One per speaker. Adafruit #3006 or a generic equivalent. |
| 2 | **Speaker** | **4 Ω, 5 W** (your speakers) | The amplifier, not the speaker, limits power, so 5 W drivers have headroom. Use 4–8 Ω only, never below 4 Ω. |
| 1 | **INMP441** I2S MEMS microphone breakout | 3.3 V, 24-bit I2S, 61 dB SNR, −26 dBFS sensitivity, omnidirectional | Its L/R pin is tied to GND (left slot). |
| 1 | **8×8 WS2812B matrix** | 5 V, 64 pixels, up to about 60 mA per pixel at full white | Serpentine wiring is assumed by default. |
| 1 | **IR receiver** | 38 kHz demodulating, 3.3 V capable (VS1838B / TSOP4838) | For the project's original RGB remote (41 mapped buttons). |
| 1 | **Logic-level buffer** | 74AHCT125 (or 74HCT245/74HCT14), powered from 5 V | Converts the 3.3 V data signal to 5 V for reliable WS2812 data. |
| 1 | Resistor | 330–470 Ω | In series with matrix DIN, close to the matrix. |
| 2 | Resistors for the right-channel amplifier | 22 kΩ and 10 kΩ, 1 % | Voltage divider for the right amplifier's SD pin. See [stereo setup](#stereo-amplifier-setup). |
| 1 | **5 V regulated supply** | **5 V, 8 A (40 W) recommended**; 6 A minimum | One supply feeds everything. See the [power budget](#power-budget). |
| 1 | Bulk capacitor (matrix) | 1000 µF, ≥ 10 V, low-ESR electrolytic | Across 5 V/GND at the matrix input. |
| 2 | Bulk capacitor (amplifiers) | 220–470 µF, ≥ 10 V | One at each amplifier's VIN/GND. |
| 2 | Decoupling capacitor | 100 nF ceramic | One at each ESP32's 5 V/VIN pin. |
| 1 | Main fuse | 7.5 A blade or glass fuse | In the 5 V line right after the supply. |
| — | Wire | 18 AWG for supply to matrix; 20 AWG for amplifier power; 22–24 AWG for signals | Use a star layout from the supply terminals (see below). |
| — | Optional | Screw terminal block or distribution board, DC barrel jack, ferrite beads on the amplifier power leads, enclosure | |

### Board 1 wiring: main ESP32 (38-pin)

| ESP32 pin | Goes to | Signal |
|---|---|---|
| **GPIO 26** | MAX98357A **L** `BCLK` **and** MAX98357A **R** `BCLK` | I2S bit clock |
| **GPIO 25** | MAX98357A **L** `LRC` **and** MAX98357A **R** `LRC` | I2S word select (left/right) |
| **GPIO 22** | MAX98357A **L** `DIN` **and** MAX98357A **R** `DIN` | I2S data (both channels) |
| **5V** pin | 5 V supply branch (see power) | Board power, through the onboard 3.3 V regulator |
| **GND** | Star ground | Common ground |
| **3V3** | Right-amplifier SD divider (22 kΩ top) | Reference for the right-channel select voltage |

| MAX98357A pin | Left amplifier | Right amplifier |
|---|---|---|
| `VIN` | 5 V amplifier branch | 5 V amplifier branch |
| `GND` | Star ground | Star ground |
| `BCLK` / `LRC` / `DIN` | GPIO 26 / 25 / 22 | GPIO 26 / 25 / 22 (in parallel) |
| `SD` | **Tied directly to VIN** (selects left) | **Divider: 3V3 → 22 kΩ → SD → 10 kΩ → GND** (selects right) |
| `GAIN` | Leave unconnected (9 dB) or set as below, **the same on both** | Same as the left amplifier |
| `+` / `−` | Left speaker | Right speaker |

Keep the three I2S wires short (under 20 cm), route them together and away from the LED power wires. Neither speaker wire may touch ground, the ESP32 or the other amplifier: MAX98357A outputs are bridge-tied (BTL).

### Stereo amplifier setup

A MAX98357A takes the stereo I2S stream and plays **one** channel. The voltage on its `SD` pin chooses which. The thresholds and gain values below are the MAX98357A figures as documented in Adafruit's MAX98357 guide; check your breakout's own documentation too.

| Voltage on `SD` | Amplifier output |
|---|---|
| below 0.16 V | Shutdown |
| 0.16 – 0.77 V | (Left + Right) / 2 mono mix. Most breakouts do this by default, using a 1 MΩ pull-up to VIN against a 100 kΩ internal pull-down, which gives about 0.45 V at 5 V. |
| **0.77 – 1.4 V** | **Right channel** |
| **above 1.4 V** | **Left channel** |

1. **Left amplifier**: connect `SD` directly to that amplifier's `VIN` (5 V).
2. **Right amplifier**: build the divider from the main ESP32's **3V3** pin: 3V3 → **22 kΩ** → `SD` → **10 kΩ** → GND. Together with the chip's 100 kΩ internal pull-down and the breakout's 1 MΩ pull-up, this gives about **1.0 V**, the middle of the right-channel window.
3. **Check with a multimeter**, power on, measuring `SD` to GND: the left amplifier should read **above 1.4 V** and the right **0.85–1.3 V**. If the right one reads outside that range, your breakout uses different onboard resistors; adjust the 22 kΩ until it does.
4. **Gain**: set the `GAIN` pin the same way on both amplifiers:

   | `GAIN` connection | Gain |
   |---|---|
   | 100 kΩ to GND | 15 dB |
   | Directly to GND | 12 dB |
   | Unconnected (default) | 9 dB |
   | Directly to VIN | 6 dB |
   | 100 kΩ to VIN | 3 dB |

   Start at 9 dB. Use 12 dB only if it is too quiet at full phone volume. Power-cycle after changing the gain.
5. Test: play a left/right channel test track. If the sides are swapped, swap the speakers, or swap which amplifier gets the divider.

**Mono (both)** (`downmix mono`) makes both speakers play L+R. Use it if only one speaker is connected or the speakers are far apart.

### Board 2 wiring: LED ESP32 (30-pin)

| ESP32 pin (DevKit V1 label) | Goes to | Notes |
|---|---|---|
| **GPIO 4** (`D4`) | 74AHCT125 input A1 → output Y1 → **330–470 Ω** → matrix `DIN` | Tie the buffer's `1OE` to GND and its VCC to 5 V. GPIO 4 is a boot strapping pin; nothing may pull it low at reset. |
| **GPIO 34** (`D34`) | IR receiver `OUT` | Input-only pin. Power the receiver from **3V3**, not 5 V. |
| **GPIO 33** (`D33`) | INMP441 `SCK` | I2S bit clock (1.41 MHz) |
| **GPIO 32** (`D32`) | INMP441 `WS` | I2S word select (22.05 kHz) |
| **GPIO 35** (`D35`) | INMP441 `SD` | I2S data in (input-only pin) |
| **3V3** | INMP441 `VDD`, IR receiver VCC | **Never 5 V** on the microphone |
| **GND** | INMP441 `GND` **and `L/R`**, IR GND, buffer GND | `L/R` to GND selects the left slot. The firmware auto-detects the right slot too. |
| **VIN** pin | 5 V supply branch | Board power |

Matrix power: connect the matrix's 5 V and GND **straight to the supply branch** (18 AWG), with the 1000 µF capacitor across them at the matrix input. Only the data line comes from the ESP32. Mount the microphone at least 5 cm from the matrix and its power wires, with its sound port (the hole on the breakout) facing the room.

### Power distribution (one 5 V supply)

```text
                 ┌─ 7.5 A fuse ─┐
 5 V / 8 A PSU +─┘              ├─18 AWG──► Matrix 5 V  (+1000 µF at matrix)
                                ├─20 AWG──► MAX98357A L VIN (+220–470 µF)
                                ├─20 AWG──► MAX98357A R VIN (+220–470 µF)
                                ├─22 AWG──► Board 1 "5V" pin (+100 nF)
                                └─22 AWG──► Board 2 "VIN" pin (+100 nF)
 5 V / 8 A PSU −──────────────── star ground: one return wire per branch, same gauge
```

- **Star wiring**: give each load its own + and − wires back to the supply terminals. Then the matrix's large current pulses don't flow through the amplifier's or the ESP32's ground wires, which would cause audible buzz and flicker.
- The ESP32 boards' own regulators (AMS1117, about 800 mA) power only the ESP32, the microphone and the IR receiver. **Never** power the matrix or amplifiers from an ESP32's 3V3 or 5V pin.
- **USB while powered**: don't connect USB to a board while its 5V/VIN pin is fed from the supply, unless your board has a protection diode on USB 5 V. To flash, disconnect that board's 5V/VIN wire (keep GND), or flash before wiring the supply.
- Keep the I2S, IR and microphone wiring physically apart from the 18 AWG matrix wires.

### Power budget

These are engineering estimates, not measurements.

| Load | Typical | Worst case | Notes |
|---|---:|---:|---|
| Board 1 (A2DP + BLE + Wi-Fi) | 0.15–0.25 A | 0.5 A peaks | Radio transmit bursts |
| Board 2 (Wi-Fi + I2S + RMT) | 0.10–0.15 A | 0.4 A peaks | Wi-Fi power save is off for low latency |
| 2 × MAX98357A + 4 Ω speakers | 0.2–0.6 A | 1.3 A (2 × ~0.65 A at full power) | Loud bass peaks |
| 8×8 WS2812B matrix | 0.3–1.5 A | **2.5 A (firmware limit)**; 3.84 A theoretical at full white | Limit set by `MATRIX_CURRENT_LIMIT_MA` |
| INMP441 + IR receiver | < 0.01 A | 0.01 A | |
| **Total** | **≈ 0.8–2.5 A** | **≈ 4.7 A with the limit**, ≈ 6.1 A without | |

A **5 V, 8 A** supply leaves at least 30 % headroom even if the current limit is raised. A 6 A supply also works if you keep the limit at 2.5 A.

### Specifications

| Item | Value |
|---|---|
| Audio | Bluetooth A2DP sink, SBC, 44.1 kHz / 16-bit stereo, I2S Philips format |
| Speaker output | 2 × MAX98357A, about 2 × 3 W into 4 Ω at 5 V (10 % THD) |
| Volume | 0–127 (AVRCP absolute volume) |
| Microphone capture | INMP441, I2S, 22.05 kHz, 24-bit samples in 32-bit slots, both slots read, active slot auto-detected |
| Lighting frame rate | About 33 fps for music effects; 25–55 fps for animations |
| Board link | UDP over the home router (port 4210), protocol v2, at most 38-byte packets; audio levels about 33 Hz; discovery broadcast every 2 s; heartbeat 1 Hz; LED board offline after 5 s of silence; commands retried every 300 ms until acknowledged |
| Lighting input switch | Bluetooth counts as stopped after 400 ms without audio levels, then `auto` switches to the microphone |
| Wi-Fi | 2.4 GHz 802.11 b/g/n, WPA2 / open; setup AP on channel 6 |
| Web | HTTP port 80, about 2 KB gzipped page, no login, no polling |
| BLE | Nordic UART Service, one connection, 20-byte notifications |
| Matrix | 64 × WS2812B, GRB, 800 kHz, serpentine by default, current limited to 2.5 A |
| Supply | 5 V DC, 8 A recommended |
| Flash use | Board 1: 1.77 MB of 3 MB (Huge APP), 66 KB static RAM; Board 2: 0.79 MB, 46 KB static RAM |

---

## Software setup

| Software | Tested version | Needed for |
|---|---:|---|
| Arduino IDE | 2.3.10 | both |
| **Espressif Arduino-ESP32 core** (`esp32:esp32`) | **2.0.10** | both. Newer 3.x cores are not validated. |
| ESP32-A2DP (pschatzmann) | 1.8.10 | Board 1 |
| Arduino Audio Tools (pschatzmann) | 1.2.2 | Board 1 |
| Adafruit NeoPixel | 1.15.5 | Board 2 |
| IRremote | 4.7.1 | Board 2 |

Wi-Fi, UDP sockets, BLE, HTTP, mDNS, Preferences and I2S come with the ESP32 core.

**Board settings for both boards** (Tools menu):

| Option | Value |
|---|---|
| Board | ESP32 Dev Module |
| CPU frequency | 240 MHz |
| Flash size | 4 MB |
| Partition scheme | **Huge APP (3 MB No OTA / 1 MB SPIFFS)** |
| PSRAM | Disabled |
| Upload speed | 921600 (use 460800 if uploads fail) |

## First start

1. **(Optional) bootstrap Wi-Fi.** Run `python tools/configure_local.py`. It creates the private, git-ignored `controller_node/LocalConfig.h`; copy it to `led_node/LocalConfig.h` too, so both boards join the router on their own. Otherwise use the setup hotspots in steps 4 and 5.
2. **Flash Board 1.** Open `controller_node/controller_node.ino`, select the 38-pin board's COM port, and upload. Open Serial Monitor at **115200** baud.
3. **Flash Board 2.** Open `led_node/led_node.ino`, select the 30-pin board's port, and upload.
4. **Connect Board 1 to your router.** On a phone, join the open hotspot **`PC-Tuner-Setup-XXXX`** (ignore any "no internet" warning). Open **http://192.168.4.1** and enter your **2.4 GHz** router name and password, then select **Connect router**. Once it connects, the hotspot closes. The page is then at **http://pc-tuner.local**, or at the IP printed in Serial Monitor.
5. **Connect Board 2 to the same router.** Join the open hotspot **`PC-Tuner-LED-XXXX`**, open **http://192.168.4.1**, and enter the **same** router name and password. Once it connects, that hotspot closes too. Its status page is at **http://pc-tuner-led.local/api/status**.
6. **Watch the link come up.** Within a few seconds, the LED board's Serial Monitor shows `[link] controller found at <IP>`, and the main page's **Status** shows `LED node=online IP=…`.
7. **Pair the speaker.** On your phone or PC, pair **`OTL PC Tuner`** and play music.
7. Select a music effect (**Spectrum**, for example) and an input (**Auto**, **Bluetooth** or **Microphone**).

## Using PC Tuner

### Web page
Sections: Wi-Fi setup, Lights, Colors, Effects, **Audio lighting** (Auto / Bluetooth / Microphone, sensitivity, calibrate), **Speaker** (playback, volume, mute, Stereo (L/R) / Mono (both)), and Device (status, Wi-Fi, help, reset, free-text command). Status reports the active lighting input, the microphone state, and the LED board's link state and IP address. Lighting buttons answer *"LED board not connected…"* while the LED board is unreachable; the change is saved and applied when it returns.

### BLE and text commands
Connect a BLE UART app (for example nRF Connect or Serial Bluetooth Terminal in BLE mode) to **`OTL PC Tuner BLE`**. Send one command per line, ending each with a line break.

| Command | Action |
|---|---|
| `lights on` / `off` / `toggle` | Matrix power (the music keeps playing) |
| `brightness up` / `down` / `low` / `normal` / `high` / `maximum` / `0..255` | Brightness |
| `color <name>` / `color #RRGGBB` | Static color (23 names; see `help`) |
| `effect static` / `rainbow` / `blink` / `blend` / `fade-three` / `fade-seven` / `sparkle` / `pulse` / `wave` / `spectrum` | Effect |
| **`source auto` / `bluetooth` / `microphone`** (also `mic`) | Lighting input for the music effects |
| `sensitivity low` / `balanced` / `normal` / `high` / `maximum` / `0.1..3.0` | Music-effect sensitivity |
| `calibrate audio` | Reset the meters on both boards (for example after moving the microphone) |
| `volume up` / `down` / `low` / `normal` / `high` / `maximum` / `0..127` | Speaker volume |
| `mute on` / `off` / `toggle` | Mute |
| **`downmix stereo`** / `downmix mono` | Stereo (L/R) or both speakers playing L+R |
| `audio play` / `pause` / `stop` / `next` / `previous` | Control the playing phone or PC (AVRCP) |
| `wifi status` / `wifi reconnect` | Network and board-link status, or reconnect |
| `status` / `help` / `settings reset` | Full status, the command list, or default settings (Wi-Fi is kept) |

The full reference, including UUIDs and fragmentation, is in [docs/BLUETOOTH_COMMANDS.md](docs/BLUETOOTH_COMMANDS.md).

### IR remote
All 41 buttons work as before: power, brightness, colors, effects, and 1H–4H for sensitivity. They act on the LED board instantly and sync to the main board.

## Configuration

| Setting | Where | Default |
|---|---|---|
| Speaker I2S pins | `controller_node/controller_node.ino`: `SPEAKER_BCLK_PIN`, `SPEAKER_WS_PIN`, `SPEAKER_DATA_PIN` | 26 / 25 / 22 |
| Bluetooth names | `BLUETOOTH_NAME`, `BLE_CONTROL_NAME` | `OTL PC Tuner`, `OTL PC Tuner BLE` |
| Bootstrap Wi-Fi / setup SSID | `controller_node/LocalConfig.h` and `led_node/LocalConfig.h` (private; generated by `tools/configure_local.py`) | empty / `PC-Tuner-Setup`, `PC-Tuner-LED` |
| Matrix, IR and mic pins | `led_node/led_node.ino`: `LED_PIN`, `IR_PIN`, `MIC_SCK_PIN`, `MIC_WS_PIN`, `MIC_SD_PIN` | 4 / 34 / 33 / 32 / 35 |
| Matrix layout | `MATRIX_SERPENTINE` | `true` |
| Matrix current limit | `MATRIX_CURRENT_LIMIT_MA` | 2500 mA |
| Mic sample rate | `MIC_SAMPLE_RATE` | 22050 Hz |
| Link timing | `shared/NodeProtocol.h` (then run `tools/sync_shared.py`) | UDP port 4210, discovery 2 s, offline after 5 s, retries every 300 ms |
| Default lighting input and stereo | `shared/ControlProtocol.h` `ControlState` | `auto`, stereo |

## Troubleshooting

| Symptom | Check |
|---|---|
| Only one speaker plays, or both play the same thing | Measure `SD` voltages (left above 1.4 V, right 0.77–1.4 V). Make sure the output isn't set to Mono (`status` shows `output=stereo`). |
| One speaker is louder | `GAIN` pins are set differently. Make them identical and power-cycle. |
| Buzz or whine that follows the LED animation | Matrix current is sharing the amplifier ground. Rewire as a star, add the amplifier capacitors, and keep the I2S wires away from LED power. |
| `LED node=offline` | Is the LED board on the **same** router? Check its Serial Monitor for `wifi=connected` (or join `PC-Tuner-LED-XXXX` to enter router details). Some routers block device-to-device traffic ("AP/client isolation" or a guest network); turn that off for these boards. The link recovers by itself within a few seconds once both boards are on the network. |
| `mic=silent` or `mic=not-started` | Check the INMP441 wiring (3V3, SCK 33, WS 32, SD 35, L/R to GND). `silent` means the samples are all zero. |
| Mic effects stay dark | Raise `sensitivity` (try `high`). The noise floor adapts in about 3 s, so speak or clap louder than the background. Send `calibrate audio` after moving the board. |
| Lights flicker or the first LED shows wrong colors | Use the 74AHCT125 buffer, the series resistor, the 1000 µF capacitor, and a common ground. |
| Bluetooth stutters | Weak Wi-Fi makes the radio work harder. Move the board or the router, and keep the web page closed while listening. |
| Board 1 can't reach the router | 2.4 GHz only. Check the SSID and password through the setup hotspot (it returns about 30 s after failures). |

## Development and tests

Edit shared code **only in `shared/`**, then copy it into both sketches:

```powershell
python tools/sync_shared.py          # copy shared/ into controller_node/ and led_node/
python tools/sync_shared.py --check  # fail if any copy is stale
python tools/build_web.py            # web/index.html -> controller_node/WebPage.h
python tools/run_local_tests.py      # native C++ tests (MSVC/g++) + web simulator tests
python tools/compile_firmware.py     # compile both sketches with arduino-cli (no upload)
python tools/local_server.py         # loopback simulator at http://localhost:8765
```

The tests cover:
- command parsing for every color, effect, source and level, and all 41 IR bindings;
- every board-link packet codec, with corruption and version rejection, plus the link timing rules;
- source selection, the band analyzer, DC removal, the meter, beat detection and microphone noise-floor learning;
- the effect renderer;
- every web-page button against the simulator.

## Project layout

```text
controller_node/       Board 1 sketch (main ESP32): audio, Wi-Fi, web, BLE, board link
  controller_node.ino    setup/loop, A2DP stereo, audio levels, UDP link, NVS settings
  WebControl.*           HTTP server, Wi-Fi provisioning task, mDNS, status text
  TunerWiFi.*            bounded ESP-IDF Wi-Fi driver (STA + open setup AP)
  BleControl.*           BLE Nordic UART service
  ControlBridge.*        command queues and status snapshot shared by web/BLE
  BluetoothResources.*   BTDM controller start-up with bounded connections
  NetworkValidation.h    router credential checks
  WebPage.h              generated from web/index.html
led_node/              Board 2 sketch (LED ESP32): matrix, INMP441 mic, IR, Wi-Fi, board link
  led_node.ino           setup/loop, mic task, input selection, effects, link, NVS
  AudioEffects.*         sparkle / pulse / wave / spectrum renderer (portable)
  IrControl.*            41 IR button bindings
shared/                Edit here, then run tools/sync_shared.py
  ControlProtocol.*      text commands, state, colors, effects, sources, help
  NodeProtocol.*         board-link packet formats and timing (protocol v2)
  NodeUdp.*              non-blocking UDP socket (lwIP) for the board link
  TunerWiFi.*            bounded ESP-IDF Wi-Fi driver (router + open setup hotspot)
  NetworkValidation.h    router credential checks
  LocalConfig.example.h  template for the private bootstrap Wi-Fi file
  AudioAnalysis.*        band analyzer, DC blocker, meter, noise floor, source selection
  RuntimeResources.*     memory profile and diagnostics
web/index.html         web page source
tests/                 native C++ tests and simulator driver
tools/                 build, sync, test, compile, simulator, serial capture, remote access
docs/                  testing checklist, BLE commands, Wi-Fi and Internet guide
```

## Roadmap

Done in this version:
- [x] Wi-Fi web control, provisioning and mDNS on the main board
- [x] Dual-ESP32 split, with the speakers and Bluetooth on the main board and the matrix on the LED board
- [x] Board link over the home router (UDP), with automatic discovery, acknowledged commands, offline replies and automatic reconnection (ESP-NOW was tried first and dropped; see "How it works")
- [x] INMP441 microphone lighting input with Auto / Bluetooth / Microphone selection
- [x] True stereo through two MAX98357A amplifiers
- [x] Settings saved in NVS on both boards
- [x] Current-aware LED brightness limiting

Planned next:
1. **Hardware acceptance** of this build ([docs/TESTING.md](docs/TESTING.md)), then promote it to `main`.
2. **PC power companion node**: a third ESP32 with an optocoupler across the motherboard power header, controlled over the same UDP protocol (`NodeType::PcPower` is reserved).
3. **Board-link authentication** (a shared key and message signatures), so other devices on the home network can't send lighting commands.
4. **True FFT spectrum** (8 bands) on the LED board, which has spare CPU.
5. **OTA updates** (needs a partition with OTA slots; Board 1 is at 1.77 MB, so it fits in 1.9 MB OTA slots).
6. Matrix rotation and origin settings, color/gamma correction, and a per-input sensitivity.
7. Bonded/encrypted BLE, Bluetooth track metadata, and a dedicated IR layout for playback.

## Safety notes

- Never connect a speaker to an ESP32 pin, or either speaker wire to ground (BTL outputs).
- Never power the matrix or amplifiers from an ESP32's regulator.
- Check polarity before connecting the 5 V supply, and fuse it.
- Keep the INMP441 and IR receiver on **3.3 V**.
- The web page and setup hotspot have no login. Don't forward port 80. Use the email-gated tunnel or a VPN for remote access ([docs/WEB_AND_INTERNET.md](docs/WEB_AND_INTERNET.md)).
- Any future PC power interface must be isolated (optocoupler). Never wire a motherboard header directly to an ESP32.
