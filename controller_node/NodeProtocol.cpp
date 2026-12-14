#include "NodeProtocol.h"
#include <string.h>

namespace node_protocol {
namespace {

constexpr uint8_t MAGIC[4] = {'P', 'C', 'T', 'N'};

constexpr size_t LIGHT_STATE_BYTES = 9;
constexpr size_t BEACON_PAYLOAD_BYTES = 5;
constexpr size_t ANNOUNCE_PAYLOAD_BYTES = 6 + LIGHT_STATE_BYTES + 3 + 4 + 4;
constexpr size_t COMMAND_PAYLOAD_BYTES = LIGHT_STATE_BYTES + 1;
constexpr size_t FEATURES_PAYLOAD_BYTES = 1 + 10 + 4;
constexpr size_t STATE_SYNC_PAYLOAD_BYTES = LIGHT_STATE_BYTES + 1;
constexpr size_t ACK_PAYLOAD_BYTES = 4;

static_assert(HEADER_BYTES + ANNOUNCE_PAYLOAD_BYTES <= MAX_PACKET_BYTES,
              "announce must fit the link buffer");

void putU16(uint8_t *dst, uint16_t value) {
  dst[0] = static_cast<uint8_t>(value & 0xFFU);
  dst[1] = static_cast<uint8_t>((value >> 8) & 0xFFU);
}

void putU24(uint8_t *dst, uint32_t value) {
  dst[0] = static_cast<uint8_t>((value >> 16) & 0xFFU);
  dst[1] = static_cast<uint8_t>((value >> 8) & 0xFFU);
  dst[2] = static_cast<uint8_t>(value & 0xFFU);
}

void putU32(uint8_t *dst, uint32_t value) {
  dst[0] = static_cast<uint8_t>(value & 0xFFU);
  dst[1] = static_cast<uint8_t>((value >> 8) & 0xFFU);
  dst[2] = static_cast<uint8_t>((value >> 16) & 0xFFU);
  dst[3] = static_cast<uint8_t>((value >> 24) & 0xFFU);
}

uint16_t getU16(const uint8_t *src) {
  return static_cast<uint16_t>(src[0] | (src[1] << 8));
}

uint32_t getU24(const uint8_t *src) {
  return (static_cast<uint32_t>(src[0]) << 16) |
         (static_cast<uint32_t>(src[1]) << 8) |
         static_cast<uint32_t>(src[2]);
}

uint32_t getU32(const uint8_t *src) {
  return static_cast<uint32_t>(src[0]) |
         (static_cast<uint32_t>(src[1]) << 8) |
         (static_cast<uint32_t>(src[2]) << 16) |
         (static_cast<uint32_t>(src[3]) << 24);
}

void writeHeader(uint8_t *out, PacketType type, NodeType nodeType,
                 uint8_t flags, uint16_t sequence, uint16_t payloadLength) {
  memcpy(out, MAGIC, sizeof(MAGIC));
  out[4] = PROTOCOL_VERSION;
  out[5] = static_cast<uint8_t>(type);
  out[6] = static_cast<uint8_t>(nodeType);
  out[7] = flags;
  putU16(out + 8, sequence);
  putU16(out + 10, payloadLength);
}

bool validMode(uint8_t mode) {
  switch (mode) {
    case MODE_STATIC:
    case MODE_RAINBOW:
    case MODE_BLINK:
    case MODE_COLOR_BLEND:
    case MODE_FADE_3:
    case MODE_FADE_7:
    case MODE_AUDIO_SPARKLE:
    case MODE_AUDIO_PULSE:
    case MODE_AUDIO_WAVE:
    case MODE_AUDIO_SPECTRUM:
      return true;
    default:
      return false;
  }
}

void putLightState(uint8_t *p, const LightState &state) {
  p[0] = state.lightsOn ? 1U : 0U;
  p[1] = state.brightness;
  p[2] = state.mode;
  putU24(p + 3, state.color);
  putU16(p + 6, state.sensitivityX100);
  p[8] = state.source;
}

bool getLightState(const uint8_t *p, LightState &state) {
  if (p[0] > 1U || !validMode(p[2]) || !isValidLightingSource(p[8])) return false;
  const uint16_t sensitivity = getU16(p + 6);
  if (sensitivity < 10U || sensitivity > 300U) return false;
  state.lightsOn = p[0] != 0U;
  state.brightness = p[1];
  state.mode = p[2];
  state.color = getU24(p + 3);
  state.sensitivityX100 = sensitivity;
  state.source = p[8];
  return true;
}

const uint8_t *payloadOf(const uint8_t *buffer, size_t length,
                         PacketType expectedType, size_t expectedPayload,
                         PacketHeader *headerOut = nullptr) {
  PacketHeader header;
  if (!decodeHeader(buffer, length, header)) return nullptr;
  if (header.type != expectedType || header.payloadLength != expectedPayload)
    return nullptr;
  if (headerOut) *headerOut = header;
  return buffer + HEADER_BYTES;
}

} // namespace

LightState lightStateFrom(const ControlState &controls) {
  LightState state;
  state.lightsOn = controls.lightsOn;
  state.brightness = controls.brightness;
  state.mode = controls.mode;
  state.color = controls.color & 0xFFFFFFU;
  state.sensitivityX100 = encodeSensitivity(controls.sensitivity);
  state.source = static_cast<uint8_t>(controls.source);
  return state;
}

void applyLightState(ControlState &controls, const LightState &state,
                     uint8_t syncFlags) {
  if (syncFlags & SYNC_FLAG_POWER) controls.lightsOn = state.lightsOn;
  if (syncFlags & SYNC_FLAG_BRIGHTNESS) controls.brightness = state.brightness;
  if ((syncFlags & SYNC_FLAG_MODE) && validMode(state.mode)) controls.mode = state.mode;
  if (syncFlags & SYNC_FLAG_COLOR) controls.color = state.color & 0xFFFFFFU;
  if (syncFlags & SYNC_FLAG_SENSITIVITY)
    controls.sensitivity = decodeSensitivity(state.sensitivityX100);
  if ((syncFlags & SYNC_FLAG_SOURCE) && isValidLightingSource(state.source))
    controls.source = static_cast<LightingSource>(state.source);
}

const char *activeAudioName(ActiveAudio audio) {
  switch (audio) {
    case ActiveAudio::None: return "none";
    case ActiveAudio::Bluetooth: return "bluetooth";
    case ActiveAudio::Microphone: return "microphone";
  }
  return "unknown";
}

const char *micStatusName(MicStatus status) {
  switch (status) {
    case MicStatus::NotStarted: return "not-started";
    case MicStatus::Ok: return "ok";
    case MicStatus::Silent: return "silent";
    case MicStatus::Absent: return "not-connected";
  }
  return "unknown";
}

bool decodeHeader(const uint8_t *buffer, size_t length, PacketHeader &header) {
  if (!buffer || length < HEADER_BYTES || length > MAX_PACKET_BYTES) return false;
  if (memcmp(buffer, MAGIC, sizeof(MAGIC)) != 0) return false;
  if (buffer[4] != PROTOCOL_VERSION) return false;
  const uint16_t payloadLength = getU16(buffer + 10);
  if (HEADER_BYTES + payloadLength != length) return false;

  header.version = buffer[4];
  header.type = static_cast<PacketType>(buffer[5]);
  header.nodeType = static_cast<NodeType>(buffer[6]);
  header.flags = buffer[7];
  header.sequence = getU16(buffer + 8);
  header.payloadLength = payloadLength;
  return true;
}

size_t encodeBeacon(uint8_t *out, size_t capacity, uint16_t sequence,
                    const BeaconPayload &payload) {
  const size_t total = HEADER_BYTES + BEACON_PAYLOAD_BYTES;
  if (!out || capacity < total) return 0;
  writeHeader(out, PacketType::Beacon, NodeType::Controller, 0, sequence,
              BEACON_PAYLOAD_BYTES);
  uint8_t *p = out + HEADER_BYTES;
  p[0] = payload.channel;
  putU32(p + 1, payload.uptimeSec);
  return total;
}

bool decodeBeacon(const uint8_t *buffer, size_t length, BeaconPayload &payload) {
  const uint8_t *p = payloadOf(buffer, length, PacketType::Beacon, BEACON_PAYLOAD_BYTES);
  if (!p || p[0] < MIN_CHANNEL || p[0] > MAX_CHANNEL) return false;
  payload.channel = p[0];
  payload.uptimeSec = getU32(p + 1);
  return true;
}

size_t encodeNodeAnnounce(uint8_t *out, size_t capacity, NodeType nodeType,
                          uint8_t announceFlags, uint16_t sequence,
                          const NodeAnnouncePayload &payload) {
  const size_t total = HEADER_BYTES + ANNOUNCE_PAYLOAD_BYTES;
  if (!out || capacity < total) return 0;
  writeHeader(out, PacketType::NodeAnnounce, nodeType, announceFlags, sequence,
              ANNOUNCE_PAYLOAD_BYTES);
  uint8_t *p = out + HEADER_BYTES;
  memcpy(p, payload.nodeId, 6);
  putLightState(p + 6, payload.state);
  p[15] = payload.channel;
  p[16] = static_cast<uint8_t>(payload.activeAudio);
  p[17] = static_cast<uint8_t>(payload.micStatus);
  p[18] = payload.level;
  p[19] = payload.bass;
  p[20] = payload.mid;
  p[21] = payload.treble;
  putU32(p + 22, payload.uptimeSec);
  return total;
}

bool decodeNodeAnnounce(const uint8_t *buffer, size_t length,
                        NodeAnnouncePayload &payload) {
  const uint8_t *p = payloadOf(buffer, length, PacketType::NodeAnnounce,
                               ANNOUNCE_PAYLOAD_BYTES);
  if (!p || p[16] > 2U || p[17] > 3U) return false;
  NodeAnnouncePayload decoded;
  if (!getLightState(p + 6, decoded.state)) return false;
  memcpy(decoded.nodeId, p, 6);
  decoded.channel = p[15];
  decoded.activeAudio = static_cast<ActiveAudio>(p[16]);
  decoded.micStatus = static_cast<MicStatus>(p[17]);
  decoded.level = p[18];
  decoded.bass = p[19];
  decoded.mid = p[20];
  decoded.treble = p[21];
  decoded.uptimeSec = getU32(p + 22);
  payload = decoded;
  return true;
}

size_t encodeLedCommand(uint8_t *out, size_t capacity, uint16_t sequence,
                        const LedCommandPayload &payload) {
  const size_t total = HEADER_BYTES + COMMAND_PAYLOAD_BYTES;
  if (!out || capacity < total) return 0;
  writeHeader(out, PacketType::LedCommand, NodeType::Controller, 0, sequence,
              COMMAND_PAYLOAD_BYTES);
  uint8_t *p = out + HEADER_BYTES;
  putLightState(p, payload.state);
  p[9] = payload.commandFlags;
  return total;
}

bool decodeLedCommand(const uint8_t *buffer, size_t length,
                      LedCommandPayload &payload) {
  const uint8_t *p = payloadOf(buffer, length, PacketType::LedCommand,
                               COMMAND_PAYLOAD_BYTES);
  if (!p) return false;
  LedCommandPayload decoded;
  if (!getLightState(p, decoded.state)) return false;
  decoded.commandFlags = p[9];
  payload = decoded;
  return true;
}

size_t encodeAudioFeatures(uint8_t *out, size_t capacity, uint16_t sequence,
                           const AudioFeaturesPayload &payload) {
  const size_t total = HEADER_BYTES + FEATURES_PAYLOAD_BYTES;
  if (!out || capacity < total) return 0;
  writeHeader(out, PacketType::AudioFeatures, NodeType::Controller, 0, sequence,
              FEATURES_PAYLOAD_BYTES);
  uint8_t *p = out + HEADER_BYTES;
  p[0] = payload.featureFlags;
  putU16(p + 1, payload.average);
  putU16(p + 3, payload.peak);
  putU16(p + 5, payload.bass);
  putU16(p + 7, payload.mid);
  putU16(p + 9, payload.treble);
  putU32(p + 11, payload.sequence);
  return total;
}

bool decodeAudioFeatures(const uint8_t *buffer, size_t length,
                         AudioFeaturesPayload &payload) {
  const uint8_t *p = payloadOf(buffer, length, PacketType::AudioFeatures,
                               FEATURES_PAYLOAD_BYTES);
  if (!p) return false;
  payload.featureFlags = p[0];
  payload.average = getU16(p + 1);
  payload.peak = getU16(p + 3);
  payload.bass = getU16(p + 5);
  payload.mid = getU16(p + 7);
  payload.treble = getU16(p + 9);
  payload.sequence = getU32(p + 11);
  return true;
}

size_t encodeLedStateSync(uint8_t *out, size_t capacity, uint16_t sequence,
                          const LedStateSyncPayload &payload) {
  const size_t total = HEADER_BYTES + STATE_SYNC_PAYLOAD_BYTES;
  if (!out || capacity < total) return 0;
  writeHeader(out, PacketType::LedStateSync, NodeType::LedMatrix,
              payload.syncFlags, sequence, STATE_SYNC_PAYLOAD_BYTES);
  uint8_t *p = out + HEADER_BYTES;
  putLightState(p, payload.state);
  p[9] = payload.syncFlags;
  return total;
}

bool decodeLedStateSync(const uint8_t *buffer, size_t length,
                        LedStateSyncPayload &payload) {
  const uint8_t *p = payloadOf(buffer, length, PacketType::LedStateSync,
                               STATE_SYNC_PAYLOAD_BYTES);
  if (!p) return false;
  LedStateSyncPayload decoded;
  if (!getLightState(p, decoded.state)) return false;
  decoded.syncFlags = static_cast<uint8_t>(p[9] & SYNC_FLAG_ALL);
  payload = decoded;
  return true;
}

size_t encodeAck(uint8_t *out, size_t capacity, NodeType sender,
                 uint16_t sequence, const AckPayload &payload) {
  const size_t total = HEADER_BYTES + ACK_PAYLOAD_BYTES;
  if (!out || capacity < total) return 0;
  writeHeader(out, PacketType::Ack, sender, 0, sequence, ACK_PAYLOAD_BYTES);
  uint8_t *p = out + HEADER_BYTES;
  putU16(p, payload.ackedSequence);
  p[2] = static_cast<uint8_t>(payload.ackedType);
  p[3] = payload.status;
  return total;
}

bool decodeAck(const uint8_t *buffer, size_t length, AckPayload &payload) {
  const uint8_t *p = payloadOf(buffer, length, PacketType::Ack, ACK_PAYLOAD_BYTES);
  if (!p) return false;
  payload.ackedSequence = getU16(p);
  payload.ackedType = static_cast<PacketType>(p[2]);
  payload.status = p[3];
  return true;
}

} // namespace node_protocol
