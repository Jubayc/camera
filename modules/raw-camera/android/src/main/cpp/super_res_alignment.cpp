#include "super_res.h"
#include "raw_quality.h"

#include <limits>
#include <stdexcept>

namespace rawcamera::sr {
namespace {

float median(std::vector<float> v) {
  if (v.empty()) return 0;
  auto mid = v.begin() + v.size() / 2;
  std::nth_element(v.begin(), mid, v.end());
  if (v.size() % 2) return *mid;
  return 0.5f * (*mid + *std::max_element(v.begin(), mid));
}

float quad(const Frame& f, int x, int y) {
  return 0.25f * (f.at(x, y) + f.at(x + 1, y) + f.at(x, y + 1) + f.at(x + 1, y + 1));
}

struct Descriptor {
  float luma = 0, contrast = 0, clipped = 0;
};

// Each region votes once. Correlating gradients from disjoint Bayer quads
// discounts uncorrelated read noise in the measure of sharpness.
std::array<Descriptor, 36> describe(const Frame& f) {
  std::array<Descriptor, 36> descriptors{};
  for (int by = 0; by < 6; ++by) {
    for (int bx = 0; bx < 6; ++bx) {
      Descriptor& d = descriptors[by * 6 + bx];
      int count = 0;
      for (int gy = 0; gy < 12; ++gy) {
        int y = 2 * static_cast<int>((by * 12 + gy + 0.5f) * (f.height / 2) / 72);
        for (int gx = 0; gx < 12; ++gx) {
          int x = 2 * static_cast<int>((bx * 12 + gx + 0.5f) * (f.width / 2) / 72);
          if (x + 5 >= f.width || y + 5 >= f.height) continue;
          float p00 = quad(f, x, y), p20 = quad(f, x + 4, y);
          float p02 = quad(f, x, y + 4), p22 = quad(f, x + 4, y + 4);
          d.luma += quad(f, x + 2, y + 2);
          float energy = (p20 - p00) * (p22 - p02) + (p02 - p00) * (p22 - p20);
          d.contrast += std::clamp(energy, -16384.0f, 16384.0f);
          for (int oy = 0; oy <= 1; ++oy)
            for (int ox = 0; ox <= 1; ++ox)
              d.clipped += 0.25f * (f.at(x + 2 + ox, y + 2 + oy) >= 1023);
          ++count;
        }
      }
      if (count > 0) {
        d.luma /= count;
        d.contrast = std::sqrt(std::max(0.0f, d.contrast / count));
        d.clipped /= count;
      }
    }
  }
  return descriptors;
}

struct Image {
  int width, height;
  std::vector<float> pixels;
  Image(int w, int h) : width(w), height(h), pixels(static_cast<size_t>(w) * h) {}
  float at(int x, int y) const { return pixels[static_cast<size_t>(y) * width + x]; }
};

// The first guide pixel is centred at sensor coordinate (0.5, 0.5).
// Subsequent decimations keep index zero at the same physical position.
std::vector<Image> pyramid(const Frame& f, const Calibration& cal) {
  std::vector<Image> levels;
  Image base(f.width / 2, f.height / 2);
  const float scale = 1.0f / (cal.white - cal.black);
  for (int y = 0; y < base.height; ++y)
    for (int x = 0; x < base.width; ++x)
      base.pixels[static_cast<size_t>(y) * base.width + x] =
          std::clamp((quad(f, 2 * x, 2 * y) - cal.black) * scale, 0.0f, 1.0f);

  // Symmetric low-pass before subpixel matching suppresses CFA aliasing.
  auto lowpass = [](const Image& src, int factor, float center) {
    Image out((src.width + factor - 1) / factor, (src.height + factor - 1) / factor);
    const float norm = 1 / ((center + 2) * (center + 2));
    for (int y = 0; y < out.height; ++y) {
      const int sy = y * factor;
      const int ym = std::max(0, sy - 1), yp = std::min(src.height - 1, sy + 1);
      for (int x = 0; x < out.width; ++x) {
        const int sx = x * factor;
        const int xm = std::max(0, sx - 1), xp = std::min(src.width - 1, sx + 1);
        auto row = [&](int j) { return src.at(xm, j) + center * src.at(sx, j) + src.at(xp, j); };
        out.pixels[static_cast<size_t>(y) * out.width + x] = (row(ym) + center * row(sy) + row(yp)) * norm;
      }
    }
    return out;
  };
  levels.push_back(lowpass(base, 1, 4));
  while (levels.size() < 5 && std::min(levels.back().width, levels.back().height) >= 32)
    levels.push_back(lowpass(levels.back(), 2, 2));
  return levels;
}

struct GuideNoise {
  float shot = 0, read = 0;
  float variance(float mean) const { return shot * std::max(mean, 0.0f) + read; }
};

GuideNoise guideNoise(const Calibration& cal) {
  GuideNoise n;
  for (int c = 0; c < 4; ++c) {
    // Variance of the difference of two four-site arithmetic means.
    n.shot += 0.125f * std::max(0.0f, cal.shot[c]);
    n.read += 0.125f * std::max(0.0f, cal.read[c]);
  }
  const float range = cal.white - cal.black;
  n.read = std::max(n.read, 1.0f / (12 * range * range));
  return n;
}

constexpr int kStep = 16;  // 32 full sensor pixels at the finest level
constexpr int kRadius = 9;
constexpr float kInfinity = std::numeric_limits<float>::infinity();

float cost(const Image& ref, const Image& src, int cx, int cy, int dx, int dy) {
  int possible = 0, count = 0;
  float sum = 0;
  for (int y = std::max(0, cy - kRadius); y <= std::min(ref.height - 1, cy + kRadius); y += 2) {
    for (int x = std::max(0, cx - kRadius); x <= std::min(ref.width - 1, cx + kRadius); x += 2) {
      ++possible;
      if (x + dx < 0 || y + dy < 0 || x + dx >= src.width || y + dy >= src.height) continue;
      sum += std::abs(ref.at(x, y) - src.at(x + dx, y + dy));
      ++count;
    }
  }
  return count >= 6 && count * 3 >= 2 * possible ? sum / count : kInfinity;
}

Motion match(const Image& ref, const Image& src, int cx, int cy, Motion prediction,
             Motion global, int radius, float sigma) {
  const int px = static_cast<int>(std::round(prediction.dx));
  const int py = static_cast<int>(std::round(prediction.dy));
  Motion best{static_cast<float>(px), static_cast<float>(py), 1};
  float bestCost = cost(ref, src, cx, cy, px, py);
  auto tryShift = [&](int dx, int dy) {
    // Tiny prior breaks ties on uniform and periodically repeating surfaces.
    float error = cost(ref, src, cx, cy, dx, dy) + 0.05f * sigma * (std::abs(dx - px) + std::abs(dy - py));
    if (error < bestCost) {
      bestCost = error;
      best.dx = static_cast<float>(dx);
      best.dy = static_cast<float>(dy);
    }
  };
  for (int y = py - radius; y <= py + radius; ++y)
    for (int x = px - radius; x <= px + radius; ++x)
      if (x != px || y != py) tryShift(x, y);
  const int gx = static_cast<int>(global.dx), gy = static_cast<int>(global.dy);
  if (std::abs(px - gx) > radius || std::abs(py - gy) > radius) {
    // A tile which locked onto repeated structure at a coarse scale can
    // reacquire the dominant camera motion at every subsequent level.
    for (int y = gy - 1; y <= gy + 1; ++y) {
      for (int x = gx - 1; x <= gx + 1; ++x) {
        float error = cost(ref, src, cx, cy, x, y);
        if (error <= bestCost) {
          bestCost = error;
          best.dx = static_cast<float>(x);
          best.dy = static_cast<float>(y);
        }
      }
    }
  }
  best.confidence = std::isfinite(bestCost) ? 1.0f : 0.0f;
  return best;
}

float interp(const Image& image, int x, int y, float fx, float fy) {
  float top = image.at(x, y) + fx * (image.at(x + 1, y) - image.at(x, y));
  float bottom = image.at(x, y + 1) + fx * (image.at(x + 1, y + 1) - image.at(x, y + 1));
  return top + fy * (bottom - top);
}

struct MatchQuality {
  float texture = 0, photometric = 0, focus = 0;
};

// Symmetric Lucas-Kanade. Splitting the fractional displacement between
// both guides avoids comparing a resampled source to a sharper reference.
MatchQuality refine(const Image& ref, const Image& src, int cx, int cy, Motion& m,
                    float variance, bool update) {
  MatchQuality q;
  const float sigma = std::sqrt(variance);
  for (int it = 0; it <= (update ? 4 : 0); ++it) {
    const int ix = static_cast<int>(std::round(m.dx)), iy = static_cast<int>(std::round(m.dy));
    const float hx = (m.dx - ix) * 0.5f, hy = (m.dy - iy) * 0.5f;
    const int rx = static_cast<int>(std::floor(-hx)), ry = static_cast<int>(std::floor(-hy));
    const int sx = static_cast<int>(std::floor(hx)), sy = static_cast<int>(std::floor(hy));
    const float rfx = -hx - rx, rfy = -hy - ry, sfx = hx - sx, sfy = hy - sy;
    float xx = 0, yy = 0, xy = 0, bx = 0, by = 0;
    float srcEnergy = 0, refEnergy = 0, inliers = 0;
    int count = 0;
    for (int y = cy - kRadius; y <= cy + kRadius; y += 2) {
      for (int x = cx - kRadius; x <= cx + kRadius; x += 2) {
        int ax = x + rx, ay = y + ry, tx = x + ix + sx, ty = y + iy + sy;
        if (ax < 1 || ay < 1 || ax + 2 >= ref.width || ay + 2 >= ref.height ||
            tx < 1 || ty < 1 || tx + 2 >= src.width || ty + 2 >= src.height) continue;
        auto a = [&](int dx, int dy) { return interp(ref, ax + dx, ay + dy, rfx, rfy); };
        auto b = [&](int dx, int dy) { return interp(src, tx + dx, ty + dy, sfx, sfy); };
        float error = b(0, 0) - a(0, 0);
        float arx = 0.5f * (a(1, 0) - a(-1, 0)), ary = 0.5f * (a(0, 1) - a(0, -1));
        float bsx = 0.5f * (b(1, 0) - b(-1, 0)), bsy = 0.5f * (b(0, 1) - b(0, -1));
        float gx = 0.5f * (arx + bsx), gy = 0.5f * (ary + bsy);
        // Gradient term allows residuals caused by local aliasing and interpolation.
        float tolerance = 2.5f * sigma + 0.18f * (std::abs(arx) + std::abs(ary));
        float ratio = std::abs(error) / tolerance;
        float w = 1.0f / std::max(1.0f, ratio);
        xx += w * gx * gx;
        yy += w * gy * gy;
        xy += w * gx * gy;
        bx -= w * gx * error;
        by -= w * gy * error;
        refEnergy += arx * arx + ary * ary;
        srcEnergy += bsx * bsx + bsy * bsy;
        inliers += std::clamp(2.0f - ratio, 0.0f, 1.0f);
        ++count;
      }
    }
    if (count < 6) return {};
    const float floor = variance * count;
    float lambda = 0.5f * (xx + yy - std::hypot(xx - yy, 2 * xy));
    q.texture = std::clamp((lambda - 0.025f * floor) / (lambda + 0.25f * floor), 0.0f, 1.0f);
    q.photometric = std::clamp((inliers / count - 0.35f) / 0.55f, 0.0f, 1.0f);
    float contrastRatio = std::sqrt((srcEnergy + floor) / (refEnergy + floor));
    q.focus = std::clamp((contrastRatio - 0.45f) / 0.45f, 0.0f, 1.0f);
    if (!update || it == 4) break;
    xx += 0.12f * floor;
    yy += 0.12f * floor;
    const float det = xx * yy - xy * xy;
    if (det <= 1.e-20f) break;
    const float dx = std::clamp((yy * bx - xy * by) / det, -0.5f, 0.5f);
    const float dy = std::clamp((xx * by - xy * bx) / det, -0.5f, 0.5f);
    if (dx * dx + dy * dy < 1.e-5f) break;
    m.dx += dx;
    m.dy += dy;
  }
  return q;
}

int center(int tile, int size) { return std::min(tile * kStep + kStep / 2, size - 1); }

struct GlobalCandidate {
  int dx, dy;
  float error;
};

std::vector<GlobalCandidate> globalMatches(const Image& ref, const Image& src,
                                           const std::vector<GlobalCandidate>& previous) {
  constexpr size_t kHypotheses = 4;
  constexpr float kOutlierCost = 0.06f;
  const int radius = previous.empty() ? 4 : 2;
  const int marginX = std::min(radius, ref.width / 8);
  const int marginY = std::min(radius, ref.height / 8);
  const int step = std::max(1, std::min(ref.width, ref.height) / 40);
  std::vector<GlobalCandidate> candidates;
  auto search = [&](int px, int py) {
    for (int dy = py - radius; dy <= py + radius; ++dy) {
      for (int dx = px - radius; dx <= px + radius; ++dx) {
        const auto duplicate = [&](const GlobalCandidate& c) { return dx == c.dx && dy == c.dy; };
        if (std::any_of(candidates.begin(), candidates.end(), duplicate)) continue;
        // Score every translation over the same grid. Out-of-frame samples
        // carry the capped cost instead of making reduced overlap look better.
        float error = 0;
        for (int y = marginY; y < ref.height - marginY; y += step) {
          for (int x = marginX; x < ref.width - marginX; x += step) {
            const int sx = x + dx, sy = y + dy;
            error += sx < 0 || sx >= src.width || sy < 0 || sy >= src.height
                ? kOutlierCost : std::min(kOutlierCost, std::abs(ref.at(x, y) - src.at(sx, sy)));
          }
        }
        candidates.push_back({dx, dy, error});
      }
    }
  };
  // Keep a fresh small-displacement search at every scale. A coarse false
  // match cannot remove it from consideration at finer scales.
  search(0, 0);
  for (const auto& candidate : previous) search(2 * candidate.dx, 2 * candidate.dy);
  std::stable_sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
    if (a.error != b.error) return a.error < b.error;
    return std::abs(a.dx) + std::abs(a.dy) < std::abs(b.dx) + std::abs(b.dy);
  });

