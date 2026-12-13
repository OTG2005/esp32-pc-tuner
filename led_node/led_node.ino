/*
  OTL PC Tuner - Board 2: LED matrix, microphone and IR node

  Board: ESP32 DevKit V1, 30-pin (any original ESP32 works).

  Hardware:
    - GPIO 4  -> 8x8 WS2812B matrix DIN (through 74AHCT125 + 330-470 ohm resistor)
    - GPIO 34 <- 3.3 V IR receiver OUT (VS1838B / TSOP style)
    - INMP441 I2S microphone: SCK=GPIO 33, WS=GPIO 32, SD=GPIO 35, L/R=GND

  Responsibilities:
    - Renders every lighting effect locally, including the four music effects
      (sparkle, pulse, wave, spectrum).
    - Music effects follow the selected lighting input:
        bluetooth  - audio features streamed by the main ESP32 over ESP-NOW
        microphone - the INMP441 on this board (room sound)
        auto       - Bluetooth while music plays, otherwise the microphone
      The speakers are on the main ESP32; this board never outputs audio.
    - ESP-NOW link to the main ESP32: no router or Wi-Fi password needed. The
      board scans channels until it hears the controller's beacon, then locks
      on and follows it if the router changes channel.
    - IR remote: applies changes immediately and syncs them to the controller
      so the web page and BLE status stay correct.
    - Keeps working on its own (IR + microphone effects) if the main ESP32 is
      off; settings persist in NVS.
    - Estimates matrix current and scales frames above the configured budget.
*/

#include <Arduino.h>
#include <Adafruit_NeoPixel.h>
#include <IRremote.hpp>
#include <Preferences.h>
#include <WiFi.h>
#include <driver/i2s.h>
#include <esp_wifi.h>
#include <math.h>
#include <string.h>

#include "AudioAnalysis.h"
#include "AudioEffects.h"
#include "ControlProtocol.h"
#include "EspNowLink.h"
#include "IrControl.h"
#include "NodeProtocol.h"
#include "RuntimeResources.h"

// ------------------------------- Hardware ---------------------------------

constexpr uint8_t IR_PIN = 34;
constexpr uint8_t LED_PIN = 4;

// INMP441 microphone (I2S0 RX). L/R tied to GND selects the left slot; the
// firmware also detects a mic wired to the right slot automatically.
constexpr i2s_port_t MIC_I2S_PORT = I2S_NUM_0;
constexpr int MIC_SCK_PIN = 33;
constexpr int MIC_WS_PIN = 32;
constexpr int MIC_SD_PIN = 35;
constexpr uint32_t MIC_SAMPLE_RATE = 22050;
constexpr size_t MIC_FRAMES = 256; // ~11.6 ms per block

constexpr uint8_t MATRIX_WIDTH = node_protocol::MATRIX_WIDTH;
constexpr uint8_t MATRIX_HEIGHT = node_protocol::MATRIX_HEIGHT;
constexpr uint16_t PIXEL_COUNT = node_protocol::PIXEL_COUNT;

// Most 8x8 WS2812 panels use serpentine rows. Change to false for progressive
// row wiring. Y=0 is treated as the bottom of the matrix.
constexpr bool MATRIX_SERPENTINE = true;

// Matrix current budget (mA). Frames estimated above this are dimmed so the
// shared 5 V supply is never overloaded by the LEDs. 64 px full white would be
// ~3840 mA; 2500 mA leaves headroom for both amplifiers and both ESP32s.
constexpr uint32_t MATRIX_CURRENT_LIMIT_MA = 2500;
constexpr uint32_t LED_CHANNEL_MA = 20; // per color channel at full duty
constexpr uint32_t LED_IDLE_MA = 1;     // per pixel, LEDs off

constexpr char FIRMWARE_MARKER[] = "dual-esp32-espnow-2";
constexpr uint32_t AUDIO_FRAME_MS = 30;
constexpr uint32_t SETTINGS_SAVE_DELAY_MS = 3000;

// ------------------------------ Peripherals --------------------------------

Adafruit_NeoPixel strip(PIXEL_COUNT, LED_PIN, NEO_GRB + NEO_KHZ800);

SET_LOOP_TASK_STACK_SIZE(runtime_resources::LOOP_STACK_BYTES);

// ------------------------------ Light state --------------------------------

