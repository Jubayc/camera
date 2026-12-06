#include "demosaic_common.h"
#include "raw_quality.h"

#include <android/log.h>

#include <array>
#include <chrono>
#include <thread>
#include <utility>

namespace rawcamera {
namespace {

// Independent implementation of the ratio-corrected Bayer interpolation stages.
constexpr float kEpsilon = 1.0e-6f;
constexpr int kMaxWorkers = 4;
constexpr int kMinRowsPerWorker = 64;

template <typename ProcessBand>
void forEachRowBand(int yStart, int yEnd, int maxWorkers, const ProcessBand& processBand) {
  const int rowCount = yEnd - yStart;
  const int workers = std::min(maxWorkers, std::max(1, rowCount / kMinRowsPerWorker));
  if (workers == 1) {
    processBand(yStart, yEnd);
    return;
  }

  const int rowsPerWorker = rowCount / workers;
  const int extraRows = rowCount % workers;
  const auto runBand = [&](int band) {
    const int first = yStart + band * rowsPerWorker + std::min(band, extraRows);
    const int last = first + rowsPerWorker + (band < extraRows ? 1 : 0);
    processBand(first, last);
  };

  std::array<std::thread, kMaxWorkers - 1> threads;
  int nextBand = 0;
  try {
    for (; nextBand < workers - 1; ++nextBand) {
      threads[nextBand] = std::thread(runBand, nextBand);
    }
  } catch (...) {
    // Finish unstarted bands on the caller if thread creation fails.
  }
  for (; nextBand < workers; ++nextBand) {
    runBand(nextBand);
  }
  for (auto& thread : threads) {
    if (thread.joinable()) thread.join();
  }
}

size_t pixelIndex(int x, int y, int width) {
  return static_cast<size_t>(y) * static_cast<size_t>(width) +
         static_cast<size_t>(x);
}

int clampCfaCoordinate(int coordinate, int length) {
  if (coordinate >= 0 && coordinate < length) return coordinate;
  if (length == 1) return 0;
  // Each Bayer phase repeats every two sites on both axes.
  const int parity = coordinate & 1;
  const int boundary = coordinate < 0 ? 0 : length - 2;
  return boundary + ((boundary ^ parity) & 1);
}

float sample(const std::vector<float>& image, int width, int height, int x, int y) {
  x = clampCfaCoordinate(x, width);
  y = clampCfaCoordinate(y, height);
  return image[pixelIndex(x, y, width)];
}

float localLowPass(const std::vector<float>& raw, int width, int height, int x, int y) {
  const float cardinal = sample(raw, width, height, x - 1, y) +
                         sample(raw, width, height, x + 1, y) +
                         sample(raw, width, height, x, y - 1) +
                         sample(raw, width, height, x, y + 1);
  const float diagonal = sample(raw, width, height, x - 1, y - 1) +
                         sample(raw, width, height, x + 1, y - 1) +
                         sample(raw, width, height, x - 1, y + 1) +
                         sample(raw, width, height, x + 1, y + 1);
  return sample(raw, width, height, x, y) + 0.5f * cardinal + 0.25f * diagonal;
}

float highPass(const std::vector<float>& raw, int width, int height, int x, int y,
               bool vertical) {
  const int dx = vertical ? 0 : 1;
  const int dy = vertical ? 1 : 0;
  return sample(raw, width, height, x - 3 * dx, y - 3 * dy) -
         sample(raw, width, height, x - dx, y - dy) -
         sample(raw, width, height, x + dx, y + dy) +
         sample(raw, width, height, x + 3 * dx, y + 3 * dy) -
         3.0f * (sample(raw, width, height, x - 2 * dx, y - 2 * dy) +
                 sample(raw, width, height, x + 2 * dx, y + 2 * dy)) +
         6.0f * sample(raw, width, height, x, y);
}

float horizontalPreference(const std::vector<float>& raw, int width, int height,
                           int x, int y) {
  float verticalVariation = 0.0f;
  float horizontalVariation = 0.0f;
  for (int offset = -1; offset <= 1; ++offset) {
    const float vertical = highPass(raw, width, height, x, y + offset, true);
    const float horizontal = highPass(raw, width, height, x + offset, y, false);
    verticalVariation += vertical * vertical;
    horizontalVariation += horizontal * horizontal;
  }
  return verticalVariation / (verticalVariation + horizontalVariation + kEpsilon);
}

float refinedPreference(const std::vector<float>& preferences, int width, int height,
                        int x, int y) {
  const float neighborhood = 0.25f * (
      sample(preferences, width, height, x - 1, y - 1) +
      sample(preferences, width, height, x + 1, y - 1) +
      sample(preferences, width, height, x - 1, y + 1) +
      sample(preferences, width, height, x + 1, y + 1));
  const float center = sample(preferences, width, height, x, y);
  return std::abs(0.5f - center) < std::abs(0.5f - neighborhood)
             ? neighborhood
             : center;
}


float weightedEstimate(float first, float second,
                       float firstGradient, float secondGradient) {
  const float sum = firstGradient + secondGradient;

  if (!(sum > 0.0f)) {
    return 0.5f * (first + second);
  }

  const float firstWeight = secondGradient / sum;

  return firstWeight * first +
         (1.0f - firstWeight) * second;
}


void interpolateGreenAtColorSites(const std::vector<float>& raw,
                                  const std::vector<float>& preferences,
                                  int width, int height, int cfaPattern,
                                  int yStart, int yEnd,
                                  std::vector<float>& green) {
  for (int y = yStart; y < yEnd; ++y) {
    for (int x = 0; x < width; ++x) {
      if (cfaPatternIndex(x, y, cfaPattern) == 1) continue;

      const float center = sample(raw, width, height, x, y);
      const float lowPass = localLowPass(raw, width, height, x, y);
      const float northLowPass = localLowPass(raw, width, height, x, y - 2);
      const float southLowPass = localLowPass(raw, width, height, x, y + 2);
      const float westLowPass = localLowPass(raw, width, height, x - 2, y);
      const float eastLowPass = localLowPass(raw, width, height, x + 2, y);

      const float northEstimate = sample(raw, width, height, x, y - 1) *
          (2.0f * lowPass) / (kEpsilon + lowPass + northLowPass);
      const float southEstimate = sample(raw, width, height, x, y + 1) *
          (2.0f * lowPass) / (kEpsilon + lowPass + southLowPass);
      const float westEstimate = sample(raw, width, height, x - 1, y) *
          (2.0f * lowPass) / (kEpsilon + lowPass + westLowPass);
      const float eastEstimate = sample(raw, width, height, x + 1, y) *
          (2.0f * lowPass) / (kEpsilon + lowPass + eastLowPass);

      const float northGradient = kEpsilon +
          std::abs(sample(raw, width, height, x, y - 1) - sample(raw, width, height, x, y + 1)) +
          std::abs(center - sample(raw, width, height, x, y - 2)) +
          std::abs(sample(raw, width, height, x, y - 1) - sample(raw, width, height, x, y - 3)) +
          std::abs(sample(raw, width, height, x, y - 2) - sample(raw, width, height, x, y - 4));
      const float southGradient = kEpsilon +
          std::abs(sample(raw, width, height, x, y - 1) - sample(raw, width, height, x, y + 1)) +
          std::abs(center - sample(raw, width, height, x, y + 2)) +
          std::abs(sample(raw, width, height, x, y + 1) - sample(raw, width, height, x, y + 3)) +
          std::abs(sample(raw, width, height, x, y + 2) - sample(raw, width, height, x, y + 4));
      const float westGradient = kEpsilon +
          std::abs(sample(raw, width, height, x - 1, y) - sample(raw, width, height, x + 1, y)) +
          std::abs(center - sample(raw, width, height, x - 2, y)) +
          std::abs(sample(raw, width, height, x - 1, y) - sample(raw, width, height, x - 3, y)) +
          std::abs(sample(raw, width, height, x - 2, y) - sample(raw, width, height, x - 4, y));
      const float eastGradient = kEpsilon +
          std::abs(sample(raw, width, height, x - 1, y) - sample(raw, width, height, x + 1, y)) +
          std::abs(center - sample(raw, width, height, x + 2, y)) +
          std::abs(sample(raw, width, height, x + 1, y) - sample(raw, width, height, x + 3, y)) +
          std::abs(sample(raw, width, height, x + 2, y) - sample(raw, width, height, x + 4, y));

      const float vertical = weightedEstimate(northEstimate, southEstimate,
                                              northGradient, southGradient);
      const float horizontal = weightedEstimate(westEstimate, eastEstimate,
                                                westGradient, eastGradient);
      const float direction = refinedPreference(preferences, width, height, x, y);
      green[pixelIndex(x, y, width)] = direction * horizontal +
                                       (1.0f - direction) * vertical;
    }
  }
}

void interpolateOppositeColors(const std::vector<float>& red,
                               const std::vector<float>& blue,
                               const std::vector<float>& green,
                               int width, int height, int cfaPattern,
                               int yStart, int yEnd,
                               std::vector<float>& outputRed,
                               std::vector<float>& outputBlue) {
  for (int y = yStart; y < yEnd; ++y) {
    for (int x = 0; x < width; ++x) {
      const int ownChannel = cfaPatternIndex(x, y, cfaPattern);
      if (ownChannel == 1) continue;
      const bool ownIsRed = ownChannel == 0;
      const std::vector<float>& target = ownIsRed ? blue : red;
      std::vector<float>& output = ownIsRed ? outputBlue : outputRed;
      const auto difference = [&](int sx, int sy) {
        return sample(target, width, height, sx, sy) -
               sample(green, width, height, sx, sy);
      };
      const float nw = difference(x - 1, y - 1);
      const float ne = difference(x + 1, y - 1);
      const float sw = difference(x - 1, y + 1);
      const float se = difference(x + 1, y + 1);
      const float nwGradient = kEpsilon +
          std::abs(sample(target, width, height, x - 1, y - 1) - sample(target, width, height, x + 1, y + 1)) +
          std::abs(sample(target, width, height, x - 1, y - 1) - sample(target, width, height, x - 3, y - 3)) +
          std::abs(sample(green, width, height, x, y) - sample(green, width, height, x - 2, y - 2));
      const float seGradient = kEpsilon +
          std::abs(sample(target, width, height, x - 1, y - 1) - sample(target, width, height, x + 1, y + 1)) +
          std::abs(sample(target, width, height, x + 1, y + 1) - sample(target, width, height, x + 3, y + 3)) +
          std::abs(sample(green, width, height, x, y) - sample(green, width, height, x + 2, y + 2));
      const float neGradient = kEpsilon +
          std::abs(sample(target, width, height, x + 1, y - 1) - sample(target, width, height, x - 1, y + 1)) +
          std::abs(sample(target, width, height, x + 1, y - 1) - sample(target, width, height, x + 3, y - 3)) +
          std::abs(sample(green, width, height, x, y) - sample(green, width, height, x + 2, y - 2));
      const float swGradient = kEpsilon +
          std::abs(sample(target, width, height, x + 1, y - 1) - sample(target, width, height, x - 1, y + 1)) +
          std::abs(sample(target, width, height, x - 1, y + 1) - sample(target, width, height, x - 3, y + 3)) +
          std::abs(sample(green, width, height, x, y) - sample(green, width, height, x - 2, y + 2));
      const float p = weightedEstimate(nw, se, nwGradient, seGradient);
      const float q = weightedEstimate(ne, sw, neGradient, swGradient);
      const float pVariation = nwGradient + seGradient;
      const float qVariation = neGradient + swGradient;
      const float pWeight = qVariation / (pVariation + qVariation + kEpsilon);
      output[pixelIndex(x, y, width)] = sample(green, width, height, x, y) +
                                        pWeight * p + (1.0f - pWeight) * q;
    }
  }
}

void interpolateColorsAtGreenSites(const std::vector<float>& green,
                                   int width, int height, int cfaPattern,
                                   int targetChannel, int yStart, int yEnd,
                                   std::vector<float>& channel) {
  for (int y = yStart; y < yEnd; ++y) {
    for (int x = 0; x < width; ++x) {
      if (cfaPatternIndex(x, y, cfaPattern) != 1) continue;

      float estimate = 0.0f;
      bool foundAxis = false;
      for (const auto& axis : {std::pair<int, int>{1, 0}, std::pair<int, int>{0, 1}}) {
        const int dx = axis.first;
        const int dy = axis.second;
        if (cfaPatternIndex(x - dx, y - dy, cfaPattern) != targetChannel ||
            cfaPatternIndex(x + dx, y + dy, cfaPattern) != targetChannel) {
          continue;
        }
        const float before = sample(channel, width, height, x - dx, y - dy) -
                             sample(green, width, height, x - dx, y - dy);
        const float after = sample(channel, width, height, x + dx, y + dy) -
                            sample(green, width, height, x + dx, y + dy);
        const float beforeGradient = kEpsilon +
            std::abs(sample(green, width, height, x, y) - sample(green, width, height, x - 2 * dx, y - 2 * dy)) +
            std::abs(sample(channel, width, height, x - dx, y - dy) - sample(channel, width, height, x + dx, y + dy)) +
            std::abs(sample(channel, width, height, x - dx, y - dy) - sample(channel, width, height, x - 3 * dx, y - 3 * dy));
        const float afterGradient = kEpsilon +
            std::abs(sample(green, width, height, x, y) - sample(green, width, height, x + 2 * dx, y + 2 * dy)) +
            std::abs(sample(channel, width, height, x - dx, y - dy) - sample(channel, width, height, x + dx, y + dy)) +
            std::abs(sample(channel, width, height, x + dx, y + dy) - sample(channel, width, height, x + 3 * dx, y + 3 * dy));
        estimate = sample(green, width, height, x, y) +
                   weightedEstimate(before, after, beforeGradient, afterGradient);
        foundAxis = true;
        break;
      }
      if (foundAxis) channel[pixelIndex(x, y, width)] = estimate;
    }
  }
}

}  // namespace

void demosaic_rcd(const float* raw, int width, int height, int cfaPattern,
                  float* rgb, int stride) {
  if (raw == nullptr || rgb == nullptr || width <= 0 || height <= 0 ||
      stride < width * 3) {
    return;
  }

  const size_t count = static_cast<size_t>(width) * static_cast<size_t>(height);
  const int maxWorkers = static_cast<int>(
      std::clamp(std::thread::hardware_concurrency(), 1U, static_cast<unsigned>(kMaxWorkers)));
  using Clock = std::chrono::steady_clock;
  const auto allocationStarted = Clock::now();
  std::vector<float> mosaic(raw, raw + count);
  std::vector<float> red(count, 0.0f);
  std::vector<float> green(count, 0.0f);
  std::vector<float> blue(count, 0.0f);
  std::vector<float> preferences(count, 0.5f);

  const auto preferencesStarted = Clock::now();
  forEachRowBand(0, height, maxWorkers, [&](int yStart, int yEnd) {
    for (int y = yStart; y < yEnd; ++y) {
      for (int x = 0; x < width; ++x) {
        const size_t index = pixelIndex(x, y, width);
        const float value = mosaic[index];
        switch (cfaPatternIndex(x, y, cfaPattern)) {
          case 0: red[index] = value; break;
          case 1: green[index] = value; break;
          case 2: blue[index] = value; break;
        }
        preferences[index] = horizontalPreference(mosaic, width, height, x, y);
      }
    }
  });

  const auto greenStarted = Clock::now();
  forEachRowBand(0, height, maxWorkers, [&](int yStart, int yEnd) {
    interpolateGreenAtColorSites(mosaic, preferences, width, height, cfaPattern,
                                 yStart, yEnd, green);
  });
  const auto copiesStarted = Clock::now();
  std::vector<float> outputRed = red;
  std::vector<float> outputBlue = blue;
  const auto oppositeColorsStarted = Clock::now();
  forEachRowBand(0, height, maxWorkers, [&](int yStart, int yEnd) {
    interpolateOppositeColors(red, blue, green, width, height, cfaPattern,
                              yStart, yEnd, outputRed, outputBlue);
  });
  const auto colorsAtGreenStarted = Clock::now();
  const auto colorsAtGreenBand = [&](int yStart, int yEnd) {
    interpolateColorsAtGreenSites(green, width, height, cfaPattern, 0, yStart, yEnd, outputRed);
    interpolateColorsAtGreenSites(green, width, height, cfaPattern, 2, yStart, yEnd, outputBlue);
  };
  // Phase-preserving reads do not depend on other green sites being written.
  forEachRowBand(0, height, maxWorkers, colorsAtGreenBand);

  const auto rgbPackStarted = Clock::now();
  forEachRowBand(0, height, maxWorkers, [&](int yStart, int yEnd) {
    for (int y = yStart; y < yEnd; ++y) {
      for (int x = 0; x < width; ++x) {
        const size_t source = pixelIndex(x, y, width);
        const size_t destination = static_cast<size_t>(y) * static_cast<size_t>(stride) +
                                   static_cast<size_t>(x) * 3U;
        rgb[destination] = outputRed[source];
        rgb[destination + 1] = green[source];
        rgb[destination + 2] = outputBlue[source];
      }
    }
  });
  const auto rgbPackFinished = Clock::now();
  const auto milliseconds = [](Clock::duration elapsed) {
    return std::chrono::duration<double, std::milli>(elapsed).count();
  };
  __android_log_print(
      ANDROID_LOG_DEBUG, "RAW_TIMING",
      "demosaic_rcd_passes width=%d height=%d "
      "initial_allocation_and_copy_ms=%.3f output_allocation_and_copy_ms=%.3f "
      "preferences_ms=%.3f interpolate_green_ms=%.3f interpolate_opposite_colors_ms=%.3f "
      "interpolate_colors_at_green_ms=%.3f pack_rgb_ms=%.3f",
      width, height,
      milliseconds(preferencesStarted - allocationStarted),
      milliseconds(oppositeColorsStarted - copiesStarted),
      milliseconds(greenStarted - preferencesStarted),
      milliseconds(copiesStarted - greenStarted),
      milliseconds(colorsAtGreenStarted - oppositeColorsStarted),
      milliseconds(rgbPackStarted - colorsAtGreenStarted),
      milliseconds(rgbPackFinished - rgbPackStarted));
}

void quality::reportRcd(const Context& context, const float* mosaic, const float* pixels,
                        int width, int height, int cfa) {
  const auto start = Clock::now();
  const auto readMosaic = [&](int x, int y) {
    const float value = mosaic[static_cast<size_t>(y) * width + x];
    return Sample{value, 0, value >= 1.0f, value <= 0.0f};
  };
  const auto wb = measure<1>(width, height, cfa, [&](int x, int y) { return std::array{readMosaic(x, y)}; });
  report(context, "post_wb_green", wb[0]);
  reportBayerBounds(context, "post_wb_bayer_bounds", -1, width, height, readMosaic);
  report(context, "post_rcd", measureRgb(pixels, width, height));
  overhead(context, "rcd_diagnostics", start);
}

}  // namespace rawcamera
