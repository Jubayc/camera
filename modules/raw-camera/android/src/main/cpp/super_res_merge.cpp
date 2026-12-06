#include "super_res.h"
#include "raw_quality.h"

#include <stdexcept>
#include <system_error>
#include <thread>

namespace rawcamera::sr {
namespace {

using Color = std::array<float, 3>;
using PackedColor = std::array<uint16_t, 3>;
using Tables = std::array<std::vector<float>, 4>;

struct Kernel { float xx, xy, yy; };  // Entries of the inverse spatial covariance.

constexpr float kPack = 65535.0f;
constexpr float kCutoff = 9.0f;
constexpr int kExpBins = 1024;
using ExpTable = std::array<float, kExpBins + 1>;

float unit(float x) { return std::clamp(x, 0.0f, 1.0f); }

float variance(const Calibration& cal, int channel, float balanced) {
  const float gain = cal.gain[channel];
  const float range = cal.white - cal.black;
  const float quantization = 1.0f / (12.0f * range * range);
  return std::max(1.0e-12f, gain * (cal.shot[channel] * balanced +
                           gain * std::max(cal.read[channel], quantization)));
}

struct Bayer {
  int last;
  std::array<int, 4> color, gain;
  Tables table;

  explicit Bayer(const Calibration& cal)
      : last(std::clamp(static_cast<int>(std::ceil(cal.white)), 1, 65535)) {
    for (int p = 0; p < 4; ++p) {
      color[p] = cal.channel(p & 1, p >> 1);
      gain[p] = cal.gainIndex(p & 1, p >> 1);
      auto& values = table[p];
      values.resize(last + 1);
      for (int dn = 0; dn <= last; ++dn)
        values[dn] = std::min(1.0f, cal.normalized(static_cast<uint16_t>(dn)) * cal.gain[gain[p]]);
    }
  }