ControlState controls;
uint32_t animationTimestamp = 0;
uint8_t animationPhase = 0;
bool audioFrameCleared = true;
uint32_t lastAudioFrameMs = 0;

// Lighting changed by IR while the controller was unreachable.
bool localChangesPending = false;

// ------------------------------- Settings ----------------------------------

struct StoredLedSettings {
  uint8_t version;
  node_protocol::LightState state;
  uint8_t channel;
  bool localChangesPending;
};
constexpr uint8_t STORED_LED_VERSION = 2;

Preferences ledPrefs;
bool ledPrefsReady = false;
bool settingsDirty = false;
uint32_t settingsChangedMs = 0;
uint8_t savedChannel = 1;

// ------------------------------- Audio input -------------------------------

portMUX_TYPE micMux = portMUX_INITIALIZER_UNLOCKED;
RawAudioLevels micLevels = {};
volatile node_protocol::MicStatus micStatus = node_protocol::MicStatus::NotStarted;
bool micStarted = false;

RawAudioLevels bluetoothLevels = {}; // from controller AudioFeatures packets
AudioMeter audioMeter;
AudioEffectRenderer audioEffects;
node_protocol::ActiveAudio activeAudio = node_protocol::ActiveAudio::None;

// ----------------------------- ESP-NOW link --------------------------------

uint8_t controllerMac[6] = {};
bool controllerLinked = false;
uint32_t lastControllerMs = 0;
uint8_t scanChannel = 1;
uint32_t lastHopMs = 0;
uint32_t lastAnnounceMs = 0;
uint16_t linkTxSequence = 0;
uint16_t lastCommandSequence = 0;
bool haveCommandSequence = false;
uint32_t lastControllerUptimeSec = 0;

struct PendingStateSync {
  bool active = false;
  uint16_t sequence = 0;
  uint8_t retriesLeft = 0;
  uint32_t lastSentMs = 0;
  node_protocol::LedStateSyncPayload payload = {};
};
PendingStateSync pendingSync;

// ----------------------------- Settings (NVS) ------------------------------

void markSettingsChanged() {
  settingsDirty = true;
  settingsChangedMs = millis();
}

void loadSettings() {
  ledPrefsReady = ledPrefs.begin("pc-led", false);
  if (!ledPrefsReady) return;
  StoredLedSettings stored;
  if (ledPrefs.getBytesLength("state") != sizeof(stored) ||
      ledPrefs.getBytes("state", &stored, sizeof(stored)) != sizeof(stored) ||
      stored.version != STORED_LED_VERSION)
    return;
  // Re-validate through the protocol decoder's rules.
  if (strcmp(effectName(stored.state.mode), "unknown") == 0 ||
      !isValidLightingSource(stored.state.source))
    return;
  node_protocol::applyLightState(controls, stored.state, node_protocol::SYNC_FLAG_ALL);
  if (stored.channel >= node_protocol::MIN_CHANNEL &&
      stored.channel <= node_protocol::MAX_CHANNEL)
    savedChannel = stored.channel;
  localChangesPending = stored.localChangesPending;
  Serial.println(F("[settings] restored lighting settings"));
}

void saveSettingsIfDue() {
  if (!settingsDirty || !ledPrefsReady ||
      static_cast<uint32_t>(millis() - settingsChangedMs) < SETTINGS_SAVE_DELAY_MS)
    return;
  StoredLedSettings stored;
  memset(&stored, 0, sizeof(stored));
  stored.version = STORED_LED_VERSION;
  stored.state = node_protocol::lightStateFrom(controls);
  stored.channel = controllerLinked ? espnow_link::channel() : savedChannel;
  stored.localChangesPending = localChangesPending;
  ledPrefs.putBytes("state", &stored, sizeof(stored));
  settingsDirty = false;
}

// ----------------------------- Matrix helpers ------------------------------

uint16_t matrixIndex(uint8_t x, uint8_t y) {
  if (x >= MATRIX_WIDTH || y >= MATRIX_HEIGHT) return 0;
  if (MATRIX_SERPENTINE && (y & 1U)) {
    x = static_cast<uint8_t>(MATRIX_WIDTH - 1U - x);
  }
  return static_cast<uint16_t>(y) * MATRIX_WIDTH + x;
}

