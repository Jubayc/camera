#include "super_res.h"

namespace rawcamera::sr {
namespace {

float median(std::vector<float>& values) {
  auto mid = values.begin() + values.size() / 2;
  std::nth_element(values.begin(), mid, values.end());
  return *mid;
}

struct Bin {
  std::vector<float> absoluteResiduals;
  double signalSum = 0.0;
};

}  // namespace

bool estimateNoise(const Frame& frame, Calibration& calibration) {
  // The same-phase 2x2 diagonal Haar coefficient rejects affine intensity ramps.
  // Its squared filter norm is 1, so its variance on a flat patch is the sensor variance.
  constexpr int bins = 16;
  std::array<std::array<Bin, bins>, 4> samples;
  const int step = 2 * std::max(2, std::min(frame.width, frame.height) / 400);
  for (int by = 0; by + 3 < frame.height; by += step) {
    const int offset = 2 * ((by / step) % (step / 2));
    for (int bx = offset; bx + 3 < frame.width; bx += step) {
      for (int y = by; y < by + 2; ++y) {
        for (int x = bx; x < bx + 2; ++x) {
          float p[] = {static_cast<float>(frame.at(x, y)), static_cast<float>(frame.at(x + 2, y)),
                       static_cast<float>(frame.at(x, y + 2)), static_cast<float>(frame.at(x + 2, y + 2))};
          if (*std::min_element(p, p + 4) <= calibration.black ||
              *std::max_element(p, p + 4) >= calibration.white) continue;
          const float range = calibration.white - calibration.black;
          const float signal = ((p[0] + p[1] + p[2] + p[3]) * 0.25f - calibration.black) / range;
          Bin& bin = samples[calibration.gainIndex(x, y)][std::min(bins - 1, int(signal * bins))];
          bin.signalSum += signal;
          bin.absoluteResiduals.push_back(std::abs(p[0] - p[1] - p[2] + p[3]) / (2 * range));
        }
      }
    }
  }
  const float quantization = 1.0f / (12 * std::pow(calibration.white - calibration.black, 2));
  for (int c = 0; c < 4; ++c) {
    std::vector<float> levels, variances, slopes, intercepts;
    for (auto& bin : samples[c]) {
      if (bin.absoluteResiduals.size() < 32) continue;
      levels.push_back(static_cast<float>(bin.signalSum / bin.absoluteResiduals.size()));
      const float sigma = 1.4826f * median(bin.absoluteResiduals);
      variances.push_back(sigma * sigma);
    }
    if (levels.empty()) return false;
    for (size_t i = 0; i < levels.size(); ++i) {
      for (size_t j = i + 1; j < levels.size(); ++j) {
        if (levels[j] - levels[i] >= 0.1f)
          slopes.push_back((variances[j] - variances[i]) / (levels[j] - levels[i]));
      }
    }
    calibration.shot[c] = slopes.empty() ? 0.0f : std::max(0.0f, median(slopes));
    for (size_t i = 0; i < levels.size(); ++i)
      intercepts.push_back(variances[i] - calibration.shot[c] * levels[i]);
    calibration.read[c] = std::max(quantization, median(intercepts));
  }
  return true;
}

}  // namespace rawcamera::sr