  float sample(const Frame& frame, int x, int y, int parity) const {
    return table[parity][std::min(last, static_cast<int>(frame.at(x, y)))];
  }
};

struct GridPoint {
  int x, y, nextX, nextY;
  float fx, fy;
};

GridPoint guidePoint(float x, float y, int w, int h) {
  // Guide texels are centered on quads, at (2i + 0.5, 2j + 0.5) sensor pixels.
  const float gx = std::clamp((x - 0.5f) * 0.5f, 0.0f, float(w - 1));
  const float gy = std::clamp((y - 0.5f) * 0.5f, 0.0f, float(h - 1));
  const int ix = static_cast<int>(gx), iy = static_cast<int>(gy);
  return {ix, iy, std::min(w - 1, ix + 1), std::min(h - 1, iy + 1), gx - ix, gy - iy};
}

template<typename Get>
float interpolate(const GridPoint& p, int w, Get get) {
  const float a = get(p.y * w + p.x);
  const float b = get(p.y * w + p.nextX);
  const float c = get(p.nextY * w + p.x);
  const float d = get(p.nextY * w + p.nextX);
  const float top = a + p.fx * (b - a);
  return top + p.fy * (c + p.fx * (d - c) - top);
}

// Binomial 3x3 statistics of same-color quad samples; only three input rows are resident.
std::vector<PackedColor> makeGuide(const Frame& frame, const Bayer& bayer,
                                   std::vector<PackedColor>* spread) {
  const int w = frame.width / 2, h = frame.height / 2;
  std::vector<PackedColor> means(static_cast<size_t>(w) * h);
  if (spread) spread->resize(means.size());
  std::array<std::vector<Color>, 3> rows;
  for (auto& row : rows) row.resize(w);
  auto loadRow = [&](int gy, std::vector<Color>& row) {
    for (int gx = 0; gx < w; ++gx) {
      Color c{};
      for (int p = 0; p < 4; ++p)
        c[bayer.color[p]] += bayer.sample(frame, 2 * gx + (p & 1), 2 * gy + (p >> 1), p);
      c[1] *= 0.5f;
      row[gx] = c;
    }
  };
  loadRow(0, rows[1]);
  rows[0] = rows[1];
  for (int y = 0; y < h; ++y) {
    loadRow(std::min(y + 1, h - 1), rows[2]);
    for (int x = 0; x < w; ++x) {
      Color mean{}, second{};
      for (int j = 0; j < 3; ++j) {
        for (int i = -1; i <= 1; ++i) {
          const Color& c = rows[j][std::clamp(x + i, 0, w - 1)];
          const float weight = ((i == 0 ? 2 : 1) * (j == 1 ? 2 : 1)) / 16.0f;
          for (int k = 0; k < 3; ++k) {
            mean[k] += weight * c[k];
            if (spread) second[k] += weight * c[k] * c[k];
          }
        }
      }
      const size_t idx = static_cast<size_t>(y) * w + x;
      for (int c = 0; c < 3; ++c) {
        means[idx][c] = static_cast<uint16_t>(unit(mean[c]) * kPack + 0.5f);
        if (spread) {
          const float sd = std::sqrt(std::max(0.0f, second[c] - mean[c] * mean[c]));
          (*spread)[idx][c] = static_cast<uint16_t>(unit(sd) * kPack + 0.5f);
        }
      }
    }
    rows[0].swap(rows[1]);
    rows[1].swap(rows[2]);
  }
  return means;
}

float colorVariance(const Calibration& cal, int c, float value) {
  if (c == 1) return 0.25f * (variance(cal, 1, value) + variance(cal, 2, value));
  return variance(cal, c == 0 ? 0 : 3, value);
}

std::vector<uint8_t> confidenceMap(const Frame& source, const Bayer& bayer, const Calibration& cal,
                                   const Field& flow, const std::vector<PackedColor>& base,
                                   const std::vector<PackedColor>& spread) {
  const int w = source.width / 2, h = source.height / 2;
  std::vector<uint8_t> weights(base.size());
  {
    const auto other = makeGuide(source, bayer, nullptr);
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        const int idx = y * w + x;
        const float qx = 2 * x + 0.5f, qy = 2 * y + 0.5f;
        const Motion m = flow.at(qx, qy);
        const float sx = qx + m.dx, sy = qy + m.dy;
        if (!(m.confidence > 0) || sx < 0 || sx > source.width - 1 ||
            sy < 0 || sy > source.height - 1) continue;
        const GridPoint p = guidePoint(sx, sy, w, h);
        float worst = 0;
        for (int c = 0; c < 3; ++c) {
          const float a = base[idx][c] / kPack;
          const float b = interpolate(p, w, [&](int i) { return other[i][c]; }) / kPack;
          const float sd = spread[idx][c] / kPack;
          // Two independently filtered guides: sum of squared binomial weights is 36/256.
          const float v = (36.0f / 256.0f) * (colorVariance(cal, c, a) + colorVariance(cal, c, b));
          // Allow a fraction of local detail to vary with CFA phase and residual shift.
          const float tolerance = 16.0f * v + 0.75f * sd * sd + 4.0f / (kPack * kPack);
          worst = std::max(worst, (a - b) * (a - b) / tolerance);
        }
        const float u = unit(1.0f - worst);
        weights[idx] = static_cast<uint8_t>(255.0f * unit(m.confidence) * u * u + 0.5f);
      }
    }
  }
  // Erode by one Bayer cell before interpolation so a foreground boundary cannot lend
  // support to source samples on its occluded side.
  std::vector<uint8_t> eroded(weights.size());
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      uint8_t low = 255;
      for (int j = std::max(0, y - 1); j <= std::min(h - 1, y + 1); ++j)
        for (int i = std::max(0, x - 1); i <= std::min(w - 1, x + 1); ++i)
          low = std::min(low, weights[j * w + i]);
      eroded[y * w + x] = low;
    }
  }
  return eroded;
}

std::vector<Kernel> makeKernels(const Frame& ref, const Calibration& cal,
                                const std::vector<PackedColor>& means, const float* rgb) {
  const int w = ref.width / 2, h = ref.height / 2;
  std::vector<Kernel> result(means.size());
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const int i = y * w + x;
      float xx = 0, xy = 0, yy = 0, noise = 0;
      for (int p = 0; p < 4; ++p) {
        int sx = 2*x + (p & 1), sy = 2*y + (p >> 1);
        const float* center = rgb + (static_cast<size_t>(sy) * ref.width + sx) * 3;
        const float* right = sx + 1 < ref.width ? center + 3 : center;
        const float* below = sy + 1 < ref.height ? center + ref.width * 3 : center;
        for (int c = 0; c < 3; ++c) {
          const float dx = right[c] - center[c], dy = below[c] - center[c];
          xx += dx * dx;
          xy += dx * dy;
          yy += dy * dy;
        }
      }
      for (int c = 0; c < 3; ++c) noise += colorVariance(cal, c, means[i][c] / kPack);
      const float gap = std::hypot(xx - yy, 2.0f * xy);
      const float trace = xx + yy;
      const float largest = (trace + gap) * 0.5f;
      const float excess = std::max(0.0f, largest - 5.0f * noise);
      const float detail = excess / (excess + 6.0f * noise + 1e-8f);
      const float coherent = detail * gap / (trace + 4.0f * noise + 1e-8f);
      const float normal = 0.96f - 0.50f * detail - 0.12f * coherent;
      const float tangent = 0.96f - 0.50f * detail + 0.65f * coherent;
      const float bn = 1.0f / (normal * normal), bt = 1.0f / (tangent * tangent);
      // Spectral projector onto the dominant RGB gradient direction.
      const float scale = (bn - bt) / std::max(gap, 1e-15f);
      result[i] = {0.5f * (bn + bt + scale * (xx - yy)), scale * xy,
                   0.5f * (bn + bt - scale * (xx - yy))};
    }
  }
  return result;
}

