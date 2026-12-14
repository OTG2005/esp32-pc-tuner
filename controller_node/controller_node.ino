/*
  OTL PC Tuner - Board 1: Main ESP32 (Controller, Wi-Fi, Bluetooth audio, web)

  Board: ESP32 DevKitC / WROOM-32, 38-pin (original ESP32: Bluetooth Classic).

  Responsibilities:
    - Bluetooth Classic A2DP sink -> I2S0 TX -> two MAX98357A amplifiers that
      share BCLK=26, LRC=25, DIN=22. Each amplifier's SD pin selects the left or
      right I2S slot, giving true stereo (see README "Stereo amplifier setup").
    - BLE Nordic UART Service ("OTL PC Tuner BLE") for phone/PC commands.
    - Wi-Fi: router connection, open setup hotspot, mDNS and the no-login web
      control page (http://pc-tuner.local).
    - UDP link to Board 2 (LED node) over the same router: discovery beacons,
      acknowledged lighting commands, and ~33 Hz Bluetooth audio features so
      the LED node can drive its music effects. If the LED node is unreachable,
      everything else keeps working and lighting changes are applied later.
    - Persists lighting/speaker settings in NVS.

  No LED matrix, IR receiver or microphone is attached to this board.
*/

#include <Arduino.h>

// AudioTools must be included before ESP32-A2DP 1.8.x.
#include "AudioTools.h"
#include "BluetoothA2DPSink.h"

#include "AudioAnalysis.h"
#include "BleControl.h"
#include "BluetoothResources.h"
#include "ControlBridge.h"
#include "ControlProtocol.h"
#include "NodeUdp.h"
#include "NodeProtocol.h"
#include "RuntimeResources.h"
#include "TunerWiFi.h"
#include "WebControl.h"

#include <Preferences.h>
#include <esp_wifi.h>
#include <atomic>
#include <stdarg.h>
#include <string.h>
#include <esp32/rom/ets_sys.h>

// ------------------------------- Hardware ---------------------------------

// Both MAX98357A boards are wired in parallel to these three pins.
constexpr int SPEAKER_I2S_PORT = 0;
constexpr int SPEAKER_BCLK_PIN = 26;
constexpr int SPEAKER_WS_PIN = 25;
constexpr int SPEAKER_DATA_PIN = 22;

constexpr char BLUETOOTH_NAME[] = "OTL PC Tuner";
constexpr char BLE_CONTROL_NAME[] = "OTL PC Tuner BLE";
constexpr char FIRMWARE_MARKER[] = "dual-esp32-udp-3";

// ------------------------------ Peripherals --------------------------------

I2SStream speakerOutput;
BluetoothA2DPSink a2dpSink(speakerOutput);

std::atomic<bool> bluetoothConnected{false};
std::atomic<bool> bluetoothPlaying{false};
std::atomic<bool> bluetoothTransportAvailable{false};
std::atomic<int> pendingRemoteVolume{-1};
QueueHandle_t transportQueue = nullptr;
bool speakerReady = false;
bool transportTaskReady = false;
bool firmwareReady = false;
size_t bleHelpLine = CONTROL_HELP_COUNT;

// ----------------------------- Control state -------------------------------

ControlState controls;
uint32_t controlRevision = 0;

// Settings survive reboots. Saving is debounced so a burst of commands causes
// one flash write (flash writes briefly pause both CPU cores).
struct StoredControls {
  uint8_t version;
  ControlState state;
};
constexpr uint8_t STORED_CONTROLS_VERSION = 2;
constexpr uint32_t SETTINGS_SAVE_DELAY_MS = 3000;

Preferences controlPrefs;
bool controlPrefsReady = false;
bool controlsDirty = false;
uint32_t controlsChangedMs = 0;

// --------------------------- Bluetooth audio meter --------------------------

// Keep this macro after the sketch's types: Arduino inserts generated function
// prototypes at the first function, including the function inside this macro.
SET_LOOP_TASK_STACK_SIZE(runtime_resources::LOOP_STACK_BYTES);

portMUX_TYPE audioMux = portMUX_INITIALIZER_UNLOCKED;
RawAudioLevels bluetoothLevels = {};

// ------------------------------ Board link ---------------------------------

