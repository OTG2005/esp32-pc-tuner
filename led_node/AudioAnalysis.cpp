#include "AudioAnalysis.h"

namespace {

float clamp01(float value) {
  if (value < 0.0f) return 0.0f;
  if (value > 1.0f) return 1.0f;
  return value;
}

uint32_t absolute32(int32_t value) {
  if (value >= 0) return static_cast<uint32_t>(value);
  return static_cast<uint32_t>(-(static_cast<int64_t>(value)));
}

} // namespace

node_protocol::ActiveAudio resolveActiveAudio(LightingSource source,
                                              bool bluetoothFresh,
                                              bool microphoneFresh) {
  using node_protocol::ActiveAudio;
  switch (source) {
    case LightingSource::Bluetooth:
      return bluetoothFresh ? ActiveAudio::Bluetooth : ActiveAudio::None;
    case LightingSource::Microphone:
      return microphoneFresh ? ActiveAudio::Microphone : ActiveAudio::None;
    case LightingSource::Automatic:
      if (bluetoothFresh) return ActiveAudio::Bluetooth;
      return microphoneFresh ? ActiveAudio::Microphone : ActiveAudio::None;
  }
  return ActiveAudio::None;
}

void BandAnalyzer::reset() {
  lowState_ = 0;
  midState_ = 0;
}

RawAudioLevels BandAnalyzer::analyze(const int32_t *samples, size_t count,
                                     uint32_t sequence, uint32_t timestampMs) {
  RawAudioLevels result;
  if (samples == nullptr || count == 0) return result;

  uint64_t averageSum = 0;
  uint64_t bassSum = 0;
  uint64_t midSum = 0;
  uint64_t trebleSum = 0;
  uint32_t peak = 0;

  for (size_t index = 0; index < count; ++index) {
    const int32_t sample = samples[index];
    lowState_ += (sample - lowState_) / 64;
    midState_ += (sample - midState_) / 8;

    const uint32_t magnitude = absolute32(sample);
    averageSum += magnitude;
    bassSum += absolute32(lowState_);
    midSum += absolute32(midState_ - lowState_);
    trebleSum += absolute32(sample - midState_);
    if (magnitude > peak) peak = magnitude;
  }

  result.average = static_cast<uint32_t>(averageSum / count);
  result.peak = peak;
  result.bass = static_cast<uint32_t>(bassSum / count);
  result.mid = static_cast<uint32_t>(midSum / count);
  result.treble = static_cast<uint32_t>(trebleSum / count);
  result.sequence = sequence;
  result.timestampMs = timestampMs;
  return result;
}

void DcBlocker::process(int32_t *samples, size_t count) {
  if (samples == nullptr || count == 0) return;
  if (!initialized_) {
    int64_t sum = 0;
    for (size_t i = 0; i < count; ++i) sum += samples[i];
    mean_ = (sum / static_cast<int64_t>(count)) * 256;
    initialized_ = true;
  }
  for (size_t i = 0; i < count; ++i) {
    // Slow running mean (time constant ~1024 samples) subtracted per sample.
    mean_ += (static_cast<int64_t>(samples[i]) * 256 - mean_) / 1024;
    samples[i] = static_cast<int32_t>(samples[i] - mean_ / 256);
  }
}

void AudioMeter::reset() {
  levels_ = DisplayAudioLevels();
  dynamicRange_ = 1.0f;
  fastEnvelope_ = 0.0f;
  slowEnvelope_ = 0.0f;
  noiseFloor_ = 0.0f;
  lastSequence_ = 0;
  initialized_ = false;
}

void AudioMeter::update(const RawAudioLevels &raw, float sensitivity,
                        bool useNoiseFloor, uint32_t nowMs) {
  if (raw.sequence == 0U) {
    reset();
    return;
  }
  levels_.active = true;

  if (raw.sequence == lastSequence_) {
    levels_.overall *= 0.92f;
    levels_.bass *= 0.91f;
    levels_.mid *= 0.91f;
    levels_.treble *= 0.91f;
    levels_.beat *= 0.72f;
    return;
  }

  const float average = static_cast<float>(raw.average);
  if (!initialized_) {
    noiseFloor_ = useNoiseFloor ? average * 0.55f : 0.0f;
    dynamicRange_ = raw.average > 1U ? average * 0.45f : 1.0f;
    fastEnvelope_ = 0.0f;
    slowEnvelope_ = 0.0f;
    levels_ = DisplayAudioLevels();
    levels_.active = true;
    initialized_ = true;
  }
  lastSequence_ = raw.sequence;

  if (!useNoiseFloor) {
    noiseFloor_ = 0.0f;
  } else if (average < noiseFloor_) {
    // Quiet moments pull the floor down quickly (minimum tracking).
    noiseFloor_ += (average - noiseFloor_) * 0.12f;
  } else if (average < noiseFloor_ * 2.0f + 1.0f) {
    // Steady room hiss / fans are learned within ~3 s at 33 frames/s.
    noiseFloor_ += (average - noiseFloor_) * 0.01f;
  } else {
    // Loud sound rises the floor slowly (~15 s), so music keeps its punch;
    // any pause in the music resets it through the fast-down branch above.
    noiseFloor_ += (average - noiseFloor_) * 0.002f;
  }

  float signal = average - noiseFloor_ * (useNoiseFloor ? 1.08f : 1.0f);
  if (signal < 0.0f) signal = 0.0f;

  const float minimumRange =
      useNoiseFloor ? (noiseFloor_ * 0.10f + 100.0f) : 180.0f;
  dynamicRange_ *= 0.992f;
  if (dynamicRange_ < minimumRange) dynamicRange_ = minimumRange;
  if (signal > dynamicRange_) dynamicRange_ = signal;

  const float target =
      clamp01((signal * sensitivity) / (dynamicRange_ * 0.78f + 1.0f));
  const float levelRate = target > levels_.overall ? 0.48f : 0.10f;
  levels_.overall += (target - levels_.overall) * levelRate;

  const float bandTotal =
      static_cast<float>(raw.bass) + static_cast<float>(raw.mid) +
      static_cast<float>(raw.treble) + 1.0f;
  const float bandRaw[3] = {static_cast<float>(raw.bass),
                            static_cast<float>(raw.mid),
                            static_cast<float>(raw.treble)};
  float *bandOutput[3] = {&levels_.bass, &levels_.mid, &levels_.treble};
  for (uint8_t band = 0; band < 3; ++band) {
    const float relativeEnergy = bandRaw[band] / bandTotal;
    const float bandTarget = clamp01(target * (0.38f + relativeEnergy * 2.15f));
    const float rate = bandTarget > *bandOutput[band] ? 0.55f : 0.14f;
    *bandOutput[band] += (bandTarget - *bandOutput[band]) * rate;
  }

  fastEnvelope_ += (signal - fastEnvelope_) * 0.38f;
  slowEnvelope_ += (signal - slowEnvelope_) * 0.035f;
  levels_.beat *= 0.70f;

  const bool transient = fastEnvelope_ > slowEnvelope_ * 1.42f + 1.0f;
  if (target > 0.22f && transient &&
      static_cast<uint32_t>(nowMs - lastBeatMs_) > 130U) {
    levels_.beat = 1.0f;
    lastBeatMs_ = nowMs;
  }
}