  std::vector<GlobalCandidate> best;
  for (const auto& candidate : candidates) {
    const auto sameBasin = [&](const GlobalCandidate& kept) {
      return std::abs(kept.dx - candidate.dx) <= 1 && std::abs(kept.dy - candidate.dy) <= 1;
    };
    if (std::none_of(best.begin(), best.end(), sameBasin)) best.push_back(candidate);
    if (best.size() == kHypotheses) break;
  }
  return best;
}

Field direction(const std::vector<Image>& r, const std::vector<Image>& s, GuideNoise noise) {
  Field field{};
  std::vector<MatchQuality> quality;
  std::vector<GlobalCandidate> hypotheses;
  for (int l = static_cast<int>(r.size()) - 1; l >= 0; --l) {
    const Image& ref = r[l];
    hypotheses = globalMatches(ref, s[l], hypotheses);
    const auto& best = hypotheses.front();
    const Motion seed{static_cast<float>(best.dx), static_cast<float>(best.dy), 1.0f};
    Field next{(ref.width + kStep - 1) / kStep, (ref.height + kStep - 1) / kStep, kStep, {}};
    next.tiles.resize(static_cast<size_t>(next.columns) * next.rows);
    if (l == 0) quality.resize(next.tiles.size());
    for (int y = 0; y < next.rows; ++y) {
      for (int x = 0; x < next.columns; ++x) {
        int cx = center(x, ref.width), cy = center(y, ref.height);
        Motion predict = seed;
        if (!field.tiles.empty()) {
          predict = field.at(cx * 0.5f, cy * 0.5f);
          predict.dx *= 2;
          predict.dy *= 2;
        }
        float variance = noise.variance(ref.at(cx, cy));
        const size_t k = static_cast<size_t>(y) * next.columns + x;
        next.tiles[k] = match(ref, s[l], cx, cy, predict, seed, 2, std::sqrt(variance));
        if (l == 0 && next.tiles[k].confidence > 0)
          quality[k] = refine(ref, s[0], cx, cy, next.tiles[k], variance, true);
      }
    }
    field = std::move(next);
  }
  // Weakly textured tiles inherit the robust burst-pair translation if it
  // also fits their intensities. This preserves denoising on flat surfaces.
  std::vector<float> dx, dy;
  for (size_t i = 0; i < field.tiles.size(); ++i) {
    if (quality[i].texture * quality[i].photometric * quality[i].focus > 0.35f) {
      dx.push_back(field.tiles[i].dx);
      dy.push_back(field.tiles[i].dy);
    }
  }
  Motion global{median(dx), median(dy), 1};
  for (int y = 0; y < field.rows; ++y) {
    for (int x = 0; x < field.columns; ++x) {
      const size_t k = static_cast<size_t>(y) * field.columns + x;
      Motion& m = field.tiles[k];
      MatchQuality& q = quality[k];
      if (q.texture < 0.3f) {
        int cx = center(x, r[0].width), cy = center(y, r[0].height);
        MatchQuality g = refine(r[0], s[0], cx, cy, global, noise.variance(r[0].at(cx, cy)), false);
        if (g.photometric >= q.photometric - 0.03f) {
          m = global;
          q = g;
        }
      }
      m.confidence = q.photometric * q.focus * (0.6f + 0.4f * q.texture);
      m.dx *= 2;
      m.dy *= 2;
    }
  }
  field.step *= 2;
  return field;
}

}  // namespace