// UDP over the home router (NodeProtocol.h explains why not ESP-NOW). The LED
// node announces itself every second; the controller answers at the address
// it heard. The router buffers frames for this board's power-saving radio.
struct LedNodeLink {
  bool online = false;
  bool haveTelemetry = false;
  uint32_t ip = 0; // network byte order; kept after an outage for retries
  char ipText[16] = {};
  uint32_t lastSeenMs = 0;
  node_protocol::NodeAnnouncePayload telemetry = {};
};

struct PendingLedCommand {
  bool active = false;
  uint16_t sequence = 0;
  uint8_t retriesLeft = 0;
  uint32_t lastSentMs = 0;
  node_protocol::LedCommandPayload payload = {};
};

LedNodeLink ledNode;
PendingLedCommand pendingLedCmd;
uint16_t linkTxSequence = 0;
uint32_t lastBeaconMs = 0;
uint32_t lastFeaturesMs = 0;
uint32_t lastFeatureSequence = 0;
bool featuresIdleSent = true;
uint16_t lastSyncSequence = 0;  // de-duplicates retried IR syncs
bool haveSyncSequence = false;
uint32_t linkPacketsReceived = 0;
uint32_t linkSendFailures = 0;

// ----------------------------- Settings (NVS) ------------------------------

bool validStoredControls(const ControlState &state) {
  return strcmp(effectName(state.mode), "unknown") != 0 &&
         isValidLightingSource(static_cast<uint8_t>(state.source)) &&
         state.sensitivity >= 0.1f && state.sensitivity <= 3.0f &&
         state.volume <= 127U && state.color <= 0xFFFFFFU;
}

void loadControls() {
  controlPrefsReady = controlPrefs.begin("pc-controls", false);
  if (!controlPrefsReady) {
    Serial.println(F("[settings] NVS unavailable; using defaults"));
    return;
  }
  StoredControls stored;
  if (controlPrefs.getBytesLength("state") == sizeof(stored) &&
      controlPrefs.getBytes("state", &stored, sizeof(stored)) == sizeof(stored) &&
      stored.version == STORED_CONTROLS_VERSION && validStoredControls(stored.state)) {
    controls = stored.state;
    Serial.println(F("[settings] restored saved lighting and speaker settings"));
  }
}

void markControlsChanged() {
  controlsDirty = true;
  controlsChangedMs = millis();
}

void saveControlsIfDue() {
  if (!controlsDirty || !controlPrefsReady ||
      static_cast<uint32_t>(millis() - controlsChangedMs) < SETTINGS_SAVE_DELAY_MS)
    return;
  StoredControls stored;
  memset(&stored, 0, sizeof(stored));
  stored.version = STORED_CONTROLS_VERSION;
  stored.state = controls;
  if (controlPrefs.putBytes("state", &stored, sizeof(stored)) != sizeof(stored))
    Serial.println(F("[settings] save failed"));
  controlsDirty = false;
}

// ----------------------------- Audio capture -------------------------------

void onBluetoothAudio(const uint8_t *data, uint32_t length) {
  if (data == nullptr || length < 4U) return;

  const int16_t *stereo = reinterpret_cast<const int16_t *>(data);
  const size_t frameCount = length / (sizeof(int16_t) * 2U);
  if (frameCount == 0) return;

  // Analyze a bounded, decimated mono copy so this callback never delays I2S.
  constexpr size_t MAX_ANALYSIS_FRAMES = 512;
  const size_t step = frameCount > MAX_ANALYSIS_FRAMES
                          ? (frameCount + MAX_ANALYSIS_FRAMES - 1U) / MAX_ANALYSIS_FRAMES
                          : 1U;

  static int32_t mono[MAX_ANALYSIS_FRAMES];
  size_t monoCount = 0;
  for (size_t frame = 0; frame < frameCount && monoCount < MAX_ANALYSIS_FRAMES;
       frame += step) {
    const int32_t left = stereo[frame * 2U];
    const int32_t right = stereo[frame * 2U + 1U];
    mono[monoCount++] = (left + right) / 2;
  }

  static BandAnalyzer analyzer;
  static uint32_t sequence = 0;
  if (++sequence == 0) sequence = 1;
  const RawAudioLevels levels = analyzer.analyze(mono, monoCount, sequence, millis());

  portENTER_CRITICAL(&audioMux);
  bluetoothLevels = levels;
  portEXIT_CRITICAL(&audioMux);
}