void setMatrixPixel(uint8_t x, uint8_t y, uint32_t color) {
  strip.setPixelColor(matrixIndex(x, y), color);
}

uint32_t scaleColor(uint32_t color, float scale) {
  if (scale < 0.0f) scale = 0.0f;
  if (scale > 1.0f) scale = 1.0f;
  const uint8_t red = static_cast<uint8_t>(((color >> 16) & 0xFFU) * scale);
  const uint8_t green = static_cast<uint8_t>(((color >> 8) & 0xFFU) * scale);
  const uint8_t blue = static_cast<uint8_t>((color & 0xFFU) * scale);
  return strip.Color(red, green, blue);
}

uint32_t colorWheel(uint8_t position) {
  position = static_cast<uint8_t>(255U - position);
  if (position < 85U) {
    return strip.Color(static_cast<uint8_t>(255U - position * 3U), 0,
                       static_cast<uint8_t>(position * 3U));
  }
  if (position < 170U) {
    position = static_cast<uint8_t>(position - 85U);
    return strip.Color(0, static_cast<uint8_t>(position * 3U),
                       static_cast<uint8_t>(255U - position * 3U));
  }
  position = static_cast<uint8_t>(position - 170U);
  return strip.Color(static_cast<uint8_t>(position * 3U),
                     static_cast<uint8_t>(255U - position * 3U), 0);
}

// Shows the frame after limiting its estimated current to the budget.
// Pixel bytes are already scaled by setBrightness(), so they match the output.
void showMatrix() {
  uint8_t *pixels = strip.getPixels();
  const size_t byteCount = static_cast<size_t>(PIXEL_COUNT) * 3U;
  uint32_t sum = 0;
  for (size_t i = 0; i < byteCount; ++i) sum += pixels[i];
  const uint32_t colorMa = (sum * LED_CHANNEL_MA) / 255U;
  const uint32_t budgetMa = MATRIX_CURRENT_LIMIT_MA - PIXEL_COUNT * LED_IDLE_MA;
  if (colorMa > budgetMa) {
    const uint32_t scale256 = (budgetMa * 256U) / colorMa;
    for (size_t i = 0; i < byteCount; ++i)
      pixels[i] = static_cast<uint8_t>((pixels[i] * scale256) >> 8);
  }
  strip.show();
}

void fillStrip(uint32_t color) {
  strip.fill(color, 0, PIXEL_COUNT);
  showMatrix();
}

void applyLocalLightState() {
  strip.setBrightness(controls.brightness);
  if (!controls.lightsOn || controls.brightness == 0) {
    strip.clear();
  } else if (controls.mode == MODE_STATIC) {
    strip.fill(controls.color, 0, PIXEL_COUNT);
  } else {
    strip.clear();
  }
  animationTimestamp = 0;
  audioFrameCleared = true;
  showMatrix();
}

// ----------------------- Local non-audio animations ------------------------

void renderRainbow() {
  if (static_cast<uint32_t>(millis() - animationTimestamp) < 40U) return;
  animationTimestamp = millis();
  ++animationPhase;
  for (uint8_t y = 0; y < MATRIX_HEIGHT; ++y) {
    for (uint8_t x = 0; x < MATRIX_WIDTH; ++x) {
      setMatrixPixel(x, y,
                     colorWheel(static_cast<uint8_t>(animationPhase + x * 12U + y * 8U)));
    }
  }
  showMatrix();
}

void renderBlink() {
  if (static_cast<uint32_t>(millis() - animationTimestamp) < 250U) return;
  animationTimestamp = millis();
  static uint8_t colorIndex = 0;
  const uint32_t colors[] = {strip.Color(255, 0, 0), strip.Color(0, 255, 0),
                             strip.Color(0, 0, 255)};
  fillStrip(colors[colorIndex]);
  colorIndex = static_cast<uint8_t>((colorIndex + 1U) % 3U);
}

void renderColorBlend() {
  if (static_cast<uint32_t>(millis() - animationTimestamp) < 25U) return;
  animationTimestamp = millis();
  animationPhase = static_cast<uint8_t>(animationPhase + 2U);
  fillStrip(colorWheel(animationPhase));
}