int selectReference(const std::vector<Frame>& frames, int64_t qualityBurst) {
  if (frames.empty()) throw std::invalid_argument("empty burst");
  std::vector<std::array<Descriptor, 36>> features;
  for (const Frame& f : frames) features.push_back(describe(f));
  std::vector<float> score(frames.size(), 0.0f);
  struct ScoreParts { double detail = 0, lumaPenalty = 0, clippedPenalty = 0; };
  std::array<ScoreParts, 8> parts{};
  const bool reportScores = qualityBurst && frames.size() == parts.size();
  for (size_t j = 0; j < features[0].size(); ++j) {
    std::vector<float> contrasts, levels;
    for (const auto& f : features) {
      contrasts.push_back(f[j].contrast);
      levels.push_back(f[j].luma);
    }
    float typicalContrast = median(contrasts), typicalLuma = median(levels);
    for (size_t i = 0; i < frames.size(); ++i) {
      const auto& d = features[i][j];
      float detail = std::clamp((d.contrast - typicalContrast) / (typicalContrast + 6), -1.0f, 0.3f);
      float discrepancy = std::abs(d.luma - typicalLuma) / (24 + typicalContrast);
      score[i] += detail - std::min(2.0f, discrepancy) - 0.5f * d.clipped;
      if (reportScores) {
        parts[i].detail += detail;
        parts[i].lumaPenalty += std::min(2.0f, discrepancy);
        parts[i].clippedPenalty += 0.5f * d.clipped;
      }
    }
  }
  const int selected = static_cast<int>(std::max_element(score.begin(), score.end()) - score.begin());
  if (reportScores) {
    const auto start = quality::Clock::now();
    for (size_t i = 0; i < score.size(); ++i) {
      __android_log_print(ANDROID_LOG_DEBUG, quality::kTag,
          "burst=%lld stage=reference frame=%zu reference=%d score=%.6f "
          "detail_score=%.6f luma_penalty=%.6f clipped_penalty=%.6f method=quad_gradient_consensus",
          quality::id(qualityBurst), i, selected, score[i], parts[i].detail,
          parts[i].lumaPenalty, parts[i].clippedPenalty);
    }
    quality::overhead({qualityBurst}, "reference_logging", start);
  }
  return selected;
}