RawAudioLevels latestBluetoothLevels() {
  RawAudioLevels copy;
  portENTER_CRITICAL(&audioMux);
  copy = bluetoothLevels;
  portEXIT_CRITICAL(&audioMux);
  if (!hasFreshBluetoothAudio(millis(), copy.sequence, copy.timestampMs))
    return RawAudioLevels{};
  return copy;
}

// ------------------------------ Board link ---------------------------------

void updateStatusSnapshot();

uint8_t currentWifiChannel() {
  uint8_t primary = 0;
  wifi_second_chan_t secondary = WIFI_SECOND_CHAN_NONE;
  return esp_wifi_get_channel(&primary, &secondary) == ESP_OK ? primary : 0;
}

void queueLedStatePush(uint8_t commandFlags = node_protocol::COMMAND_FLAG_NONE) {
  // Merge flags into a command that is still waiting for its acknowledgement.
  const uint8_t previousFlags = pendingLedCmd.active ? pendingLedCmd.payload.commandFlags : 0;
  pendingLedCmd.payload.state = node_protocol::lightStateFrom(controls);
  pendingLedCmd.payload.commandFlags = static_cast<uint8_t>(previousFlags | commandFlags);
  if (++linkTxSequence == 0) linkTxSequence = 1;
  pendingLedCmd.sequence = linkTxSequence;
  pendingLedCmd.retriesLeft = node_protocol::COMMAND_MAX_RETRIES;
  pendingLedCmd.lastSentMs = 0;
  pendingLedCmd.active = true;
  featuresIdleSent = false;
}

bool sendPacket(uint32_t ip, const uint8_t *packet, size_t length) {
  if (!length || !ip || !node_udp::isOpen()) return false;
  if (node_udp::sendUnicast(ip, node_protocol::UDP_PORT, packet, length)) return true;
  ++linkSendFailures;
  return false;
}

bool sendToLedNode(const uint8_t *packet, size_t length) {
  return sendPacket(ledNode.ip, packet, length);
}

void sendAckToLedNode(uint32_t ip, uint16_t ackedSequence, node_protocol::PacketType ackedType) {
  node_protocol::AckPayload ack;
  ack.ackedSequence = ackedSequence;
  ack.ackedType = ackedType;
  uint8_t packet[node_protocol::MAX_PACKET_BYTES];
  sendPacket(ip, packet, node_protocol::encodeAck(
      packet, sizeof(packet), node_protocol::NodeType::Controller, ++linkTxSequence, ack));
}

void adoptLedState(const node_protocol::LightState &state, uint8_t syncFlags) {
  node_protocol::applyLightState(controls, state, syncFlags);
  ++controlRevision;
  markControlsChanged();
}

void markLedNodeOnline(uint32_t ip, uint32_t now) {
  ledNode.lastSeenMs = now;
  const bool moved = ledNode.ip != ip;
  if (moved) {
    ledNode.ip = ip;
    node_udp::formatIpv4(ip, ledNode.ipText);
  }
  if (ledNode.online && !moved) return;
  ledNode.online = true;
  haveSyncSequence = false;
  queueLedStatePush(); // the Controller's settings are authoritative
  Serial.printf("[link] LED node online at %s\n", ledNode.ipText);
}

void handleLinkPacket(const uint8_t *data, size_t length, uint32_t senderIp, uint32_t now) {
  node_protocol::PacketHeader header;
  if (!node_protocol::decodeHeader(data, length, header)) return;
  if (header.nodeType != node_protocol::NodeType::LedMatrix) return;
  ++linkPacketsReceived;

  if (header.type == node_protocol::PacketType::NodeAnnounce) {
    node_protocol::NodeAnnouncePayload announce;
    if (!node_protocol::decodeNodeAnnounce(data, length, announce)) return;
    // A falling uptime means the LED board rebooted (e.g. a brownout) without
    // the link timing out: resend the settings and reset sync de-duplication.
    const bool rebooted = ledNode.online && ledNode.haveTelemetry &&
        announce.uptimeSec < ledNode.telemetry.uptimeSec;
    ledNode.telemetry = announce;
    ledNode.haveTelemetry = true;
    markLedNodeOnline(senderIp, now);
    if (rebooted) {
      haveSyncSequence = false;
      queueLedStatePush();
      Serial.println(F("[link] LED node restarted; resending settings"));
    }
    if (header.flags & node_protocol::ANNOUNCE_FLAG_LOCAL_CHANGES) {
      // IR changes made while the link was down win over the stored state.
      adoptLedState(announce.state, node_protocol::SYNC_FLAG_ALL);
      Serial.println(F("[link] adopted lighting changes made on the LED node"));
      queueLedStatePush();
    }
  } else if (header.type == node_protocol::PacketType::Ack) {
    node_protocol::AckPayload ack;
    if (node_protocol::decodeAck(data, length, ack) &&
        pendingLedCmd.active && ack.ackedSequence == pendingLedCmd.sequence) {
      pendingLedCmd.active = false;
    }
    markLedNodeOnline(senderIp, now);
  } else if (header.type == node_protocol::PacketType::LedStateSync) {
    node_protocol::LedStateSyncPayload sync;
    if (!node_protocol::decodeLedStateSync(data, length, sync)) return;
    markLedNodeOnline(senderIp, now);
    sendAckToLedNode(senderIp, header.sequence, header.type);
    if (haveSyncSequence && header.sequence == lastSyncSequence) return; // retry
    lastSyncSequence = header.sequence;
    haveSyncSequence = true;
    adoptLedState(sync.state, sync.syncFlags);
    Serial.printf("[link] IR sync: lights=%s effect=%s brightness=%u source=%s\n",
                  controls.lightsOn ? "on" : "off", effectName(controls.mode),
                  controls.brightness, sourceName(controls.source));
  }
}

