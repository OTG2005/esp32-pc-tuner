// Native tests compile the LED node's synced copies of the shared sources;
// tools/sync_shared.py --check (run by run_local_tests.py) proves they equal
// shared/. RuntimeResources.h is header-only constants here.
#include "../led_node/AudioAnalysis.h"
#include "../led_node/AudioEffects.h"
#include "../led_node/ControlProtocol.h"
#include "../led_node/IrControl.h"
#include "../led_node/NodeProtocol.h"
#include "../led_node/RuntimeResources.h"
#include "../controller_node/NetworkValidation.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static int checks = 0;
#define CHECK(test) do { ++checks; if (!(test)) { \
  std::fprintf(stderr, "FAILED line %d: %s\n", __LINE__, #test); std::exit(1); } } while (0)

static ControlCommand parse(const char *text) {
  ControlCommand command;
  const char *error = nullptr;
  CHECK(parseControlCommand(text, command, error));
  return command;
}
static void apply(ControlState &state, const char *text) {
  CHECK(applyControlCommand(state, parse(text), true).ok);
}
static void invalid(const char *text) {
  ControlCommand command;
  const char *error = nullptr;
  CHECK(!parseControlCommand(text, command, error));
  CHECK(error && *error);
}

static void testControlProtocol() {
  static_assert(runtime_resources::BLE_CONNECTIONS == 1, "One BLE controller");
  static_assert(runtime_resources::CLASSIC_CONNECTIONS == 1, "One music source");
  static_assert(runtime_resources::BLE_REPLY_DEPTH >= 3, "A status reply has three lines");
  static_assert(runtime_resources::WEB_REPLY_DEPTH == 1, "HTTP command handler is serialized");
  static_assert(runtime_resources::HTTP_CLIENT_SOCKETS >= 2, "HTTP socket capacity");
  static_assert(runtime_resources::HTTP_STACK_BYTES >= 4096, "HTTP stack capacity");
  static_assert(runtime_resources::NETWORK_STACK_BYTES >= 4096, "Wi-Fi stack capacity");
  static_assert(runtime_resources::LOOP_STACK_BYTES >= 6144, "Loop stack capacity");

  ControlState state;
  CHECK(state.lightsOn && state.brightness == 192 && state.volume == 55 &&
        state.source == LightingSource::Automatic && !state.mono);
  apply(state, "lights off");
  apply(state, "color deep-pink");
  CHECK(!state.lightsOn && state.mode == MODE_STATIC && state.color == 0xFF1493);
  apply(state, "effect spectrum");
  CHECK(!state.lightsOn && state.mode == MODE_AUDIO_SPECTRUM);
  apply(state, "lights on");
  CHECK(state.lightsOn && state.mode == MODE_AUDIO_SPECTRUM);
  apply(state, "  LiGhTs\tToGgLe \r\n");
  CHECK(!state.lightsOn);

  for (int value = 0; value <= 255; ++value) {
    apply(state, ("brightness " + std::to_string(value)).c_str());
    CHECK(state.brightness == value);
  }
  apply(state, "brightness up"); CHECK(state.brightness == 255);
  apply(state, "brightness 0"); apply(state, "brightness down"); CHECK(state.brightness == 0);

  for (size_t i = 0; i < NAMED_COLOR_COUNT; ++i) {
    apply(state, (std::string("color ") + NAMED_COLORS[i].name).c_str());
    CHECK(state.color == NAMED_COLORS[i].rgb && state.mode == MODE_STATIC);
  }
  apply(state, "color #00aAcC"); CHECK(state.color == 0x00AACC);

  for (size_t i = 0; i < NAMED_EFFECT_COUNT; ++i) {
    apply(state, (std::string("effect ") + NAMED_EFFECTS[i].name).c_str());
    CHECK(state.mode == NAMED_EFFECTS[i].mode);
    CHECK(std::string(effectName(state.mode)) == NAMED_EFFECTS[i].name);
  }

  for (int value = 0; value <= 127; ++value) {
    apply(state, ("volume " + std::to_string(value)).c_str());
    CHECK(state.volume == value);
  }
  apply(state, "volume up"); CHECK(state.volume == 127);
  apply(state, "volume 55"); apply(state, "mute on");
  CHECK(state.muted && state.volume == 55);
  apply(state, "volume up"); CHECK(state.muted && state.volume == 60);
  apply(state, "mute off"); CHECK(!state.muted && state.volume == 60);
  apply(state, "mute toggle"); CHECK(state.muted);
  apply(state, "downmix stereo"); CHECK(!state.mono);
  apply(state, "downmix mono"); CHECK(state.mono);
  apply(state, "sensitivity 1.25"); CHECK(std::fabs(state.sensitivity - 1.25f) < 0.0001f);
  apply(state, "source bluetooth"); CHECK(state.source == LightingSource::Bluetooth);
  apply(state, "source microphone"); CHECK(state.source == LightingSource::Microphone);
  apply(state, "source mic"); CHECK(state.source == LightingSource::Microphone);
  apply(state, "source auto"); CHECK(state.source == LightingSource::Automatic);
  apply(state, "source automatic"); CHECK(state.source == LightingSource::Automatic);
  CHECK(std::string(sourceName(LightingSource::Microphone)) == "microphone");
  CHECK(isValidLightingSource(2) && !isValidLightingSource(3));
  apply(state, "source bluetooth");
  apply(state, "settings reset");
  CHECK(state.lightsOn && state.brightness == 192 && state.mode == MODE_RAINBOW &&
        state.volume == 55 && !state.muted && !state.mono &&
        state.source == LightingSource::Automatic);
  for (size_t i = 0; i < CONTROL_HELP_COUNT; ++i) CHECK(std::strlen(CONTROL_HELP_LINES[i]) < 256);

  for (const char *bad : {"", "N", "lights", "lights yes", "brightness -1",
       "brightness 256", "volume 128", "sensitivity nan", "sensitivity 0",
       "sensitivity 3.01", "color #FFFFFG", "effect nonexistent",
       "source speaker", "source", "pc power", "lights on\nsettings reset"}) invalid(bad);
  invalid(nullptr);

  // BLE line framing
  CommandLineBuffer line;
  std::vector<std::string> lines;
  int overflow = 0;
  auto receive = [&](const char *value) {
    if (value) lines.emplace_back(value); else ++overflow;
  };
  line.feed("bright", 6, receive); CHECK(lines.empty());
  line.feed("ness 192\n", 9, receive);
  CHECK(lines.size() == 1 && lines[0] == "brightness 192");
  std::string tooLong(120, 'x'); tooLong += "\nstatus\n";
  line.feed(tooLong.data(), tooLong.size(), receive);
  CHECK(overflow == 1 && lines.back() == "status");

  // IR bindings (now running on LED Node)
  CHECK(IR_BINDING_COUNT == 41);
  for (size_t i = 0; i < IR_BINDING_COUNT; ++i) {
    ControlCommand ir;
    CHECK(parseIrControl(IR_BINDINGS[i].code, false, ir));
    CHECK(applyControlCommand(state, ir, false).ok);
    CHECK(parseIrControl(IR_BINDINGS[i].code, true, ir) ==
          (IR_BINDINGS[i].code == 0x5C || IR_BINDINGS[i].code == 0x5D));
  }

  // Bluetooth PCM freshness
  CHECK(hasFreshBluetoothAudio(1000, 1, 701));
  CHECK(!hasFreshBluetoothAudio(1000, 1, 700));
  CHECK(!hasFreshBluetoothAudio(1000, 0, 990));
  CHECK(hasFreshBluetoothAudio(0x10U, 1, 0xFFFFFFF0U));

  // Wi-Fi credential validation
  const char *error = nullptr;
  CHECK(validWifiCredentials("home", "12345678", false, error));
  CHECK(!validWifiCredentials("", "12345678", false, error));
  CHECK(validWifiCredentials("home", "", true, error));
  CHECK(!validWifiCredentials("home", "short", false, error));
}

static void testNodeProtocol() {
  using namespace node_protocol;

  static_assert(PROTOCOL_VERSION == 2, "protocol v2");
  CHECK(isAudioEffectMode(MODE_AUDIO_SPARKLE));
  CHECK(isAudioEffectMode(MODE_AUDIO_SPECTRUM));
  CHECK(!isAudioEffectMode(MODE_STATIC));
  CHECK(!isAudioEffectMode(MODE_FADE_7));

  CHECK(encodeSensitivity(1.25f) == 125U);
  CHECK(std::fabs(decodeSensitivity(125U) - 1.25f) < 0.001f);
  CHECK(encodeSensitivity(0.0f) == 10U);
  CHECK(encodeSensitivity(9.0f) == 300U);
  CHECK(encodeUnit(-1.0f) == 0 && encodeUnit(0.5f) == 128 && encodeUnit(2.0f) == 255);
  CHECK(saturate16(70000U) == 0xFFFFU && saturate16(1234U) == 1234U);

  // ControlState <-> LightState, including per-field sync flags.
  ControlState controls;
  controls.lightsOn = false;
  controls.brightness = 77;
  controls.mode = MODE_AUDIO_WAVE;
  controls.color = 0x123456;
  controls.sensitivity = 1.6f;
  controls.source = LightingSource::Microphone;
  LightState light = lightStateFrom(controls);
  CHECK(!light.lightsOn && light.brightness == 77 && light.mode == MODE_AUDIO_WAVE &&
        light.color == 0x123456 && light.sensitivityX100 == 160 &&
        light.source == static_cast<uint8_t>(LightingSource::Microphone));
  ControlState target;
  applyLightState(target, light, SYNC_FLAG_BRIGHTNESS | SYNC_FLAG_SOURCE);
  CHECK(target.lightsOn && target.brightness == 77 && target.mode == MODE_RAINBOW &&
        target.source == LightingSource::Microphone);
  applyLightState(target, light);
  CHECK(!target.lightsOn && target.mode == MODE_AUDIO_WAVE && target.color == 0x123456 &&
        std::fabs(target.sensitivity - 1.6f) < 0.001f);

  uint8_t buf[MAX_PACKET_BYTES];
  PacketHeader hdr;

  // Beacon round-trip and channel validation
  BeaconPayload beaconIn;
  beaconIn.channel = 11;
  beaconIn.uptimeSec = 4321;
  size_t len = encodeBeacon(buf, sizeof(buf), 42, beaconIn);
  CHECK(len == HEADER_BYTES + 5);
  CHECK(decodeHeader(buf, len, hdr));
  CHECK(hdr.type == PacketType::Beacon && hdr.nodeType == NodeType::Controller &&
        hdr.sequence == 42);
  BeaconPayload beaconOut;
  CHECK(decodeBeacon(buf, len, beaconOut));
  CHECK(beaconOut.channel == 11 && beaconOut.uptimeSec == 4321);
  beaconIn.channel = 14;
  len = encodeBeacon(buf, sizeof(buf), 43, beaconIn);
  CHECK(!decodeBeacon(buf, len, beaconOut)); // channels 1..13 only

  // NodeAnnounce round-trip with telemetry and the local-changes flag
  NodeAnnouncePayload annIn;
  const uint8_t mac[6] = {0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x33};
  std::memcpy(annIn.nodeId, mac, 6);
  annIn.state = light;
  annIn.channel = 6;
  annIn.activeAudio = ActiveAudio::Microphone;
  annIn.micStatus = MicStatus::Ok;
  annIn.level = 200;
  annIn.bass = 10;
  annIn.mid = 20;
  annIn.treble = 30;
  annIn.uptimeSec = 98765;
  len = encodeNodeAnnounce(buf, sizeof(buf), NodeType::LedMatrix,
                           ANNOUNCE_FLAG_LOCAL_CHANGES, 7, annIn);
  CHECK(len == HEADER_BYTES + 26 && len <= MAX_PACKET_BYTES);
  CHECK(decodeHeader(buf, len, hdr) && (hdr.flags & ANNOUNCE_FLAG_LOCAL_CHANGES));
  NodeAnnouncePayload annOut;
  CHECK(decodeNodeAnnounce(buf, len, annOut));
  CHECK(std::memcmp(annOut.nodeId, mac, 6) == 0);
  CHECK(annOut.state.mode == MODE_AUDIO_WAVE && annOut.state.color == 0x123456 &&
        annOut.state.source == static_cast<uint8_t>(LightingSource::Microphone));
  CHECK(annOut.channel == 6 && annOut.activeAudio == ActiveAudio::Microphone &&
        annOut.micStatus == MicStatus::Ok && annOut.level == 200 && annOut.bass == 10 &&
        annOut.mid == 20 && annOut.treble == 30 && annOut.uptimeSec == 98765);

  // LedCommand round-trip with calibrate flag
  LedCommandPayload cmdIn;
  cmdIn.state = lightStateFrom(ControlState());
  cmdIn.state.mode = MODE_COLOR_BLEND;
  cmdIn.state.color = 0xFF1493;
  cmdIn.commandFlags = COMMAND_FLAG_CALIBRATE;
  len = encodeLedCommand(buf, sizeof(buf), 101, cmdIn);
  CHECK(len == HEADER_BYTES + 10);
  LedCommandPayload cmdOut;
  CHECK(decodeLedCommand(buf, len, cmdOut));
  CHECK(cmdOut.state.mode == MODE_COLOR_BLEND && cmdOut.state.color == 0xFF1493 &&
        cmdOut.state.source == static_cast<uint8_t>(LightingSource::Automatic) &&
        cmdOut.commandFlags == COMMAND_FLAG_CALIBRATE);

  // AudioFeatures round-trip (Bluetooth PCM band energy, 40 Hz)
  AudioFeaturesPayload featIn;
  featIn.featureFlags = FEATURE_FLAG_ACTIVE;
  featIn.average = 1200;
  featIn.peak = 32000;
  featIn.bass = 900;
  featIn.mid = 400;
  featIn.treble = 150;
  featIn.sequence = 0xA1B2C3D4U;
  len = encodeAudioFeatures(buf, sizeof(buf), 500, featIn);
  CHECK(len == HEADER_BYTES + 15);
  AudioFeaturesPayload featOut;
  CHECK(decodeAudioFeatures(buf, len, featOut));
  CHECK(featOut.featureFlags == FEATURE_FLAG_ACTIVE && featOut.average == 1200 &&
        featOut.peak == 32000 && featOut.bass == 900 && featOut.mid == 400 &&
        featOut.treble == 150 && featOut.sequence == 0xA1B2C3D4U);

  // LedStateSync round-trip (IR remote -> Controller)
  LedStateSyncPayload syncIn;
  syncIn.state = light;
  syncIn.syncFlags = SYNC_FLAG_MODE | SYNC_FLAG_SOURCE;
  len = encodeLedStateSync(buf, sizeof(buf), 99, syncIn);
  LedStateSyncPayload syncOut;
  CHECK(decodeLedStateSync(buf, len, syncOut));
  CHECK(syncOut.state.mode == MODE_AUDIO_WAVE &&
        syncOut.syncFlags == (SYNC_FLAG_MODE | SYNC_FLAG_SOURCE));

  // Ack round-trip
  AckPayload ackIn;
  ackIn.ackedSequence = 101;
  ackIn.ackedType = PacketType::LedCommand;
  len = encodeAck(buf, sizeof(buf), NodeType::LedMatrix, 12, ackIn);
  AckPayload ackOut;
  CHECK(decodeAck(buf, len, ackOut));
  CHECK(ackOut.ackedSequence == 101 && ackOut.ackedType == PacketType::LedCommand &&
        ackOut.status == 0);

  // Wrong packet type is rejected by every typed decoder.
  CHECK(!decodeBeacon(buf, len, beaconOut));
  CHECK(!decodeLedCommand(buf, len, cmdOut));

  // Reject corrupt magic, version, truncation, invalid mode/source/sensitivity
  buf[0] = 'X';
  CHECK(!decodeAck(buf, len, ackOut));
  len = encodeLedCommand(buf, sizeof(buf), 102, cmdIn);
  buf[4] = 1; // protocol v1 packets are rejected
  CHECK(!decodeLedCommand(buf, len, cmdOut));
  len = encodeLedCommand(buf, sizeof(buf), 102, cmdIn);
  CHECK(!decodeLedCommand(buf, len - 1, cmdOut));
  buf[HEADER_BYTES + 2] = 99; // invalid LightMode
  CHECK(!decodeLedCommand(buf, len, cmdOut));
  len = encodeLedCommand(buf, sizeof(buf), 103, cmdIn);
  buf[HEADER_BYTES + 8] = 3; // invalid source
  CHECK(!decodeLedCommand(buf, len, cmdOut));
  len = encodeLedCommand(buf, sizeof(buf), 104, cmdIn);
  buf[HEADER_BYTES + 6] = 5; buf[HEADER_BYTES + 7] = 0; // sensitivity 0.05
  CHECK(!decodeLedCommand(buf, len, cmdOut));
  CHECK(!decodeHeader(buf, MAX_PACKET_BYTES + 1, hdr));
  CHECK(std::string(activeAudioName(ActiveAudio::Bluetooth)) == "bluetooth");
  CHECK(std::string(micStatusName(MicStatus::Silent)) == "silent");
  CHECK(std::string(micStatusName(MicStatus::Absent)) == "not-connected");

  // "No microphone connected" survives the announce round trip; 4 is invalid.
  annIn.micStatus = MicStatus::Absent;
  len = encodeNodeAnnounce(buf, sizeof(buf), NodeType::LedMatrix, 0, 8, annIn);
  CHECK(decodeNodeAnnounce(buf, len, annOut) && annOut.micStatus == MicStatus::Absent);
  buf[HEADER_BYTES + 17] = 4;
  CHECK(!decodeNodeAnnounce(buf, len, annOut));

  // UDP link timing: several announces fit in the offline window, the
  // controller is only forgotten after several missed beacons, and a command
  // is retried for longer than one router power-save interval (~300 ms).
  static_assert(ANNOUNCE_INTERVAL_MS * 4 <= NODE_OFFLINE_TIMEOUT_MS, "announces per window");
  static_assert(BEACON_INTERVAL_MS * 3 <= CONTROLLER_LOST_TIMEOUT_MS, "beacons per window");
  static_assert(COMMAND_RETRY_INTERVAL_MS * COMMAND_MAX_RETRIES >= 2000, "command retry span");
  static_assert(FEATURES_INTERVAL_MS * 4 <= FEATURES_TIMEOUT_MS, "features per timeout");
}

static void testAudioAnalysis() {
  using node_protocol::ActiveAudio;

  // Source selection truth table
  CHECK(resolveActiveAudio(LightingSource::Bluetooth, true, true) == ActiveAudio::Bluetooth);
  CHECK(resolveActiveAudio(LightingSource::Bluetooth, false, true) == ActiveAudio::None);
  CHECK(resolveActiveAudio(LightingSource::Microphone, true, true) == ActiveAudio::Microphone);
  CHECK(resolveActiveAudio(LightingSource::Microphone, true, false) == ActiveAudio::None);
  CHECK(resolveActiveAudio(LightingSource::Automatic, true, true) == ActiveAudio::Bluetooth);
  CHECK(resolveActiveAudio(LightingSource::Automatic, false, true) == ActiveAudio::Microphone);
  CHECK(resolveActiveAudio(LightingSource::Automatic, false, false) == ActiveAudio::None);

  // Freshness, including millis() wraparound
  CHECK(hasFreshBluetoothAudio(1000, 1, 701));
  CHECK(!hasFreshBluetoothAudio(1000, 1, 700));
  CHECK(!hasFreshBluetoothAudio(1000, 0, 990));
  CHECK(hasFreshBluetoothAudio(0x10U, 1, 0xFFFFFFF0U));
  CHECK(isFreshAudio(1000, 5, 650, 400) && !isFreshAudio(1000, 5, 600, 400));

  // DC blocker removes a large microphone offset
  std::vector<int32_t> samples(4096);
  DcBlocker dc;
  for (int block = 0; block < 4; ++block) {
    for (size_t i = 0; i < samples.size(); ++i)
      samples[i] = 50000 + static_cast<int32_t>(2000.0 * std::sin(i * 0.3));
    dc.process(samples.data(), samples.size());
  }
  long long sum = 0;
  for (int32_t value : samples) sum += value;
  CHECK(std::llabs(sum / static_cast<long long>(samples.size())) < 200);

  // Band analyzer: low tones land in bass, fast tones in treble
  BandAnalyzer analyzer;
  std::vector<int32_t> tone(512);
  for (size_t i = 0; i < tone.size(); ++i)
    tone[i] = static_cast<int32_t>(8000.0 * std::sin(i * 2.0 * 3.14159265 * 60.0 / 22050.0));
  analyzer.analyze(tone.data(), tone.size(), 1, 0);
  RawAudioLevels low = analyzer.analyze(tone.data(), tone.size(), 2, 10);
  for (size_t i = 0; i < tone.size(); ++i) tone[i] = (i & 1U) ? 8000 : -8000;
  analyzer.reset();
  RawAudioLevels high = analyzer.analyze(tone.data(), tone.size(), 3, 20);
  CHECK(low.bass > low.treble && high.treble > high.bass);
  CHECK(low.sequence == 2 && low.timestampMs == 10 && high.peak == 8000);

  // Meter: loud Bluetooth music lights up and produces beats; silence resets.
  AudioMeter meter;
  RawAudioLevels raw;
  bool sawBeat = false;
  for (uint32_t frame = 1; frame <= 120; ++frame) {
    const bool kick = (frame % 15U) == 0;
    raw.average = kick ? 9000 : 2500;
    raw.bass = kick ? 7000 : 1500;
    raw.mid = 800;
    raw.treble = 400;
    raw.sequence = frame;
    meter.update(raw, 1.0f, false, frame * 30U);
    if (meter.levels().beat > 0.9f) sawBeat = true;
  }
  CHECK(meter.levels().active && meter.levels().overall > 0.2f && sawBeat);
  CHECK(meter.levels().bass > meter.levels().treble);
  meter.update(RawAudioLevels(), 1.0f, false, 5000);
  CHECK(!meter.levels().active && meter.levels().overall == 0.0f);

  // Microphone: constant room hiss is learned as the noise floor and goes dark,
  // while a loud sound above it still lights the matrix.
  meter.reset();
  for (uint32_t frame = 1; frame <= 600; ++frame) {
    raw.average = 3000 + (frame % 3U) * 20U;
    raw.bass = 1000; raw.mid = 1000; raw.treble = 1000;
    raw.sequence = frame;
    meter.update(raw, 1.0f, true, frame * 30U);
  }
  CHECK(meter.noiseFloor() > 2000.0f);
  CHECK(meter.levels().overall < 0.05f);
  raw.average = 40000; raw.bass = 30000; raw.sequence = 601;
  meter.update(raw, 1.0f, true, 601U * 30U);
  CHECK(meter.levels().overall > 0.3f);
}

static bool hasAnyLitPixel(const uint8_t *rgb) {
  for (size_t i = 0; i < node_protocol::FRAME_RGB_BYTES; ++i) {
    if (rgb[i] != 0) return true;
  }
  return false;
}

static void testAudioEffectRenderer() {
  AudioEffectRenderer renderer;
  renderer.seed(12345U);

  DisplayAudioLevels activeAudio;
  activeAudio.overall = 0.85f;
  activeAudio.bass = 0.90f;
  activeAudio.mid = 0.70f;
  activeAudio.treble = 0.60f;
  activeAudio.beat = 0.85f;
  activeAudio.active = true;

  const uint8_t audioModes[] = {
      MODE_AUDIO_SPARKLE, MODE_AUDIO_PULSE, MODE_AUDIO_WAVE, MODE_AUDIO_SPECTRUM};
  for (uint8_t mode : audioModes) {
    CHECK(renderer.render(mode, activeAudio));
    CHECK(hasAnyLitPixel(renderer.rgb()));
  }

  // No active input (music stopped, mic silent) clears the frame.
  DisplayAudioLevels silentAudio = {};
  CHECK(!renderer.render(MODE_AUDIO_SPECTRUM, silentAudio));
  CHECK(!hasAnyLitPixel(renderer.rgb()));

  // Non-audio modes are drawn by the LED node's own animations.
  CHECK(!renderer.render(MODE_RAINBOW, activeAudio));
  CHECK(!hasAnyLitPixel(renderer.rgb()));
}

int main() {
  testControlProtocol();
  testNodeProtocol();
  testAudioAnalysis();
  testAudioEffectRenderer();
  std::printf("PASS: %d native checks (controls, sources, IR bindings, UDP protocol v2, "
              "audio analysis/meter, LED-node effect renderer)\n", checks);
  return 0;
}