Motion Field::at(float x, float y) const {
  // Samples lie at the centres of consecutive step-wide cells, in sensor pixels.
  float u = std::clamp((x + 0.5f) / step - 0.5f, 0.0f, static_cast<float>(columns - 1));
  float v = std::clamp((y + 0.5f) / step - 0.5f, 0.0f, static_cast<float>(rows - 1));
  int ix = static_cast<int>(u), iy = static_cast<int>(v);
  int jx = std::min(ix + 1, columns - 1), jy = std::min(iy + 1, rows - 1);
  float fx = u - ix, fy = v - iy;
  const Motion* points[] = {&tiles[iy * columns + ix], &tiles[iy * columns + jx],
                            &tiles[jy * columns + ix], &tiles[jy * columns + jx]};
  float weights[] = {(1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy};
  Motion m{};
  float secondMoment = 0;
  for (int i = 0; i < 4; ++i) {
    float w = weights[i] * points[i]->confidence;
    m.dx += w * points[i]->dx;
    m.dy += w * points[i]->dy;
    m.confidence += w;
    secondMoment += w * (points[i]->dx * points[i]->dx + points[i]->dy * points[i]->dy);
  }
  if (m.confidence > 0) {
    m.dx /= m.confidence;
    m.dy /= m.confidence;
    float spread = std::max(0.0f, secondMoment / m.confidence - m.dx * m.dx - m.dy * m.dy);
    m.confidence *= std::clamp(1.4f - 0.35f * spread, 0.0f, 1.0f);
  }
  return m;
}

static void reportAlignment(int64_t burst, const std::vector<Field>& fields, int reference) {
  const auto start = quality::Clock::now();
  constexpr float kDiagnosticConfidence = 0.1f;
  for (size_t i = 0; i < fields.size(); ++i) {
    const auto& field = fields[i];
    std::vector<float> dx, dy, lengths, confidence;
    for (const auto& m : field.tiles) {
      confidence.push_back(m.confidence);
      if (m.confidence < kDiagnosticConfidence) continue;
      dx.push_back(m.dx);
      dy.push_back(m.dy);
      lengths.push_back(std::hypot(m.dx, m.dy));
    }
    const auto quantile = [](std::vector<float>& values, double p) {
      if (values.empty()) return std::numeric_limits<float>::quiet_NaN();
      auto nth = values.begin() + static_cast<size_t>(p * (values.size() - 1));
      std::nth_element(values.begin(), nth, values.end());
      return *nth;
    };
    const auto q50x = quantile(dx, 0.5), q10x = quantile(dx, 0.1), q90x = quantile(dx, 0.9);
    const auto q50y = quantile(dy, 0.5), q10y = quantile(dy, 0.1), q90y = quantile(dy, 0.9);
    __android_log_print(ANDROID_LOG_DEBUG, quality::kTag,
        "burst=%lld variant=SUPER_RES_RAW stage=alignment frame=%zu reference=%d "
        "tile_step_px=%d reliable_tiles=%zu tiles=%zu reliable_pct=%.3f confidence_min=%.2f "
        "confidence_p50=%.4f dx_p10_px=%.4f dx_p50_px=%.4f dx_p90_px=%.4f "
        "dy_p10_px=%.4f dy_p50_px=%.4f dy_p90_px=%.4f displacement_p90_px=%.4f",
        quality::id(burst), i, reference, field.step, dx.size(), field.tiles.size(),
        field.tiles.empty() ? 0.0 : 100.0 * dx.size() / field.tiles.size(), kDiagnosticConfidence,
        quantile(confidence, 0.5), q10x, q50x, q90x, q10y, q50y, q90y, quantile(lengths, 0.9));
  }
  quality::overhead({burst, "SUPER_RES_RAW"}, "alignment_diagnostics", start);
}

std::vector<Field> alignBurst(const std::vector<Frame>& frames, int reference, const Calibration& cal,
                              int64_t qualityBurst) {
  const Frame& base = frames.at(reference);
  auto ref = pyramid(base, cal);
  const GuideNoise noise = guideNoise(cal);
  std::vector<Field> result(frames.size());
  for (size_t i = 0; i < frames.size(); ++i) {
    if (i == static_cast<size_t>(reference)) {
      int cols = (ref[0].width + kStep - 1) / kStep, rows = (ref[0].height + kStep - 1) / kStep;
      result[i] = {cols, rows, 2 * kStep, std::vector<Motion>(static_cast<size_t>(cols) * rows, {0, 0, 1})};
      continue;
    }
    auto src = pyramid(frames[i], cal);
    Field forward = direction(ref, src, noise);
    Field reverse = direction(src, ref, noise);
    for (int y = 0; y < forward.rows; ++y) {
      for (int x = 0; x < forward.columns; ++x) {
        Motion& m = forward.tiles[y * forward.columns + x];
        float sx = 0.5f + 2 * center(x, ref[0].width) + m.dx;
        float sy = 0.5f + 2 * center(y, ref[0].height) + m.dy;
        Motion inv = reverse.at(sx, sy);
        float cycle = std::hypot(m.dx + inv.dx, m.dy + inv.dy);
        float consistency = std::clamp((1.6f - cycle) / 1.2f, 0.0f, 1.0f);
        m.confidence = std::min(m.confidence, inv.confidence) * consistency;
        if (sx < 0 || sy < 0 || sx >= base.width || sy >= base.height) m.confidence = 0;
      }
    }
    result[i] = std::move(forward);
  }
  if (qualityBurst) reportAlignment(qualityBurst, result, reference);
  return result;
}

}  // namespace rawcamera::sr