void sendAudioFeatures(uint32_t now) {
  if (static_cast<uint32_t>(now - lastFeaturesMs) < node_protocol::FEATURES_INTERVAL_MS)
    return;
  lastFeaturesMs = now;
  const bool wanted = ledNode.online && controls.lightsOn &&
      node_protocol::isAudioEffectMode(controls.mode) &&
      controls.source != LightingSource::Microphone;

  const RawAudioLevels raw = latestBluetoothLevels();
  node_protocol::AudioFeaturesPayload features;
  if (wanted && raw.sequence != 0U) {
    if (raw.sequence == lastFeatureSequence) return; // nothing new since last packet
    lastFeatureSequence = raw.sequence;
    features.featureFlags = node_protocol::FEATURE_FLAG_ACTIVE;
    features.average = node_protocol::saturate16(raw.average);
    features.peak = node_protocol::saturate16(raw.peak);
    features.bass = node_protocol::saturate16(raw.bass);
    features.mid = node_protocol::saturate16(raw.mid);
    features.treble = node_protocol::saturate16(raw.treble);
    features.sequence = raw.sequence;
    featuresIdleSent = false;
  } else {
    // Tell the LED node once that Bluetooth music stopped (Auto -> microphone).
    if (featuresIdleSent || !ledNode.online) return;
    featuresIdleSent = true;
  }
  uint8_t packet[node_protocol::MAX_PACKET_BYTES];
  sendToLedNode(packet, node_protocol::encodeAudioFeatures(
      packet, sizeof(packet), ++linkTxSequence, features));
}

