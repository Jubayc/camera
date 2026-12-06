#pragma once

#include "demosaic_common.h"

#include <android/log.h>

#include <array>
#include <chrono>
#include <limits>

namespace rawcamera::quality {

using Clock = std::chrono::steady_clock;
inline constexpr char kTag[] = "RAW_QUALITY";

struct Context {
  int64_t burst = 0;
  const char* variant = "BURST";
};

inline long long id(int64_t burst) { return static_cast<long long>(burst); }

inline void overhead(const Context& context, const char* stage, Clock::time_point start, int frame = -1) {
  const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  __android_log_print(ANDROID_LOG_DEBUG, kTag, "burst=%lld variant=%s stage=%s frame=%d overhead_ms=%.3f",
                      id(context.burst), context.variant, stage, frame, ms);
}

struct Sample {
  double signal;
  double variance = 0;
  bool high = false;
  bool low = false;
};

inline Sample rgb(float r, float g, float b) {
  return {0.2126 * r + 0.7152 * g + 0.0722 * b, 0,
          std::max({r, g, b}) >= 1.0f, std::min({r, g, b}) <= 0.0f};
}

inline bool center(int x, int y, int width, int height) {
  return x >= width / 4 && x < width - width / 4 && y >= height / 4 && y < height - height / 4;
}

struct Metrics {
  double signal = 0, gradient = 0, highFrequency = 0, coarse = 0;
  double gradientNoise = 0, highFrequencyNoise = 0, coarseNoise = 0;
  size_t count = 0, high = 0, low = 0;

  void add(const std::array<Sample, 9>& p) {
    const auto square = [](double x) { return x * x; };
    const auto& c = p[0];
    signal += c.signal;
    for (int axis = 0; axis < 2; ++axis) {
      const auto& a = p[1 + 2 * axis];
      const auto& b = p[2 + 2 * axis];
      const auto& farA = p[5 + 2 * axis];
      const auto& farB = p[6 + 2 * axis];
      gradient += square(a.signal - b.signal);
      highFrequency += square(a.signal + b.signal - 2 * c.signal);
      coarse += square(farA.signal - farB.signal);
      gradientNoise += a.variance + b.variance;
      highFrequencyNoise += a.variance + b.variance + 4 * c.variance;
      coarseNoise += farA.variance + farB.variance;
    }
    ++count;
    high += c.high;
    low += c.low;
  }
};

struct Regions {
  Metrics full, middle;
};

// Each stage receives the same stencil. Bayer mode samples the two green
// phases separately; all offsets preserve both Bayer coordinates.
template <size_t Stages, typename Read>
std::array<Regions, Stages> measure(int width, int height, int cfa, Read read) {
  constexpr std::array<int, 9> offsetsX{0, -2, 2, 0, 0, -6, 6, 0, 0};
  constexpr std::array<int, 9> offsetsY{0, 0, 0, -2, 2, 0, 0, -6, 6};
  const bool bayer = cfa >= 0;
  const int phases = bayer ? 4 : 1;
  const int stride = (std::max(width, height) / 384) * 2 + (bayer ? 2 : 1);
  std::array<Regions, Stages> output{};
  for (int y = 6; y < height - 6 - static_cast<int>(bayer); y += stride) {
    for (int x = 6; x < width - 6 - static_cast<int>(bayer); x += stride) {
      for (int phase = 0; phase < phases; ++phase) {
        const int px = x + (phase & 1), py = y + (phase >> 1);
        if (bayer && cfaPatternIndex(px, py, cfa) != 1) continue;
        std::array<std::array<Sample, 9>, Stages> stencils{};
        for (size_t i = 0; i < offsetsX.size(); ++i) {
          const auto samples = read(px + offsetsX[i], py + offsetsY[i]);
          for (size_t s = 0; s < Stages; ++s) stencils[s][i] = samples[s];
        }
        for (size_t s = 0; s < Stages; ++s) {
          const auto& stencil = stencils[s];
          if (!std::all_of(stencil.begin(), stencil.end(), [](const Sample& p) {
                return std::isfinite(p.signal);
              })) continue;
          output[s].full.add(stencil);
          if (center(px, py, width, height)) output[s].middle.add(stencil);
        }
      }
    }
  }
  return output;
}

inline void report(const Context& context, const char* stage, const Regions& regions,
                   int frame = -1, const char* noise = "none") {
  const double unknown = std::numeric_limits<double>::quiet_NaN();
  const auto emit = [&](const char* region, const Metrics& m) {
    const double n = static_cast<double>(m.count);
    const auto rms = [&](double energy) { return n ? std::sqrt(std::max(0.0, energy) / (2 * n)) : unknown; };
    const double mean = n ? m.signal / n : unknown;
    const double grad = rms(m.gradient - m.gradientNoise);
    const double hf = rms(m.highFrequency - m.highFrequencyNoise);
    const double coarse = rms(m.coarse - m.coarseNoise);
    __android_log_print(ANDROID_LOG_DEBUG, kTag,
        "burst=%lld variant=%s stage=%s frame=%d region=%s samples=%zu noise=%s "
        "mean=%.7g grad_rms=%.7g hf_rms=%.7g coarse_rms=%.7g grad_obs_rms=%.7g hf_obs_rms=%.7g "
        "grad_noise_rms=%.7g hf_noise_rms=%.7g "
        "grad_over_mean=%.7g hf_over_coarse=%.7g high_pct=%.5f low_pct=%.5f",
        id(context.burst), context.variant, stage, frame, region, m.count, noise, mean, grad, hf, coarse,
        rms(m.gradient), rms(m.highFrequency), rms(m.gradientNoise), rms(m.highFrequencyNoise),
        mean > 0 ? grad / mean : unknown, coarse > 0 ? hf / coarse : unknown,
        n ? 100.0 * m.high / n : unknown, n ? 100.0 * m.low / n : unknown);
  };
  emit("full", regions.full);
  emit("center50", regions.middle);
}

inline Regions measureRgb(const float* pixels, int width, int height) {
  return measure<1>(width, height, -1, [&](int x, int y) {
    const auto* p = pixels + (static_cast<size_t>(y) * width + x) * 3;
    return std::array{rgb(p[0], p[1], p[2])};
  })[0];
}

template <typename Read>
void reportBayerBounds(const Context& context, const char* stage, int frame, int width, int height,
                       Read read) {
  const int stride = (std::max(width, height) / 384) * 2 + 1;
  std::array<Metrics, 2> regions{};
  const auto add = [](Metrics& m, const Sample& p) {
    ++m.count;
    m.high += p.high;
    m.low += p.low;
  };
  for (int y = stride / 2; y < height; y += stride) {
    for (int x = stride / 2; x < width; x += stride) {
      const auto p = read(x, y);
      if (!std::isfinite(p.signal)) continue;
      add(regions[0], p);
      if (center(x, y, width, height)) add(regions[1], p);
    }
  }
  for (size_t r = 0; r < regions.size(); ++r) {
    const auto& m = regions[r];
    const double n = static_cast<double>(m.count);
    const double unknown = std::numeric_limits<double>::quiet_NaN();
    __android_log_print(ANDROID_LOG_DEBUG, kTag,
        "burst=%lld variant=%s stage=%s frame=%d region=%s samples=%zu high_pct=%.5f low_pct=%.5f",
        id(context.burst), context.variant, stage, frame, r == 0 ? "full" : "center50", m.count,
        n ? 100.0 * m.high / n : unknown, n ? 100.0 * m.low / n : unknown);
  }
}

void reportRcd(const Context& context, const float* mosaic, const float* pixels,
               int width, int height, int cfa);

}  // namespace rawcamera::quality