void renderFade(bool sevenColors) {
  if (static_cast<uint32_t>(millis() - animationTimestamp) < 18U) return;
  animationTimestamp = millis();

  static uint8_t fadeValue = 0;
  static int8_t fadeDirection = 3;
  static uint8_t colorIndex = 0;
  const uint32_t colors[] = {
      strip.Color(255, 0, 0),   strip.Color(0, 255, 0),
      strip.Color(0, 0, 255),   strip.Color(255, 255, 0),
      strip.Color(255, 0, 255), strip.Color(0, 255, 255),
      strip.Color(255, 255, 255)};
  const uint8_t colorCount = sevenColors ? 7U : 3U;
  colorIndex %= colorCount;

  int nextValue = static_cast<int>(fadeValue) + fadeDirection;
  if (nextValue >= 255) {
    nextValue = 255;
    fadeDirection = -3;
  } else if (nextValue <= 0) {
    nextValue = 0;
    fadeDirection = 3;
    colorIndex = static_cast<uint8_t>((colorIndex + 1U) % colorCount);
  }
  fadeValue = static_cast<uint8_t>(nextValue);

  const float gammaCorrected = powf(static_cast<float>(fadeValue) / 255.0f, 2.2f);
  fillStrip(scaleColor(colors[colorIndex], gammaCorrected));
}

// ------------------------------ Microphone ---------------------------------

bool setupMicrophone() {
  i2s_config_t config;
  memset(&config, 0, sizeof(config));
  config.mode = static_cast<i2s_mode_t>(I2S_MODE_MASTER | I2S_MODE_RX);
  config.sample_rate = MIC_SAMPLE_RATE;
  config.bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT;
  config.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT; // read both slots
  config.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  config.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  config.dma_buf_count = 4;
  config.dma_buf_len = MIC_FRAMES;
  config.use_apll = false;

  i2s_pin_config_t pins;
  memset(&pins, 0, sizeof(pins));
  pins.mck_io_num = I2S_PIN_NO_CHANGE; // never drive GPIO 0 as MCLK
  pins.bck_io_num = MIC_SCK_PIN;
  pins.ws_io_num = MIC_WS_PIN;
  pins.data_out_num = I2S_PIN_NO_CHANGE;
  pins.data_in_num = MIC_SD_PIN;

  if (i2s_driver_install(MIC_I2S_PORT, &config, 0, nullptr) != ESP_OK) return false;
  if (i2s_set_pin(MIC_I2S_PORT, &pins) != ESP_OK) {
    i2s_driver_uninstall(MIC_I2S_PORT);
    return false;
  }
  i2s_zero_dma_buffer(MIC_I2S_PORT);
  return true;
}

void microphoneTask(void *) {
  static int32_t raw[MIC_FRAMES * 2U];
  static int32_t mono[MIC_FRAMES];
  BandAnalyzer analyzer;
  DcBlocker dcBlocker;
  uint32_t sequence = 0;
  uint8_t slot = 0;          // 0 = left (L/R to GND), 1 = right
  uint8_t otherWins = 0;
  uint16_t silentBlocks = 0;

  for (;;) {
    size_t bytesRead = 0;
    if (i2s_read(MIC_I2S_PORT, raw, sizeof(raw), &bytesRead, portMAX_DELAY) != ESP_OK ||
        bytesRead < sizeof(int32_t) * 2U) {
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }
    const size_t frames = bytesRead / (sizeof(int32_t) * 2U);

    // The unused slot is tri-stated by the mic and reads (nearly) constant,
    // so sample-to-sample activity identifies the slot the mic talks in.
    uint64_t activity[2] = {0, 0};
    for (size_t i = 1; i < frames; ++i) {
      for (uint8_t s = 0; s < 2; ++s) {
        const int32_t a = raw[i * 2U + s] >> 8;
        const int32_t b = raw[(i - 1U) * 2U + s] >> 8;
        activity[s] += static_cast<uint64_t>(a > b ? a - b : b - a);
      }
    }
    const uint8_t other = static_cast<uint8_t>(slot ^ 1U);
    if (activity[other] > activity[slot] * 4U + 64U) {
      if (++otherWins >= 10) {
        slot = other;
        otherWins = 0;
        dcBlocker.reset();
        analyzer.reset();
        ets_printf("[mic] using the %s I2S slot\n", slot ? "right" : "left");
      }
    } else {
      otherWins = 0;
    }

    // INMP441: 24-bit sample, MSB-aligned in a 32-bit word.
    for (size_t i = 0; i < frames; ++i) mono[i] = raw[i * 2U + slot] >> 8;
    dcBlocker.process(mono, frames);
    if (++sequence == 0) sequence = 1;
    const RawAudioLevels levels = analyzer.analyze(mono, frames, sequence, millis());

    const bool silent = activity[0] == 0 && activity[1] == 0;
    silentBlocks = silent ? static_cast<uint16_t>(silentBlocks < 1000 ? silentBlocks + 1 : 1000) : 0;

    portENTER_CRITICAL(&micMux);
    micLevels = levels;
    portEXIT_CRITICAL(&micMux);
    micStatus = silentBlocks > 90 ? node_protocol::MicStatus::Silent
                                  : node_protocol::MicStatus::Ok;
  }
}