void serviceNodeLink() {
  const uint32_t now = millis();
  if (!tuner_wifi::connected()) {
    // The link needs the router. Everything else keeps working; lighting
    // changes stay pending and are sent when both boards are back online.
    if (node_udp::isOpen()) {
      node_udp::close();
      Serial.println(F("[link] paused: router not connected"));
    }
    if (ledNode.online) {
      ledNode.online = false;
      Serial.println(F("[link] LED node offline (router not connected); still trying"));
    }
    return;
  }
  if (!node_udp::isOpen()) {
    if (!node_udp::open(node_protocol::UDP_PORT)) return;
    Serial.printf("[link] UDP port %u open; looking for the LED board\n",
                  static_cast<unsigned>(node_protocol::UDP_PORT));
    lastBeaconMs = 0;
  }

  uint8_t buffer[node_protocol::MAX_PACKET_BYTES];
  uint32_t senderIp = 0;
  uint16_t senderPort = 0;
  for (int i = 0; i < 12; ++i) {
    const size_t length = node_udp::receive(buffer, sizeof(buffer), senderIp, senderPort);
    if (!length) break;
    handleLinkPacket(buffer, length, senderIp, now);
  }

  if (ledNode.online &&
      static_cast<uint32_t>(now - ledNode.lastSeenMs) > node_protocol::NODE_OFFLINE_TIMEOUT_MS) {
    ledNode.online = false;
    Serial.println(F("[link] LED node offline: no reply for 5 s; still trying"));
  }

  if (lastBeaconMs == 0 ||
      static_cast<uint32_t>(now - lastBeaconMs) >= node_protocol::BEACON_INTERVAL_MS) {
    lastBeaconMs = now;
    node_protocol::BeaconPayload beacon;
    beacon.channel = currentWifiChannel();
    beacon.uptimeSec = now / 1000U;
    const size_t length = beacon.channel
        ? node_protocol::encodeBeacon(buffer, sizeof(buffer), ++linkTxSequence, beacon) : 0;
    if (length && !node_udp::sendBroadcast(node_protocol::UDP_PORT, buffer, length))
      ++linkSendFailures;
  }

  // Lighting state stays pending until the LED node acknowledges it. While the
  // node is offline it is retried slowly at its last address; it is also
  // resent as soon as the node announces itself again.
  const uint32_t retryInterval = ledNode.online ? node_protocol::COMMAND_RETRY_INTERVAL_MS : 1000U;
  if (pendingLedCmd.active && ledNode.ip &&
      (pendingLedCmd.lastSentMs == 0 ||
       static_cast<uint32_t>(now - pendingLedCmd.lastSentMs) >= retryInterval)) {
    if (ledNode.online && pendingLedCmd.retriesLeft == 0) {
      pendingLedCmd.active = false; // re-queued when the node comes back online
    } else {
      sendToLedNode(buffer, node_protocol::encodeLedCommand(
          buffer, sizeof(buffer), pendingLedCmd.sequence, pendingLedCmd.payload));
      pendingLedCmd.lastSentMs = now;
      if (ledNode.online && pendingLedCmd.retriesLeft) --pendingLedCmd.retriesLeft;
    }
  }

  sendAudioFeatures(now);
}

// ----------------------------- BLE & Web controls --------------------------

void updateStatusSnapshot() {
  DeviceStatus status;
  status.controls = controls;
  status.bluetoothConnected = bluetoothConnected.load();
  status.bluetoothPlaying = bluetoothPlaying.load();
  status.playbackAvailable = bluetoothConnected.load() &&
      bluetoothTransportAvailable.load() && transportTaskReady;
  status.speakerReady = speakerReady;
  status.bluetoothPcmActive = latestBluetoothLevels().sequence != 0U;
  status.linkReady = node_udp::isOpen();
  status.linkChannel = currentWifiChannel();
  status.ledNodeConnected = ledNode.online;
  strlcpy(status.ledNodeIp, ledNode.ipText, sizeof(status.ledNodeIp));
  if (ledNode.online) {
    status.ledActiveAudio = static_cast<uint8_t>(ledNode.telemetry.activeAudio);
    status.micStatus = static_cast<uint8_t>(ledNode.telemetry.micStatus);
    status.level = ledNode.telemetry.level / 255.0f;
    status.bass = ledNode.telemetry.bass / 255.0f;
    status.mid = ledNode.telemetry.mid / 255.0f;
    status.treble = ledNode.telemetry.treble / 255.0f;
  }
  status.uptime = millis();
  status.freeHeap = ESP.getFreeHeap();
  status.revision = controlRevision;
  publishDeviceStatus(status);
}

void transportTask(void *) {
  TransportAction action;
  for (;;) {
    if (xQueueReceive(transportQueue, &action, portMAX_DELAY) == pdTRUE) {
      if (!bluetoothConnected.load() || !bluetoothTransportAvailable.load()) continue;
      switch (action) {
        case TransportAction::Play: a2dpSink.play(); break;
        case TransportAction::Pause: a2dpSink.pause(); break;
        case TransportAction::Stop: a2dpSink.stop(); break;
        case TransportAction::Next: a2dpSink.next(); break;
        case TransportAction::Previous: a2dpSink.previous(); break;
      }
    }
  }
}

