#pragma once

// Portable sound-reactive 8x8 RGB frame generator running on the LED node.
// Produces logical (x, y) RGB24 frames (y=0 is the bottom row) from whichever
// audio source is active (Bluetooth features or the INMP441 microphone).
// No NeoPixel dependency, so the native tests can exercise it.
#include "AudioAnalysis.h"
#include "ControlProtocol.h"
#include "NodeProtocol.h"
#include <stdint.h>

class AudioEffectRenderer {
 public:
  void reset();
  void seed(uint32_t value);

  // Renders the sound-reactive mode into rgb() (192 bytes, (y*8+x)*3 = R,G,B).
  // Returns true if an active frame was rendered, false if cleared/idle.
  bool render(uint8_t mode, const DisplayAudioLevels &audio);
  const uint8_t *rgb() const { return frameRgb_; }

 private:
  void clearBuffer();
  void fillBuffer(uint32_t rgb);
  void fadeBuffer(uint8_t amount);
  void setPixel(uint8_t x, uint8_t y, uint32_t rgb);
  void setIndex(uint16_t index, uint32_t rgb);
  uint32_t nextRandom();

  void renderSparkle(const DisplayAudioLevels &audio);
  void renderPulse(const DisplayAudioLevels &audio);
  void renderWave(const DisplayAudioLevels &audio);
  void renderSpectrum(const DisplayAudioLevels &audio);

  uint8_t frameRgb_[node_protocol::FRAME_RGB_BYTES] = {};
  float spectrumHeights_[node_protocol::MATRIX_WIDTH] = {};
  uint8_t animationPhase_ = 0;
  uint32_t rngState_ = 0x13579BDFU;
};