RawAudioLevels latestMicLevels() {
  RawAudioLevels copy;
  portENTER_CRITICAL(&micMux);
  copy = micLevels;
  portEXIT_CRITICAL(&micMux);
  return copy;
}

// ----------------------------- Audio pipeline ------------------------------

void updateAudioInput(uint32_t now) {
  const bool bluetoothFresh = controllerLinked &&
      isFreshAudio(now, bluetoothLevels.sequence, bluetoothLevels.timestampMs,
                   node_protocol::FEATURES_TIMEOUT_MS);
  const RawAudioLevels mic = latestMicLevels();
  const bool micFresh = micStarted &&
      micStatus == node_protocol::MicStatus::Ok &&
      isFreshAudio(now, mic.sequence, mic.timestampMs, MICROPHONE_TIMEOUT_MS);

  const node_protocol::ActiveAudio next =
      resolveActiveAudio(controls.source, bluetoothFresh, micFresh);
  if (next != activeAudio) {
    audioMeter.reset();
    Serial.printf("[audio] lighting input: %s\n", node_protocol::activeAudioName(next));
    activeAudio = next;
  }
  switch (activeAudio) {
    case node_protocol::ActiveAudio::Bluetooth:
      audioMeter.update(bluetoothLevels, controls.sensitivity, false, now);
      break;
    case node_protocol::ActiveAudio::Microphone:
      audioMeter.update(mic, controls.sensitivity, true, now);
      break;
    case node_protocol::ActiveAudio::None:
      audioMeter.reset();
      break;
  }
}

void renderAudioFrame() {
  const bool active = audioEffects.render(controls.mode, audioMeter.levels());
  if (!active && audioFrameCleared) return; // already dark
  const uint8_t *rgb = audioEffects.rgb();
  for (uint8_t y = 0; y < MATRIX_HEIGHT; ++y) {
    for (uint8_t x = 0; x < MATRIX_WIDTH; ++x) {
      const size_t offset = (static_cast<size_t>(y) * MATRIX_WIDTH + x) * 3U;
      setMatrixPixel(x, y, strip.Color(rgb[offset], rgb[offset + 1U], rgb[offset + 2U]));
    }
  }
  showMatrix();
  audioFrameCleared = !active;
}

void updateLights(uint32_t now) {
  const bool audioFrameDue =
      static_cast<uint32_t>(now - lastAudioFrameMs) >= AUDIO_FRAME_MS;
  if (audioFrameDue) {
    lastAudioFrameMs = now;
    updateAudioInput(now); // keeps telemetry/meters current in every mode
  }
  if (!controls.lightsOn || controls.brightness == 0 || controls.mode == MODE_STATIC) return;

  if (node_protocol::isAudioEffectMode(controls.mode)) {
    if (audioFrameDue) renderAudioFrame();
    return;
  }
  switch (controls.mode) {
    case MODE_RAINBOW: renderRainbow(); break;
    case MODE_BLINK: renderBlink(); break;
    case MODE_COLOR_BLEND: renderColorBlend(); break;
    case MODE_FADE_3: renderFade(false); break;
    case MODE_FADE_7: renderFade(true); break;
    default: controls.mode = MODE_RAINBOW; break;
  }
}

// --------------------------- ESP-NOW node link -----------------------------

