#pragma once

#include "demosaic_common.h"

#include <array>
#include <cstddef>
#include <cstring>

namespace rawcamera::sr {

struct Frame {
  const uint8_t* data;
  int width, height, rowStride, pixelStride;

  uint16_t at(int x, int y) const {
    uint16_t value;
    std::memcpy(&value, data + static_cast<size_t>(y) * rowStride +
                        static_cast<size_t>(x) * pixelStride, sizeof(value));
    return value;
  }
};

struct Calibration {
  int cfa;  // demosaic_common.h ordering
  float black, white;
  std::array<float, 4> gain;  // R, green even row, green odd row, B
  // Variance in normalized, pre-WB units: shot * signal + read, same order as gain.
  std::array<float, 4> shot, read;

  int channel(int x, int y) const {
    return cfaPatternIndex(x, y, cfa);
  }
  int gainIndex(int x, int y) const {
    int c = channel(x, y);
    return c == 1 ? 1 + (y & 1) : (c == 2 ? 3 : 0);
  }
  float normalized(uint16_t dn) const {
    return std::clamp((static_cast<float>(dn) - black) / (white - black), 0.0f, 1.0f);
  }
};

// Sensor pixels; source position = reference position + (dx, dy).
struct Motion { float dx, dy, confidence; };
struct Field {
  int columns, rows, step;
  std::vector<Motion> tiles;
  Motion at(float x, float y) const;
};

int selectReference(const std::vector<Frame>& frames, int64_t qualityBurst = 0);
bool estimateNoise(const Frame& frame, Calibration& calibration);
std::vector<Field> alignBurst(const std::vector<Frame>& frames, int reference,
                              const Calibration& calibration, int64_t qualityBurst = 0);

struct MergeStats {
  // Average effective RGB mixing fraction per frame including reference fallback.
  std::vector<double> fraction;
  size_t fallbackPixels = 0;
};

// rgb initially contains the white-balanced RCD reference and is updated in place.
MergeStats reconstruct(const std::vector<Frame>& frames, int reference,
                       const Calibration& calibration, const std::vector<Field>& fields,
                       float* rgb, int64_t qualityBurst = 0);

}  // namespace rawcamera::sr