struct Accumulator {
  Color values{}, weights{}, nearest{};
};

Color accumulate(const Frame& frame, float sx, float sy, float confidence,
                 const Kernel& kernel, const Bayer& bayer, const Color& parityPrecision,
                 const ExpTable& gaussian, Accumulator& sum) {
  Color mass{};
  if (sx < 0 || sx > frame.width - 1 || sy < 0 || sy > frame.height - 1) return mass;
  const int cx = static_cast<int>(sx + 0.5f), cy = static_cast<int>(sy + 0.5f);
  for (int y = std::max(0, cy - 2); y <= std::min(frame.height - 1, cy + 2); ++y) {
    const float dy = y - sy;
    const float cross = 2 * kernel.xy * dy, row = kernel.yy * dy * dy;
    for (int x = std::max(0, cx - 2); x <= std::min(frame.width - 1, cx + 2); ++x) {
      const float dx = x - sx;
      const float distance = dx * (kernel.xx * dx + cross) + row;
      if (distance >= kCutoff) continue;
      const int bin = std::clamp(static_cast<int>(distance * (kExpBins / kCutoff) + 0.5f), 0, kExpBins);
      const int p = (y & 1) * 2 + (x & 1), c = bayer.color[p];
      const float support = confidence * gaussian[bin];
      const float weight = support * (c == 1 ? parityPrecision[1 + (y & 1)] : 1.0f);
      sum.values[c] += weight * bayer.sample(frame, x, y, p);
      mass[c] += weight;
      sum.nearest[c] = std::max(sum.nearest[c], support);
    }
  }
  for (int c = 0; c < 3; ++c) sum.weights[c] += mass[c];
  return mass;
}

}  // namespace

