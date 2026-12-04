#include "demosaic_common.h"

namespace rawcamera {

void demosaic_bilinear(const uint16_t* raw, int width, int height, int cfaPattern,
                       float* rgb, int stride) {
  (void)stride;
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const int idx = (y * width + x) * 3;
      const int channel = cfaPatternIndex(x, y, cfaPattern);
      const int pos = y * width + x;
      const float center = static_cast<float>(raw[pos]);
      float r = 0.0f;
      float g = 0.0f;
      float b = 0.0f;

      if (channel == 0) {
        r = center;
        g = (x > 0 && x + 1 < width ? (raw[pos - 1] + raw[pos + 1]) * 0.5f : center);
        b = (y > 0 && y + 1 < height ? (raw[(y - 1) * width + x] + raw[(y + 1) * width + x]) * 0.5f : center);
      } else if (channel == 1) {
        g = center;
        r = (y > 0 ? (raw[(y - 1) * width + x] + raw[(y + 1) * width + x]) * 0.5f : center);
        b = (x > 0 ? (raw[y * width + x - 1] + raw[y * width + x + 1]) * 0.5f : center);
      } else {
        b = center;
        g = (x > 0 && x + 1 < width ? (raw[pos - 1] + raw[pos + 1]) * 0.5f : center);
        r = (y > 0 && y + 1 < height ? (raw[(y - 1) * width + x] + raw[(y + 1) * width + x]) * 0.5f : center);
      }

      rgb[idx + 0] = r;
      rgb[idx + 1] = g;
      rgb[idx + 2] = b;
    }
  }
}

}  // namespace rawcamera