void sendAnnounce(uint32_t now) {
  if (!controllerLinked) return;
  node_protocol::NodeAnnouncePayload payload;
  esp_wifi_get_mac(WIFI_IF_STA, payload.nodeId);
  payload.state = node_protocol::lightStateFrom(controls);
  payload.channel = espnow_link::channel();
  payload.activeAudio = activeAudio;
  payload.micStatus = micStarted ? micStatus : node_protocol::MicStatus::NotStarted;
  const DisplayAudioLevels &levels = audioMeter.levels();
  payload.level = node_protocol::encodeUnit(levels.overall);
  payload.bass = node_protocol::encodeUnit(levels.bass);
  payload.mid = node_protocol::encodeUnit(levels.mid);
  payload.treble = node_protocol::encodeUnit(levels.treble);
  payload.uptimeSec = now / 1000U;

  uint8_t packet[node_protocol::MAX_PACKET_BYTES];
  const size_t length = node_protocol::encodeNodeAnnounce(
      packet, sizeof(packet), node_protocol::NodeType::LedMatrix,
      localChangesPending ? node_protocol::ANNOUNCE_FLAG_LOCAL_CHANGES : 0,
      ++linkTxSequence, payload);
  if (length) espnow_link::send(controllerMac, packet, length);
  lastAnnounceMs = now;
}

void sendAck(const uint8_t mac[6], uint16_t ackedSequence,
             node_protocol::PacketType ackedType) {
  node_protocol::AckPayload ack;
  ack.ackedSequence = ackedSequence;
  ack.ackedType = ackedType;
  uint8_t packet[node_protocol::MAX_PACKET_BYTES];
  const size_t length = node_protocol::encodeAck(
      packet, sizeof(packet), node_protocol::NodeType::LedMatrix, ++linkTxSequence, ack);
  if (length) espnow_link::send(mac, packet, length);
}

void queueStateSyncToController(uint8_t syncFlags) {
  const uint8_t previous = pendingSync.active ? pendingSync.payload.syncFlags : 0;
  pendingSync.payload.state = node_protocol::lightStateFrom(controls);
  pendingSync.payload.syncFlags = static_cast<uint8_t>(previous | syncFlags);
  pendingSync.sequence = ++linkTxSequence;
  pendingSync.retriesLeft = node_protocol::COMMAND_MAX_RETRIES;
  pendingSync.lastSentMs = 0;
  pendingSync.active = true;
}

void linkToController(const uint8_t mac[6], uint32_t now) {
  const bool changed = !controllerLinked || memcmp(controllerMac, mac, 6) != 0;
  memcpy(controllerMac, mac, 6);
  lastControllerMs = now;
  if (!changed) return;
  controllerLinked = true;
  haveCommandSequence = false;
  if (espnow_link::channel() != savedChannel) {
    savedChannel = espnow_link::channel();
    markSettingsChanged();
  }
  char text[18];
  espnow_link::formatMac(mac, text);
  Serial.printf("[link] controller %s found on channel %u\n", text,
                static_cast<unsigned>(espnow_link::channel()));
  sendAnnounce(now);
}