MergeStats reconstruct(const std::vector<Frame>& frames, int reference, const Calibration& cal,
                       const std::vector<Field>& fields, float* rgb, int64_t qualityBurst) {
  if (!rgb || reference < 0 || static_cast<size_t>(reference) >= frames.size() ||
      fields.size() != frames.size() || !(cal.white > cal.black))
    throw std::invalid_argument("Invalid burst reconstruction inputs");
  const Frame& base = frames[reference];
  const int w = base.width / 2, h = base.height / 2;
  for (const Frame& f : frames) {
    if (!f.data || f.width != base.width || f.height != base.height ||
        f.width < 1 || f.height < 1 || f.pixelStride < 2 ||
        f.rowStride < static_cast<int64_t>(f.width - 1) * f.pixelStride + 2)
      throw std::invalid_argument("Invalid burst frame layout");
  }
  MergeStats stats{std::vector<double>(frames.size()), 0};
  const size_t pixels = static_cast<size_t>(base.width) * base.height;
  const quality::Context context{qualityBurst, "SUPER_RES_RAW"};
  const auto reportDetails = [&](const char* stage) {
    const auto start = quality::Clock::now();
    quality::report(context, stage, quality::measureRgb(rgb, base.width, base.height), reference);
    quality::overhead(context, stage, start);
  };
  const auto reportResult = [&]() {
    reportDetails("post_reconstruction");
    const auto start = quality::Clock::now();
    __android_log_print(ANDROID_LOG_DEBUG, quality::kTag,
        "burst=%lld variant=%s stage=reconstruction reference=%d fallback_pixels=%zu pixels=%zu rcd_fallback_pct=%.4f",
        quality::id(qualityBurst), context.variant, reference, stats.fallbackPixels, pixels,
        100.0 * stats.fallbackPixels / pixels);
    for (size_t i = 0; i < stats.fraction.size(); ++i) {
      __android_log_print(ANDROID_LOG_DEBUG, quality::kTag,
          "burst=%lld variant=%s stage=contribution frame=%zu reference=%d effective_pct=%.5f",
          quality::id(qualityBurst), context.variant, i, reference, 100.0 * stats.fraction[i]);
    }
    quality::overhead(context, "reconstruction_logging", start);
  };
  if (qualityBurst) reportDetails("pre_reconstruction");
  if (frames.size() == 1 || w == 0 || h == 0) {
    stats.fraction[reference] = 1.0;
    stats.fallbackPixels = pixels;
    if (qualityBurst) reportResult();
    return stats;
  }
  const Bayer bayer(cal);
  std::vector<std::vector<uint8_t>> confidences(frames.size());
  std::vector<Kernel> kernels;
  {
    std::vector<PackedColor> spread;
    const auto means = makeGuide(base, bayer, &spread);
    for (size_t f = 0; f < frames.size(); ++f)
      if (static_cast<int>(f) != reference)
        confidences[f] = confidenceMap(frames[f], bayer, cal, fields[f], means, spread);
    kernels = makeKernels(base, cal, means, rgb);
  }
  ExpTable gaussian;
  for (int j = 0; j <= kExpBins; ++j) gaussian[j] = std::exp(-0.5f * kCutoff * j / kExpBins);
  const int workers = std::clamp(static_cast<int>(std::thread::hardware_concurrency()), 1,
                                 std::min(4, std::max(1, base.height / 32)));
  std::vector<MergeStats> parts(workers, stats);
  std::vector<std::vector<Color>> frameMasses(workers, std::vector<Color>(frames.size()));
  auto renderBand = [&](int worker) {
    auto& mass = frameMasses[worker];
    auto& part = parts[worker];
    for (int y = base.height * worker / workers; y < base.height * (worker + 1) / workers; ++y) {
      for (int x = 0; x < base.width; ++x) {
        const GridPoint p = guidePoint(x, y, w, h);
        float* output = rgb + (static_cast<size_t>(y) * base.width + x) * 3;
        const Kernel kernel{
            interpolate(p, w, [&](int i) { return kernels[i].xx; }),
            interpolate(p, w, [&](int i) { return kernels[i].xy; }),
            interpolate(p, w, [&](int i) { return kernels[i].yy; })};
        // At fixed exposure, precision is common to samples of a given color except
        // for the two green gains. Predict variance from the independent local estimate
        // to avoid preferentially weighting negative shot-noise fluctuations.
        const float ve = variance(cal, 1, output[1]), vo = variance(cal, 2, output[1]);
        const Color precision{1.0f, std::min(ve, vo) / ve, std::min(ve, vo) / vo};
        Accumulator sum;
        for (size_t f = 0; f < frames.size(); ++f) {
          if (static_cast<int>(f) == reference) {
            mass[f] = accumulate(base, x, y, 1.0f, kernel, bayer, precision, gaussian, sum);
          } else {
            const float confidence = interpolate(p, w, [&](int i) { return confidences[f][i]; }) / 255.0f;
            mass[f] = {};
            if (confidence <= 0) continue;
            const Motion m = fields[f].at(x, y);
            mass[f] = accumulate(frames[f], x + m.dx, y + m.dy,
                                 std::min(confidence, m.confidence), kernel, bayer, precision, gaussian, sum);
          }
        }
        float blend = 1.0f;
        for (int c = 0; c < 3; ++c) {
          const float foreign = sum.weights[c] - mass[reference][c];
          blend = std::min({blend, unit(foreign / 0.65f), unit((sum.nearest[c] - 0.08f) / 0.32f)});
        }
        part.fraction[reference] += 1.0f - blend;
        if (!(blend > 0)) { ++part.fallbackPixels; continue; }
        for (int c = 0; c < 3; ++c) {
          const float inv = 1.0f / sum.weights[c];
          output[c] += blend * (sum.values[c] * inv - output[c]);
          for (size_t f = 0; f < frames.size(); ++f)
            part.fraction[f] += (blend / 3.0f) * mass[f][c] * inv;
        }
      }
    }
  };
  std::vector<std::thread> threads;
  threads.reserve(workers - 1);
  int worker = 0;
  try {
    for (; worker + 1 < workers; ++worker) threads.emplace_back(renderBand, worker);
  } catch (const std::system_error&) {
    // Finish unstarted bands on this thread.
  }
  for (; worker < workers; ++worker) renderBand(worker);
  for (auto& thread : threads) thread.join();
  for (const auto& part : parts) {
    stats.fallbackPixels += part.fallbackPixels;
    for (size_t f = 0; f < frames.size(); ++f) stats.fraction[f] += part.fraction[f] / pixels;
  }
  if (qualityBurst) reportResult();
  return stats;
}

}  // namespace rawcamera::sr
