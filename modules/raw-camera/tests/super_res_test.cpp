#include "burst_fixture.h"

#include <chrono>
#include <cstdio>
#include <exception>
#include <numeric>

namespace {

namespace sr = rawcamera::sr;
using fixture::height;
using fixture::width;
using Clock = std::chrono::steady_clock;

int failures = 0;
void check(bool passed, const char* message) {
  if (!passed) {
    std::fprintf(stderr, "FAIL %s\n", message);
    ++failures;
  }
}

double ms(Clock::time_point start, Clock::time_point end) {
  return std::chrono::duration<double, std::milli>(end - start).count();
}

std::vector<sr::Frame> views(const std::vector<fixture::Plane>& planes) {
  std::vector<sr::Frame> result;
  for (const auto& plane : planes) result.push_back(plane.view());
  return result;
}

std::vector<float> developReference(sr::Frame frame) {
  const auto& cal = fixture::calibration;
  std::vector<float> mosaic(size_t(width)*height);
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      mosaic[size_t(y)*width+x] = std::min(1.0f,
          cal.normalized(frame.at(x, y))*cal.gain[cal.gainIndex(x,y)]);
    }
  }
  std::vector<float> rgb(mosaic.size()*3);
  rawcamera::demosaic_rcd(mosaic.data(), width, height, 2, rgb.data(), width*3);
  return rgb;
}

double percentile(std::vector<double> values, double p) {
  if (values.empty()) return std::numeric_limits<double>::infinity();
  std::sort(values.begin(), values.end());
  return values[size_t(p*(values.size()-1))];
}

void checkAlignment(const std::vector<sr::Field>& fields, int reference) {
  std::vector<double> errors;
  size_t examined = 0;
  for (int f = 0; f < fixture::count; ++f) {
    if (f == reference) continue;
    for (int y = 24; y < height-24; y += 8) {
      for (int x = 24; x < width-24; x += 8) {
        const auto p = fixture::toScene(reference, float(x), float(y), height);
        // Exclude the plane with independent motion and deliberately textureless patch.
        if (fixture::inBox(p, 0.21f*width, 0.52f*height, 0.76f*width, 0.80f*height)
            || fixture::inBox(p, 0.05f*width, 0.10f*height, 0.33f*width, 0.47f*height)) continue;
        const auto flow = fields[f].at(float(x),float(y));
        ++examined;
        if (flow.confidence < 0.1f) continue;
        const auto src = fixture::project(f, p, height);
        errors.push_back(std::hypot(x+flow.dx-src.x, y+flow.dy-src.y));
      }
    }
  }
  const double coverage = double(errors.size())/examined;
  const double median = percentile(errors, 0.50), p95 = percentile(errors, 0.95);
  std::printf("alignment reliable=%zu/%zu (%.2f%%) EPE_p50=%.4f EPE_p95=%.4f sensor_pixels\n",
              errors.size(), examined, coverage*100, median, p95);
  check(coverage > 0.65, "insufficient reliable correspondences on fixed textured background");
  check(median < 0.30 && p95 < 0.80, "local displacements disagree with projected sensor coordinates");
}

struct Errors {
  size_t values = 0;
  double rcd = 0, merged = 0;
  void add(float truth, float single, float sr) {
    rcd += (single-truth)*(single-truth);
    merged += (sr-truth)*(sr-truth);
    ++values;
  }
  void report(const char* label) const {
    std::printf("%s samples=%zu linear_RMSE_RCD=%.6f linear_RMSE_SR=%.6f\n",
                label, values, std::sqrt(rcd/values), std::sqrt(merged/values));
  }
};

void checkImage(const std::vector<float>& single, const std::vector<float>& result, int ref) {
  Errors flat, detail, motion, all;
  for (int y = 6; y < height-6; ++y) {
    for (int x = 6; x < width-6; ++x) {
      const auto p = fixture::toScene(ref, float(x), float(y), height);
      const auto rgb = fixture::color(p, ref, width, height);
      for (int c = 0; c < 3; ++c) {
        const size_t k = 3*(size_t(y)*width+x)+c;
        all.add(rgb[c], single[k], result[k]);
        if (fixture::inBox(p, 0.10f*width, 0.18f*height, 0.28f*width, 0.39f*height))
          flat.add(rgb[c], single[k], result[k]);
        if (c != 1 && fixture::inBox(p, 0.41f*width, 0.16f*height, 0.82f*width, 0.33f*height))
          detail.add(rgb[c], single[k], result[k]);
        if (fixture::inBox(p, 0.25f*width, 0.55f*height, 0.72f*width, 0.77f*height))
          motion.add(rgb[c], single[k], result[k]);
      }
    }
  }
  flat.report("flat"); detail.report("high_frequency_red_blue");
  motion.report("moving_object_and_trail"); all.report("full_field");
  check(flat.merged < 0.90*flat.rcd, "noise reduction on flat field");
  check(detail.merged < 0.90*detail.rcd, "recovery of independent high-frequency color detail");
  check(motion.merged <= 1.10*motion.rcd, "excess error in motion/occlusion region");
  check(all.merged < all.rcd, "total reconstruction error must improve");
}