void handleLinkPacket(const espnow_link::Packet &packet, uint32_t now) {
  node_protocol::PacketHeader header;
  if (!node_protocol::decodeHeader(packet.data, packet.length, header)) return;
  if (header.nodeType != node_protocol::NodeType::Controller) return;
  // Once linked, ignore other controllers (e.g. a second PC Tuner nearby).
  if (controllerLinked && memcmp(controllerMac, packet.mac, 6) != 0 &&
      static_cast<uint32_t>(now - lastControllerMs) < node_protocol::CONTROLLER_LOST_TIMEOUT_MS)
    return;

  switch (header.type) {
    case node_protocol::PacketType::Beacon: {
      node_protocol::BeaconPayload beacon;
      if (!node_protocol::decodeBeacon(packet.data, packet.length, beacon)) return;
      // Frames can leak into adjacent channels; trust the beacon's channel.
      if (beacon.channel != espnow_link::channel()) espnow_link::setChannel(beacon.channel);
      // Controller rebooted: its sequence numbers restart, so forget the last one.
      if (beacon.uptimeSec < lastControllerUptimeSec) haveCommandSequence = false;
      lastControllerUptimeSec = beacon.uptimeSec;
      linkToController(packet.mac, now);
      break;
    }
    case node_protocol::PacketType::LedCommand: {
      node_protocol::LedCommandPayload command;
      if (!node_protocol::decodeLedCommand(packet.data, packet.length, command)) return;
      linkToController(packet.mac, now);
      sendAck(packet.mac, header.sequence, header.type);
      if (haveCommandSequence && header.sequence == lastCommandSequence) return; // retry
      lastCommandSequence = header.sequence;
      haveCommandSequence = true;
      node_protocol::applyLightState(controls, command.state, node_protocol::SYNC_FLAG_ALL);
      if (command.commandFlags & node_protocol::COMMAND_FLAG_CALIBRATE) {
        audioMeter.reset();
        audioEffects.reset();
      }
      localChangesPending = false;
      applyLocalLightState();
      markSettingsChanged();
      break;
    }
    case node_protocol::PacketType::AudioFeatures: {
      node_protocol::AudioFeaturesPayload features;
      if (!node_protocol::decodeAudioFeatures(packet.data, packet.length, features)) return;
      lastControllerMs = now;
      if (!(features.featureFlags & node_protocol::FEATURE_FLAG_ACTIVE)) {
        bluetoothLevels = RawAudioLevels{};
        return;
      }
      bluetoothLevels.average = features.average;
      bluetoothLevels.peak = features.peak;
      bluetoothLevels.bass = features.bass;
      bluetoothLevels.mid = features.mid;
      bluetoothLevels.treble = features.treble;
      bluetoothLevels.sequence = features.sequence ? features.sequence : 1U;
      bluetoothLevels.timestampMs = now;
      break;
    }
    case node_protocol::PacketType::Ack: {
      node_protocol::AckPayload ack;
      if (node_protocol::decodeAck(packet.data, packet.length, ack) &&
          pendingSync.active && ack.ackedSequence == pendingSync.sequence)
        pendingSync.active = false;
      lastControllerMs = now;
      break;
    }
    default:
      break;
  }
}

void serviceNodeLink() {
  if (!espnow_link::started()) return;
  const uint32_t now = millis();

  espnow_link::Packet packet;
  for (int i = 0; i < 12 && espnow_link::receive(packet); ++i) handleLinkPacket(packet, now);

  if (controllerLinked &&
      static_cast<uint32_t>(now - lastControllerMs) > node_protocol::CONTROLLER_LOST_TIMEOUT_MS) {
    controllerLinked = false;
    bluetoothLevels = RawAudioLevels{};
    pendingSync.active = false;
    scanChannel = espnow_link::channel();
    lastHopMs = now;
    Serial.println(F("[link] controller lost; scanning Wi-Fi channels"));
  }

  if (!controllerLinked) {
    // Scan 1..13 until a beacon arrives, starting from the last good channel.
    if (static_cast<uint32_t>(now - lastHopMs) >= node_protocol::CHANNEL_DWELL_MS) {
      lastHopMs = now;
      scanChannel = scanChannel >= node_protocol::MAX_CHANNEL
                        ? node_protocol::MIN_CHANNEL
                        : static_cast<uint8_t>(scanChannel + 1U);
      espnow_link::setChannel(scanChannel);
    }
    return;
  }

  if (static_cast<uint32_t>(now - lastAnnounceMs) >= node_protocol::ANNOUNCE_INTERVAL_MS)
    sendAnnounce(now);

  if (pendingSync.active &&
      (pendingSync.lastSentMs == 0 ||
       static_cast<uint32_t>(now - pendingSync.lastSentMs) >=
           node_protocol::COMMAND_RETRY_INTERVAL_MS)) {
    if (pendingSync.retriesLeft == 0) {
      pendingSync.active = false;
      localChangesPending = true; // the next announce carries the change
    } else {
      uint8_t buffer[node_protocol::MAX_PACKET_BYTES];
      const size_t length = node_protocol::encodeLedStateSync(
          buffer, sizeof(buffer), pendingSync.sequence, pendingSync.payload);
      if (length) espnow_link::send(controllerMac, buffer, length);
      pendingSync.lastSentMs = now;
      --pendingSync.retriesLeft;
    }
  }
}

bool setupRadio() {
  WiFi.persistent(false);
  if (!WiFi.mode(WIFI_STA)) return false;
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false); // never join a router; ESP-NOW only
  esp_wifi_set_ps(WIFI_PS_NONE);  // lowest latency; no Bluetooth on this board
  if (!espnow_link::begin(16)) return false;
  scanChannel = savedChannel;
  espnow_link::setChannel(scanChannel);
  lastHopMs = millis();
  return true;
}

// ------------------------------ IR controls --------------------------------