ControlResult executeControl(const ControlCommand &command, bool remoteVolume = false) {
  const bool playbackAvailable = bluetoothConnected.load() &&
      bluetoothTransportAvailable.load() && transportTaskReady;
  ControlResult result = applyControlCommand(controls, command, playbackAvailable);
  if (!result.ok) return result;
  if (remoteVolume) controls.muted = false;

  if ((result.actions & (ACTION_LIGHTS | ACTION_CALIBRATE)) ||
      command.kind == CommandKind::Sensitivity || command.kind == CommandKind::Source) {
    queueLedStatePush((result.actions & ACTION_CALIBRATE)
                          ? node_protocol::COMMAND_FLAG_CALIBRATE
                          : node_protocol::COMMAND_FLAG_NONE);
    if (!ledNode.online) {
      // Everything else keeps working; the change is saved and resent as soon
      // as the LED board answers the heartbeats again.
      result.deferred = true;
      result.message = "LED board not connected: setting saved and will be applied "
                       "when it reconnects (still trying)";
    }
  }
  if ((result.actions & ACTION_VOLUME) && !remoteVolume)
    a2dpSink.set_volume(controls.muted ? 0 : controls.volume);
  if (result.actions & ACTION_DOWNMIX) a2dpSink.set_mono_downmix(controls.mono);
  if ((result.actions & ACTION_WIFI_RECONNECT) && !requestWifiReconnect()) {
    result.ok = false;
    result.message = "Wi-Fi service is unavailable; check private configuration and Serial Monitor";
  }
  if (result.actions & ACTION_TRANSPORT) {
    TransportAction action = static_cast<TransportAction>(command.value);
    if (!transportQueue || xQueueSend(transportQueue, &action, 0) != pdTRUE) {
      result.ok = false;
      result.message = "playback queue is full; retry";
    }
  }
  if (result.ok && !isReadOnlyCommand(command.kind)) {
    ++controlRevision;
    if (command.kind != CommandKind::Audio && command.kind != CommandKind::Calibrate &&
        command.kind != CommandKind::WifiReconnect)
      markControlsChanged();
  }
  updateStatusSnapshot();
  return result;
}

void sendBleText(const char *format, ...) {
  CommandReply reply = {};
  va_list args;
  va_start(args, format);
  vsnprintf(reply.message, sizeof(reply.message), format, args);
  va_end(args);
  if (bleReplyQueue && xQueueSend(bleReplyQueue, &reply, 0) != pdTRUE)
    Serial.println(F("BLE replies busy: wait for the current reply before sending commands"));
}

void sendBleWifiStatus() {
  const WifiStatus wifi = readWifiStatus();
  sendBleText("wifi %s; ssid %s; ip %s; signal %d dBm; setup %s; "
      "led-node %s (%s) channel %u\n",
      !wifi.serviceReady ? "unavailable" : wifi.connected ? "connected" : "disconnected",
      *wifi.ssid ? wifi.ssid : "not-configured", *wifi.ip ? wifi.ip : "none",
      wifi.rssi, wifi.setupAp ? "on" : "off", ledNode.online ? "online" : "offline",
      *ledNode.ipText ? ledNode.ipText : "none",
      static_cast<unsigned>(currentWifiChannel()));
}

void sendBleError(const char *message) {
  sendBleText("error %s\n", message);
}

void processControlQueue() {
  const int remoteVolume = pendingRemoteVolume.exchange(-1);
  if (remoteVolume >= 0) {
    ControlCommand volume;
    volume.kind = CommandKind::Volume;
    volume.value = remoteVolume;
    executeControl(volume, true);
  }
  QueuedControl queued;
  for (int count = 0; count < 8 && controlQueue &&
       xQueueReceive(controlQueue, &queued, 0) == pdTRUE; ++count) {
    const ControlResult result = executeControl(
        queued.command, queued.origin == CommandOrigin::RemoteVolume);
    CommandReply reply = {};
    reply.id = queued.id;
    reply.ok = result.ok;
    reply.deferred = result.deferred;
    reply.kind = queued.command.kind;
    if (queued.origin == CommandOrigin::Web) {
      strlcpy(reply.message, result.message, sizeof(reply.message));
      xQueueSend(webReplyQueue, &reply, 0);
    } else if (queued.origin == CommandOrigin::Bluetooth) {
      if (queued.command.kind == CommandKind::Status) {
        sendBleText("lights %s; brightness %u; effect %s; color #%06lX; "
          "sensitivity %.2f; source %s; lighting-input %s; mic %s\n",
          controls.lightsOn ? "on" : "off", controls.brightness, effectName(controls.mode),
          static_cast<unsigned long>(controls.color), controls.sensitivity,
          sourceName(controls.source),
          ledNode.online ? node_protocol::activeAudioName(ledNode.telemetry.activeAudio) : "unknown",
          ledNode.online ? node_protocol::micStatusName(ledNode.telemetry.micStatus) : "unknown");
        sendBleText("volume %u; mute %s; output %s; bluetooth %s; playback %s; "
          "transport %s; PCM %s; speaker %s; revision %lu\n",
          controls.volume, controls.muted ? "on" : "off",
          controls.mono ? "mono" : "stereo",
          bluetoothConnected.load() ? "connected" : "disconnected",
          bluetoothPlaying.load() ? "playing" : "paused",
          bluetoothTransportAvailable.load() ? "ready" : "unavailable",
          latestBluetoothLevels().sequence ? "active" : "idle",
          speakerReady ? "ready" : "unavailable",
          static_cast<unsigned long>(controlRevision));
        sendBleWifiStatus();
      } else if (queued.command.kind == CommandKind::WifiStatus) {
        sendBleWifiStatus();
      } else if (queued.command.kind == CommandKind::Help) {
        bleHelpLine = 0;
      } else {
        sendBleText("%s %s: %s\n",
          !result.ok || result.deferred ? "error" : "ok",
          commandName(queued.command.kind), result.message);
      }
    }
  }
}