void checkExactFallback(const std::vector<sr::Frame>& frames, int ref,
                        std::vector<sr::Field> fields, const std::vector<float>& rcd) {
  for (auto& field : fields) for (auto& tile : field.tiles) tile.confidence = 0.0f;
  auto output = rcd;
  const auto stats = sr::reconstruct(frames, ref, fixture::calibration, fields, output.data());
  const bool exact = output == rcd;
  std::printf("all_rejected exact_RCD=%d fallback=%zu/%d\n", int(exact), stats.fallbackPixels, width*height);
  check(exact && stats.fallbackPixels == size_t(width)*height, "full-frame reference fallback including borders");
  check(std::abs(stats.fraction.at(ref)-1) < 1e-6, "only reference may contribute to fallback");
}

void checkPhotometricRejection(const fixture::Plane& reference, const sr::Field& templateField) {
  auto occluded = reference;
  // All non-reference frames have the same red foreground, even with exact geometric alignment.
  constexpr std::array<uint16_t, 4> redPatch = {156, 122, 787, 155};
  for (int y = 90; y < 160; ++y)
    for (int x = 152; x < 232; ++x)
      occluded.set(x, y, redPatch[2*(y&1)+(x&1)]);
  std::vector<sr::Frame> frames(fixture::count, occluded.view());
  frames[0] = reference.view();
  std::vector<sr::Field> fields(fixture::count, templateField);
  for (auto& field : fields) for (auto& tile : field.tiles) tile = {0, 0, 1};
  auto single = developReference(reference.view());
  auto out = single;
  const auto stats = sr::reconstruct(frames, 0, fixture::calibration, fields, out.data());
  double error = 0.0;
  size_t values = 0;
  for (int y = 96; y < 154; ++y) {
    for (int x = 158; x < 226; ++x) {
      for (int c = 0; c < 3; ++c) {
        const size_t k = 3*(size_t(y)*width+x)+c;
        error += std::abs(out[k]-single[k]);
        ++values;
      }
    }
  }
  std::printf("occluded_patch mean_abs_deviation_from_RCD=%.7f outside_frame_contribution=%.4f\n",
              error/values, 1.0-stats.fraction.at(0));
  check(error/values < 0.002, "photometric rejection with seven contradictory sources");
  check(stats.fraction.at(0) < 0.85, "usable background still benefits from other frames");
}

void checkSelection(std::vector<fixture::Plane>& planes) {
  // One fully clipped frame and one very soft low-contrast frame amid six ordinary frames.
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      planes[0].set(x, y, 1023);
      planes[1].set(x, y, uint16_t(480 + 35*std::sin(0.018*x) + 32*std::sin(0.02*y)));
    }
  }
  int chosen = sr::selectReference(views(planes));
  std::printf("reference_with_clipped_and_soft_inputs=%d\n", chosen);
  check(chosen >= 2 && chosen < fixture::count, "reject clipped/soft references");
}

int test() {
  std::vector<fixture::Plane> planes;
  for (int f = 0; f < fixture::count; ++f) planes.push_back(fixture::makePlane(f, width, height, false));
  const auto frames = views(planes);
  const auto start = Clock::now();
  const int ref = sr::selectReference(frames);
  if (ref < 0 || ref >= fixture::count) throw std::runtime_error("invalid reference frame");
  const auto selected = Clock::now();
  const auto fields = sr::alignBurst(frames, ref, fixture::calibration);
  const auto aligned = Clock::now();
  const auto rcd = developReference(frames[ref]);
  auto result = rcd;
  const auto prepared = Clock::now();
  const auto stats = sr::reconstruct(frames, ref, fixture::calibration, fields, result.data());
  const auto finished = Clock::now();
  std::printf("%dx%d reference=%d select_ms=%.2f align_ms=%.2f RCD_ms=%.2f reconstruct_ms=%.2f\n",
              width,height,ref,ms(start,selected),ms(selected,aligned),ms(aligned,prepared),ms(prepared,finished));
  checkAlignment(fields, ref);
  std::printf("effective_frame_fractions");
  for (double fraction : stats.fraction) std::printf(" %.5f", fraction);
  std::printf(" fallback=%zu/%d\n", stats.fallbackPixels, width*height);
  check(stats.fraction.size() == size_t(fixture::count), "per-frame fraction count");
  check(std::abs(1.0-std::accumulate(stats.fraction.begin(),stats.fraction.end(),0.0)) < 1e-5,
        "effective fractions sum to unity");
  check(*std::min_element(stats.fraction.begin(), stats.fraction.end()) > 0.01,
        "each independent capture contributes to the actual output");
  checkImage(rcd, result, ref);
  checkExactFallback(frames, ref, fields, rcd);
  checkPhotometricRejection(planes[0], fields[0]);
  checkSelection(planes);
  std::printf("result %s\n", failures ? "FAIL" : "PASS");
  return failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc == 1) return test();
    if ((argc == 3 || argc == 5) && std::string(argv[1]) == "--export") {
      fixture::exportBurst(argv[2], argc == 5 ? std::stoi(argv[3]) : width,
                           argc == 5 ? std::stoi(argv[4]) : height);
      return 0;
    }
    throw std::invalid_argument("Usage: super_res_test [--export DIRECTORY [WIDTH HEIGHT]]");
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 2;
  }
}