void processIrCommand(uint16_t command, bool isRepeat) {
  ControlCommand parsed;
  if (!parseIrControl(command, isRepeat, parsed)) return;

  const ControlResult result = applyControlCommand(controls, parsed, false);
  if (!result.ok) return;
  if (result.actions & ACTION_LIGHTS) applyLocalLightState();
  if (result.actions & ACTION_CALIBRATE) audioMeter.reset();

  uint8_t syncFlags = node_protocol::SYNC_FLAG_NONE;
  switch (parsed.kind) {
    case CommandKind::Lights: syncFlags = node_protocol::SYNC_FLAG_POWER; break;
    case CommandKind::Brightness: syncFlags = node_protocol::SYNC_FLAG_BRIGHTNESS; break;
    case CommandKind::Color:
      syncFlags = node_protocol::SYNC_FLAG_COLOR | node_protocol::SYNC_FLAG_MODE;
      break;
    case CommandKind::Effect: syncFlags = node_protocol::SYNC_FLAG_MODE; break;
    case CommandKind::Sensitivity: syncFlags = node_protocol::SYNC_FLAG_SENSITIVITY; break;
    case CommandKind::Source: syncFlags = node_protocol::SYNC_FLAG_SOURCE; break;
    default: break;
  }
  if (syncFlags == node_protocol::SYNC_FLAG_NONE) return;
  markSettingsChanged();
  if (controllerLinked) queueStateSyncToController(syncFlags);
  else localChangesPending = true;
}

void checkIrInput() {
  if (!IrReceiver.decode()) return;
  const bool known = IrReceiver.decodedIRData.protocol != UNKNOWN;
  const bool isRepeat =
      (IrReceiver.decodedIRData.flags & IRDATA_FLAGS_IS_REPEAT) != 0U;
  const uint16_t command = IrReceiver.decodedIRData.command;
  IrReceiver.resume();
  if (known) processIrCommand(command, isRepeat);
}

// -------------------------------- Arduino ----------------------------------

void setup() {
  Serial.begin(115200);
  delay(100);
  installRuntimeDiagnostics();
  Serial.printf("OTL PC Tuner LED node startup: %s\n", FIRMWARE_MARKER);
  logRuntimeMemory("boot");

  loadSettings();
  strip.begin();
  applyLocalLightState();

  IrReceiver.begin(IR_PIN, DISABLE_LED_FEEDBACK);
  audioEffects.seed(static_cast<uint32_t>(esp_random()));

  micStarted = setupMicrophone() &&
      xTaskCreatePinnedToCore(microphoneTask, "pc-mic", 4096, nullptr, 2, nullptr, 0) == pdPASS;
  Serial.println(micStarted ? F("[mic] INMP441 capture started (I2S0 RX, 22.05 kHz)")
                            : F("[mic] ERROR: microphone I2S could not start"));

  if (setupRadio()) {
    Serial.printf("[link] ESP-NOW ready; searching for the controller from channel %u\n",
                  static_cast<unsigned>(scanChannel));
  } else {
    Serial.println(F("[link] ERROR: ESP-NOW could not start; running stand-alone"));
  }

  Serial.println(F("LED node ready: 8x8 matrix (GPIO 4), IR (GPIO 34), INMP441 mic, ESP-NOW."));
}

void loop() {
  const uint32_t now = millis();
  checkIrInput();
  serviceNodeLink();
  updateLights(now);
  saveSettingsIfDue();

  static uint32_t lastStatusLog = 0;
  if (static_cast<uint32_t>(now - lastStatusLog) >= runtime_resources::MEMORY_LOG_INTERVAL_MS) {
    lastStatusLog = now;
    logRuntimeMemory("running");
    Serial.printf("[status] controller=%s channel=%u input=%s mic=%s level=%.2f "
                  "noise-floor=%.0f dropped=%lu\n",
                  controllerLinked ? "linked" : "searching",
                  static_cast<unsigned>(espnow_link::channel()),
                  node_protocol::activeAudioName(activeAudio),
                  node_protocol::micStatusName(micStarted ? micStatus
                                                         : node_protocol::MicStatus::NotStarted),
                  audioMeter.levels().overall, audioMeter.noiseFloor(),
                  static_cast<unsigned long>(espnow_link::droppedPackets()));
  }

  delay(1);
}
