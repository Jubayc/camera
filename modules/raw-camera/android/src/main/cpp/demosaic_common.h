#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace rawcamera {

enum class DemosaicMethod {
  RCD,
};

inline float clampf(float value, float minValue, float maxValue) {
  return std::max(minValue, std::min(value, maxValue));
}

inline uint16_t clampu16(int value) {
  return static_cast<uint16_t>(std::max(0, std::min(65535, value)));
}

inline int cfaPatternIndex(int x, int y, int cfaPattern) {
  const bool evenX = (x & 1) == 0;
  const bool evenY = (y & 1) == 0;
  switch (cfaPattern) {
    case 0: // RGGB
      return (evenY && evenX) ? 0 : (evenY && !evenX) ? 1 : (!evenY && evenX) ? 1 : 2;
    case 1: // GRBG
      return (evenY && evenX) ? 1 : (evenY && !evenX) ? 0 : (!evenY && evenX) ? 2 : 1;
    case 2: // GBRG
      return (evenY && evenX) ? 1 : (evenY && !evenX) ? 2 : (!evenY && evenX) ? 0 : 1;
    case 3: // BGGR
      return (evenY && evenX) ? 2 : (evenY && !evenX) ? 1 : (!evenY && evenX) ? 1 : 0;
    default:
      return (evenY && evenX) ? 0 : (evenY && !evenX) ? 1 : (!evenY && evenX) ? 1 : 2;
  }
}

inline int sensorColorFilterArrangementToCfa(int sensorPattern) {
  switch (sensorPattern) {
    case 0x1: // SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_RGGB
      return 0;
    case 0x2: // GRBG
      return 1;
    case 0x3: // GBRG
      return 2;
    case 0x4: // BGGR
      return 3;
    default:
      return 0;
  }
}

void demosaic_rcd(const float* raw, int width, int height, int cfaPattern,
                  float* rgb, int stride);

}  // namespace rawcamera