void receiveBleCommand(const char *line) {
  if (!line) {
    sendBleError("command too long or contains NUL; send a new complete line");
    return;
  }
  uint32_t id;
  const char *error;
  if (!enqueueControl(line, CommandOrigin::Bluetooth, id, error)) sendBleError(error);
}

void setupBLE() {
  if (!setupBleUart(BLE_CONTROL_NAME, receiveBleCommand))
    Serial.println(F("[bluetooth] BLE UART could not initialize; check resource logs"));
}

void checkBleInput() {
  serviceBleUart();
  static CommandReply active = {};
  static size_t offset = 0;
  static uint32_t lastSend = 0;
  if (!bleUartConnected()) {
    active.message[0] = '\0'; offset = 0;
    bleHelpLine = CONTROL_HELP_COUNT;
    CommandReply discarded;
    while (bleReplyQueue && xQueueReceive(bleReplyQueue, &discarded, 0) == pdTRUE) {}
    return;
  }
  if (!bleUartSubscribed()) return;
  if (static_cast<uint32_t>(millis() - lastSend) < 25) return;
  if (!active.message[0]) {
    if (!bleReplyQueue) return;
    if (xQueueReceive(bleReplyQueue, &active, 0) != pdTRUE) {
      if (bleHelpLine >= CONTROL_HELP_COUNT) return;
      strlcpy(active.message, CONTROL_HELP_LINES[bleHelpLine++], sizeof(active.message));
    }
    offset = 0;
  }
  const size_t remaining = strlen(active.message) - offset;
  const size_t count = remaining < 20 ? remaining : 20;
  if (!sendBleUart(reinterpret_cast<const uint8_t *>(active.message + offset), count)) return;
  offset += count;
  lastSend = millis();
  if (offset >= strlen(active.message)) active.message[0] = '\0';
}

// ------------------------------- Audio setup -------------------------------

void onAudioConnection(esp_a2d_connection_state_t state, void *) {
  bluetoothConnected = state == ESP_A2D_CONNECTION_STATE_CONNECTED;
  if (!bluetoothConnected.load()) {
    bluetoothPlaying = false;
    bluetoothTransportAvailable = false;
  }
  ets_printf("[bluetooth] A2DP state=%u\n", static_cast<unsigned>(state));
}
void onTransportConnection(bool connected) {
  bluetoothTransportAvailable = connected;
  ets_printf("[bluetooth] AVRCP %s\n", connected ? "connected" : "disconnected");
}
void onPlaybackState(esp_a2d_audio_state_t state, void *) {
  bluetoothPlaying = state == ESP_A2D_AUDIO_STATE_STARTED;
}
void onRemoteVolume(int volume) {
  if (volume >= 0 && volume <= 127) pendingRemoteVolume = volume;
}

