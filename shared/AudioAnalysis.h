#pragma once

// Portable audio analysis shared by both boards and the native tests.
//  - Controller: BandAnalyzer on decoded Bluetooth PCM -> AudioFeatures packets.
//  - LED node:   BandAnalyzer on INMP441 samples, then one AudioMeter that
//                smooths whichever source is active and detects beats.
#include "ControlProtocol.h"
#include "NodeProtocol.h"
#include <stddef.h>
#include <stdint.h>

// Bluetooth PCM is considered stopped after this much silence (milliseconds).
constexpr uint32_t BLUETOOTH_PCM_TIMEOUT_MS = 300;
// Microphone blocks are considered stale after this long.
constexpr uint32_t MICROPHONE_TIMEOUT_MS = 300;

struct RawAudioLevels {
  uint32_t average = 0;
  uint32_t peak = 0;
  uint32_t bass = 0;
  uint32_t mid = 0;
  uint32_t treble = 0;
  uint32_t sequence = 0;    // 0 = no data yet
  uint32_t timestampMs = 0; // local millis() when the block was measured/received
};

// Smoothed 0..1 values consumed by the effect renderer.
struct DisplayAudioLevels {
  float overall = 0.0f;
  float bass = 0.0f;
  float mid = 0.0f;
  float treble = 0.0f;
  float beat = 0.0f;
  bool active = false;
};

// True when `sequence` is valid and newer than `timeoutMs` (millis() wrap safe).
inline bool isFreshAudio(uint32_t now, uint32_t sequence, uint32_t timestamp,
                         uint32_t timeoutMs) {
  return sequence != 0 && static_cast<uint32_t>(now - timestamp) < timeoutMs;
}

inline bool hasFreshBluetoothAudio(uint32_t now, uint32_t sequence,
                                   uint32_t timestamp) {
  return isFreshAudio(now, sequence, timestamp, BLUETOOTH_PCM_TIMEOUT_MS);
}

// Picks the input that drives the music effects.
node_protocol::ActiveAudio resolveActiveAudio(LightingSource source,
                                              bool bluetoothFresh,
                                              bool microphoneFresh);

// Two one-pole filters split approximate bass / mid / treble energy without
// an FFT, cheap enough for the A2DP callback.
class BandAnalyzer {
 public:
  void reset();
  RawAudioLevels analyze(const int32_t *samples, size_t count,
                         uint32_t sequence, uint32_t timestampMs);

 private:
  int32_t lowState_ = 0;
  int32_t midState_ = 0;
};

// Removes the microphone's DC offset (INMP441 output is not centered).
class DcBlocker {
 public:
  void reset() { initialized_ = false; mean_ = 0; }
  void process(int32_t *samples, size_t count);

 private:
  bool initialized_ = false;
  int64_t mean_ = 0; // Q8 fixed point
};

// Adaptive smoothing, dynamic range, ambient noise floor and beat detection.
// The noise floor is only used for the microphone; Bluetooth PCM is clean.
class AudioMeter {
 public:
  void reset();
  // Call once per frame with the latest raw block of the active source.
  void update(const RawAudioLevels &raw, float sensitivity, bool useNoiseFloor,
              uint32_t nowMs);
  const DisplayAudioLevels &levels() const { return levels_; }
  float noiseFloor() const { return noiseFloor_; }

 private:
  DisplayAudioLevels levels_ = {};
  float dynamicRange_ = 1.0f;
  float fastEnvelope_ = 0.0f;
  float slowEnvelope_ = 0.0f;
  float noiseFloor_ = 0.0f;
  uint32_t lastSequence_ = 0;
  uint32_t lastBeatMs_ = 0;
  bool initialized_ = false;
};
