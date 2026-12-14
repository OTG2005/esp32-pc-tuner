#pragma once

// Portable UDP packet protocol shared by the Controller (main ESP32),
// the LED Node, future companion nodes (PC power / sensors) and the native
// C++ unit tests. Packets are transport-independent byte buffers.
#include "ControlProtocol.h"
#include <stddef.h>
#include <stdint.h>

namespace node_protocol {

constexpr uint8_t PROTOCOL_VERSION = 2;
constexpr uint8_t MATRIX_WIDTH = 8;
constexpr uint8_t MATRIX_HEIGHT = 8;
constexpr uint16_t PIXEL_COUNT = MATRIX_WIDTH * MATRIX_HEIGHT;
constexpr size_t FRAME_RGB_BYTES = PIXEL_COUNT * 3U;

constexpr size_t HEADER_BYTES = 12;
// Every packet is small; receivers drop anything larger than this.
constexpr size_t MAX_PACKET_BYTES = 64;

// Transport: UDP over the home router (both boards join the same 2.4 GHz
// Wi-Fi). ESP-NOW was tried and dropped: on hardware, ESP-NOW transmits from
// the controller (A2DP + BLE + Wi-Fi station) jammed its Wi-Fi transmit path
// within seconds, while ordinary router traffic stayed healthy. The router
// also buffers frames for the controller's power-saving radio, which
// ESP-NOW cannot do.
constexpr uint16_t UDP_PORT = 4210;

// Controller broadcast "I am here" (lets the LED node learn its IP).
constexpr uint32_t BEACON_INTERVAL_MS = 2000;
// LED node heartbeat + telemetry (broadcast until the controller is known).
constexpr uint32_t ANNOUNCE_INTERVAL_MS = 1000;
// Controller marks the LED node offline after this much silence.
constexpr uint32_t NODE_OFFLINE_TIMEOUT_MS = 5000;
// LED node forgets the controller's address after this much silence.
constexpr uint32_t CONTROLLER_LOST_TIMEOUT_MS = 7000;
// Bluetooth audio features: Controller -> LED node, about 33 per second.
constexpr uint32_t FEATURES_INTERVAL_MS = 30;
// Reliable commands / IR syncs: resent until acknowledged. Replies to the
// controller can wait up to one router DTIM interval (~100-300 ms).
constexpr uint32_t COMMAND_RETRY_INTERVAL_MS = 300;
constexpr uint8_t COMMAND_MAX_RETRIES = 10;
// Beacon channel field: informational (the router decides the channel).
constexpr uint8_t MIN_CHANNEL = 1;
constexpr uint8_t MAX_CHANNEL = 13;
// LED node treats Bluetooth features older than this as "music stopped".
constexpr uint32_t FEATURES_TIMEOUT_MS = 400;

enum class NodeType : uint8_t {
  Controller = 0,
  LedMatrix = 1,
  PcPower = 2,
  Sensor = 3
};

enum class PacketType : uint8_t {
  Beacon = 1,
  NodeAnnounce = 2,
  LedCommand = 3,
  AudioFeatures = 4,
  LedStateSync = 5,
  Ack = 6
};

// What actually drives the LED board's music effects right now.
enum class ActiveAudio : uint8_t { None = 0, Bluetooth = 1, Microphone = 2 };

enum class MicStatus : uint8_t {
  NotStarted = 0, // I2S driver failed or the node is still booting
  Ok = 1,         // samples are arriving and contain signal
  Silent = 2,     // samples arrive but are all zero: check wiring/L-R pin
  Absent = 3      // data line floats (random bits): no microphone connected
};

enum SyncFlags : uint8_t {
  SYNC_FLAG_NONE = 0,
  SYNC_FLAG_POWER = 1 << 0,
  SYNC_FLAG_BRIGHTNESS = 1 << 1,
  SYNC_FLAG_MODE = 1 << 2,
  SYNC_FLAG_COLOR = 1 << 3,
  SYNC_FLAG_SENSITIVITY = 1 << 4,
  SYNC_FLAG_SOURCE = 1 << 5,
  SYNC_FLAG_ALL = 0x3F
};

enum CommandFlags : uint8_t {
  COMMAND_FLAG_NONE = 0,
  COMMAND_FLAG_CALIBRATE = 1 << 0 // reset audio meters / effect history
};

enum AnnounceFlags : uint8_t {
  ANNOUNCE_FLAG_NONE = 0,
  // The LED node changed lights locally (IR) while the controller was away.
  ANNOUNCE_FLAG_LOCAL_CHANGES = 1 << 0
};

enum FeatureFlags : uint8_t {
  FEATURE_FLAG_NONE = 0,
  FEATURE_FLAG_ACTIVE = 1 << 0 // fresh Bluetooth PCM is playing
};

struct PacketHeader {
  uint8_t version = PROTOCOL_VERSION;
  PacketType type = PacketType::Beacon;
  NodeType nodeType = NodeType::Controller;
  uint8_t flags = 0;
  uint16_t sequence = 0;
  uint16_t payloadLength = 0;
};

// Lighting state exchanged in both directions (9 bytes on the wire).
struct LightState {
  bool lightsOn = true;
  uint8_t brightness = 192;
  uint8_t mode = MODE_RAINBOW;
  uint32_t color = 0xFFFFFF;
  uint16_t sensitivityX100 = 100;
  uint8_t source = static_cast<uint8_t>(LightingSource::Automatic);
};

struct BeaconPayload {
  uint8_t channel = 1;
  uint32_t uptimeSec = 0;
};

struct NodeAnnouncePayload {
  uint8_t nodeId[6] = {};
  LightState state = {};
  uint8_t channel = 0;
  ActiveAudio activeAudio = ActiveAudio::None;
  MicStatus micStatus = MicStatus::NotStarted;
  uint8_t level = 0;  // 0..255 smoothed meter values on the LED node
  uint8_t bass = 0;
  uint8_t mid = 0;
  uint8_t treble = 0;
  uint32_t uptimeSec = 0;
};

struct LedCommandPayload {
  LightState state = {};
  uint8_t commandFlags = COMMAND_FLAG_NONE;
};

// Raw Bluetooth PCM band energy measured on the Controller. The LED node runs
// the smoothing/beat meter, so Bluetooth and microphone share one pipeline.
struct AudioFeaturesPayload {
  uint8_t featureFlags = FEATURE_FLAG_NONE;
  uint16_t average = 0;
  uint16_t peak = 0;
  uint16_t bass = 0;
  uint16_t mid = 0;
  uint16_t treble = 0;
  uint32_t sequence = 0;
};

struct LedStateSyncPayload {
  LightState state = {};
  uint8_t syncFlags = SYNC_FLAG_NONE;
};

struct AckPayload {
  uint16_t ackedSequence = 0;
  PacketType ackedType = PacketType::LedCommand;
  uint8_t status = 0; // 0 = OK
};

inline bool isAudioEffectMode(uint8_t mode) {
  return mode >= MODE_AUDIO_SPARKLE && mode <= MODE_AUDIO_SPECTRUM;
}

inline uint16_t encodeSensitivity(float sensitivity) {
  if (!(sensitivity >= 0.1f)) sensitivity = 0.1f;
  if (sensitivity > 3.0f) sensitivity = 3.0f;
  return static_cast<uint16_t>(sensitivity * 100.0f + 0.5f);
}

inline float decodeSensitivity(uint16_t sensitivityX100) {
  if (sensitivityX100 < 10U) return 0.1f;
  if (sensitivityX100 > 300U) return 3.0f;
  return static_cast<float>(sensitivityX100) / 100.0f;
}

inline uint8_t encodeUnit(float value) {
  if (!(value > 0.0f)) return 0;
  if (value >= 1.0f) return 255;
  return static_cast<uint8_t>(value * 255.0f + 0.5f);
}

inline uint16_t saturate16(uint32_t value) {
  return value > 0xFFFFU ? 0xFFFFU : static_cast<uint16_t>(value);
}

// ControlState <-> LightState (audio/speaker fields stay on the Controller).
LightState lightStateFrom(const ControlState &controls);
void applyLightState(ControlState &controls, const LightState &state,
                     uint8_t syncFlags = SYNC_FLAG_ALL);

const char *activeAudioName(ActiveAudio audio);
const char *micStatusName(MicStatus status);

bool decodeHeader(const uint8_t *buffer, size_t length, PacketHeader &header);

size_t encodeBeacon(uint8_t *out, size_t capacity, uint16_t sequence,
                    const BeaconPayload &payload);
bool decodeBeacon(const uint8_t *buffer, size_t length, BeaconPayload &payload);

size_t encodeNodeAnnounce(uint8_t *out, size_t capacity, NodeType nodeType,
                          uint8_t announceFlags, uint16_t sequence,
                          const NodeAnnouncePayload &payload);
bool decodeNodeAnnounce(const uint8_t *buffer, size_t length,
                        NodeAnnouncePayload &payload);

size_t encodeLedCommand(uint8_t *out, size_t capacity, uint16_t sequence,
                        const LedCommandPayload &payload);
bool decodeLedCommand(const uint8_t *buffer, size_t length,
                      LedCommandPayload &payload);

size_t encodeAudioFeatures(uint8_t *out, size_t capacity, uint16_t sequence,
                           const AudioFeaturesPayload &payload);
bool decodeAudioFeatures(const uint8_t *buffer, size_t length,
                         AudioFeaturesPayload &payload);

size_t encodeLedStateSync(uint8_t *out, size_t capacity, uint16_t sequence,
                          const LedStateSyncPayload &payload);
bool decodeLedStateSync(const uint8_t *buffer, size_t length,
                        LedStateSyncPayload &payload);

size_t encodeAck(uint8_t *out, size_t capacity, NodeType sender,
                 uint16_t sequence, const AckPayload &payload);
bool decodeAck(const uint8_t *buffer, size_t length, AckPayload &payload);

} // namespace node_protocol