void setupAudio() {
  AudioToolsLogger.begin(Serial, AudioToolsLogLevel::Warning);

  // Standard Philips I2S, 16-bit stereo: left slot -> left amplifier,
  // right slot -> right amplifier (selected by each MAX98357A's SD pin).
  auto speakerConfig = speakerOutput.defaultConfig(TX_MODE);
  speakerConfig.sample_rate = 44100;
  speakerConfig.channels = 2;
  speakerConfig.bits_per_sample = 16;
  speakerConfig.port_no = SPEAKER_I2S_PORT;
  speakerConfig.pin_bck = SPEAKER_BCLK_PIN;
  speakerConfig.pin_ws = SPEAKER_WS_PIN;
  speakerConfig.pin_data = SPEAKER_DATA_PIN;
  speakerConfig.i2s_format = I2S_STD_FORMAT;
  speakerConfig.buffer_count = 8;
  speakerConfig.buffer_size = 128;

  speakerReady = speakerOutput.begin(speakerConfig);
  if (!speakerReady) {
    Serial.println(F("ERROR: could not start the MAX98357A I2S output"));
  }

  logRuntimeMemory("after speaker I2S driver");
  if (!startTunerBluetoothController()) {
    Serial.println(F("ERROR: Bluetooth controller could not start; audio/BLE not advertised"));
    return;
  }
  logRuntimeMemory("after Bluetooth controller");
  a2dpSink.set_default_bt_mode(ESP_BT_MODE_BTDM);
  a2dpSink.set_mono_downmix(controls.mono);
  a2dpSink.set_stream_reader(onBluetoothAudio, true);
  a2dpSink.set_on_connection_state_changed(onAudioConnection);
  a2dpSink.set_on_audio_state_changed_post(onPlaybackState);
  a2dpSink.set_avrc_connection_state_callback(onTransportConnection);
  a2dpSink.set_avrc_rn_volumechange(onRemoteVolume);
  a2dpSink.set_volume(controls.muted ? 0 : controls.volume);
  a2dpSink.set_auto_reconnect(true);
  a2dpSink.start(BLUETOOTH_NAME);
  logRuntimeMemory("after A2DP stack");
}

// -------------------------------- Arduino ----------------------------------

void setup() {
  Serial.begin(115200);
  delay(100);
  installRuntimeDiagnostics();
  Serial.printf("OTL PC Tuner Controller startup: %s\n", FIRMWARE_MARKER);
  logRuntimeMemory("boot");

  controlQueue = xQueueCreate(runtime_resources::CONTROL_QUEUE_DEPTH, sizeof(QueuedControl));
  webReplyQueue = xQueueCreate(runtime_resources::WEB_REPLY_DEPTH, sizeof(CommandReply));
  bleReplyQueue = xQueueCreate(runtime_resources::BLE_REPLY_DEPTH, sizeof(CommandReply));
  transportQueue = xQueueCreate(4, sizeof(TransportAction));
  if (!controlQueue || !webReplyQueue || !bleReplyQueue || !transportQueue) {
    Serial.println(F("ERROR: not enough memory for control queues"));
    return;
  }
  logRuntimeMemory("after control queues");

  loadControls();
  setupAudio();
  if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED &&
      esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_ENABLED) {
    setupBLE();
  }
  transportTaskReady = xTaskCreatePinnedToCore(
      transportTask, "pc-playback", runtime_resources::PLAYBACK_STACK_BYTES,
      nullptr, 1, nullptr, 1) == pdPASS;
  if (!transportTaskReady) {
    Serial.println(F("ERROR: Bluetooth playback task could not start"));
  }
  updateStatusSnapshot();
  setupWebControl(); // starts Wi-Fi; the UDP link opens once the router connects

  firmwareReady = true;
  Serial.printf("Controller ready: stereo %s, A2DP + BLE + Web + UDP board link.\n",
                controls.mono ? "downmixed to mono" : "L/R");
}

void loop() {
  if (!firmwareReady) { delay(250); return; }

  processControlQueue();
  checkBleInput();
  serviceNodeLink();
  saveControlsIfDue();

  static uint32_t lastStatus = 0;
  if (static_cast<uint32_t>(millis() - lastStatus) >= 100U) {
    lastStatus = millis();
    updateStatusSnapshot();
  }

  static uint32_t lastMemoryLog = 0;
  if (static_cast<uint32_t>(millis() - lastMemoryLog) >=
      runtime_resources::MEMORY_LOG_INTERVAL_MS) {
    lastMemoryLog = millis();
    logRuntimeMemory("running");
    Serial.printf("[link] udp=%s led=%s ip=%s rssi=%d rx=%lu send-failures=%lu "
                  "pending=%s\n",
                  node_udp::isOpen() ? "open" : "closed",
                  ledNode.online ? "online" : "offline",
                  *ledNode.ipText ? ledNode.ipText : "none", tuner_wifi::signalStrength(),
                  static_cast<unsigned long>(linkPacketsReceived),
                  static_cast<unsigned long>(linkSendFailures),
                  pendingLedCmd.active ? "yes" : "no");
  }

  delay(1);
}
