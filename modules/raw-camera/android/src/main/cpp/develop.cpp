#include <jni.h>

#include <android/log.h>
#include "demosaic_common.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

using DevelopClock = std::chrono::steady_clock;
using DevelopDuration = DevelopClock::duration;

static double milliseconds(DevelopDuration elapsed) {
  return std::chrono::duration<double, std::milli>(elapsed).count();
}

struct SampledTiming {
  DevelopDuration elapsed{};
  DevelopDuration clockProbe{};
  size_t samples = 0;

  void merge(const SampledTiming& other) {
    elapsed += other.elapsed;
    clockProbe += other.clockProbe;
    samples += other.samples;
  }

  double estimatedMilliseconds(size_t pixelCount) const {
    const auto adjusted = std::max(DevelopDuration::zero(), elapsed - clockProbe);
    return samples == 0 ? 0.0 : milliseconds(adjusted) * pixelCount / samples;
  }
};

static bool samplePixelTiming(size_t index) {
  // Sample once per 256 pixels, rotating the position to cover both Bayer parities.
  constexpr size_t mask = 255U;
  return (index & mask) == ((index >> 8U) & mask);
}

template <bool Measure>
class PixelTimer {
 public:
  PixelTimer() {
    if constexpr (Measure) {
      const auto probeStarted = DevelopClock::now();
      started_ = DevelopClock::now();
      clockProbe_ = started_ - probeStarted;
    }
  }

  void restart() {
    if constexpr (Measure) started_ = DevelopClock::now();
  }

  template <typename T>
  void finishStage(SampledTiming& timing, const T& result) {
    if constexpr (Measure) {
      // Make the NDK compiler evaluate the sampled result before reading the clock.
      __asm__ __volatile__("" : : "m"(result) : "memory");
      const auto now = DevelopClock::now();
      timing.elapsed += now - started_;
      timing.clockProbe += clockProbe_;
      ++timing.samples;
      restart();
    }
  }

 private:
  DevelopClock::time_point started_;
  DevelopDuration clockProbe_{};
};

constexpr float kToneCurveStrength = 0.12f;
constexpr float kSaturationMultiplier = 1.15f;
constexpr float kTargetMedian = 0.18f;
constexpr float kLocalTarget = 0.18f;
constexpr float kLocalMaxGain = 2.0f;

enum class CfaPattern {
  RGGB,
  BGGR,
  GRBG,
  GBRG,
};

static CfaPattern parseCfaPattern(const char* value) {
  if (value == nullptr) return CfaPattern::RGGB;
  const std::string pattern = value;
  if (pattern == "BGGR") return CfaPattern::BGGR;
  if (pattern == "GRBG") return CfaPattern::GRBG;
  if (pattern == "GBRG") return CfaPattern::GBRG;
  return CfaPattern::RGGB;
}

static inline float clamp01(float value) {
  return std::clamp(value, 0.0f, 1.0f);
}

static inline float shoulderCompress(float luminance, float shoulderStart, float shoulderEnd) {
  if (luminance <= shoulderStart) return luminance;
  if (shoulderEnd <= shoulderStart) return 1.0f;
  const float span = shoulderEnd - shoulderStart;
  const float compressed = shoulderStart +
      (luminance - shoulderStart) * (1.0f - shoulderStart) / std::max(span, 1.0e-6f);
  return std::clamp(compressed, shoulderStart, 1.0f);
}

static std::array<float, 3> blendToGrayAtSameLuminance(
    const std::array<float, 3>& rgb,
    float luminanceValue) {
  const float maxChannel = std::max({rgb[0], rgb[1], rgb[2]});
  if (maxChannel <= 1.0f) return rgb;
  const float gray = std::clamp(luminanceValue, 0.0f, 1.0f);
  const float delta = std::max(1.0e-6f, maxChannel - gray);
  const float alpha = std::clamp((maxChannel - 1.0f) / delta, 0.0f, 1.0f);
  return {
      rgb[0] + (gray - rgb[0]) * alpha,
      rgb[1] + (gray - rgb[1]) * alpha,
      rgb[2] + (gray - rgb[2]) * alpha};
}

static inline float srgbGamma(float value) {
  if (value <= 0.0031308f) {
    return 12.92f * value;
  }
  return 1.055f * std::pow(value, 1.0f / 2.4f) - 0.055f;
}

static inline float toneCurve(float luminance) {
  const float smoothstep = luminance * luminance * (3.0f - 2.0f * luminance);
  return luminance + kToneCurveStrength * (smoothstep - luminance);
}

static inline float luminance(const std::array<float, 3>& rgb) {
  return 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
}

static inline float localToneMapGain(float meanLuma) {
  if (meanLuma < 1.0e-6f) {
    return kLocalMaxGain;
  }
  return std::clamp(kLocalTarget / meanLuma, 1.0f, kLocalMaxGain);
}

constexpr int kGridCols = 16;
constexpr int kGridRows = 12;
constexpr int kToneParameterCount = 2 + kGridCols * kGridRows;

static std::vector<float> computeLocalToneGrid(
    const std::vector<float>& luminanceValues,
    int width,
    int height,
    DevelopDuration& allocationTime) {
  const auto allocationStarted = DevelopClock::now();
  std::vector<float> grid(static_cast<size_t>(kGridCols) * kGridRows, 1.0f);
  std::vector<float> meanValues(static_cast<size_t>(kGridCols) * kGridRows, 0.0f);
  allocationTime += DevelopClock::now() - allocationStarted;

  const int tileWidth = std::max(1, (width + kGridCols - 1) / kGridCols);
  const int tileHeight = std::max(1, (height + kGridRows - 1) / kGridRows);
  for (int gy = 0; gy < kGridRows; ++gy) {
    for (int gx = 0; gx < kGridCols; ++gx) {
      const int x0 = std::min(width, gx * tileWidth);
      const int y0 = std::min(height, gy * tileHeight);
      const int x1 = std::min(width, x0 + tileWidth);
      const int y1 = std::min(height, y0 + tileHeight);
      double sum = 0.0;
      uint32_t count = 0U;
      for (int y = y0; y < y1; y += 2) {
        for (int x = x0; x < x1; x += 2) {
          const size_t index = static_cast<size_t>(y) * width + x;
          if (index < luminanceValues.size()) {
            sum += luminanceValues[index];
            ++count;
          }
        }
      }
      const float mean = count > 0U ? static_cast<float>(sum / static_cast<double>(count)) : 0.0f;
      meanValues[static_cast<size_t>(gy * kGridCols + gx)] = mean;
      grid[static_cast<size_t>(gy * kGridCols + gx)] = localToneMapGain(mean);
    }
  }

  auto blurPass = [&](std::vector<float>& values) {
    const auto blurAllocationStarted = DevelopClock::now();
    std::vector<float> blurred(values.size(), 1.0f);
    allocationTime += DevelopClock::now() - blurAllocationStarted;
    for (int gy = 0; gy < kGridRows; ++gy) {
      for (int gx = 0; gx < kGridCols; ++gx) {
        double sum = 0.0;
        int samples = 0;
        for (int oy = -1; oy <= 1; ++oy) {
          for (int ox = -1; ox <= 1; ++ox) {
            const int nx = std::clamp(gx + ox, 0, kGridCols - 1);
            const int ny = std::clamp(gy + oy, 0, kGridRows - 1);
            sum += values[static_cast<size_t>(ny * kGridCols + nx)];
            ++samples;
          }
        }
        blurred[static_cast<size_t>(gy * kGridCols + gx)] = static_cast<float>(sum / static_cast<double>(samples));
      }
    }
    values = std::move(blurred);
  };

  blurPass(grid);
  blurPass(grid);
  return grid;
}

static std::vector<float> interpolateLocalToneMap(
    const float* grid, int width, int height, DevelopDuration& allocationTime) {
  const auto allocationStarted = DevelopClock::now();
  std::vector<float> localToneMap(static_cast<size_t>(width) * height, 1.0f);
  allocationTime += DevelopClock::now() - allocationStarted;
  for (int y = 0; y < height; ++y) {
    const float gy = std::clamp((y + 0.5f) * static_cast<float>(kGridRows) / static_cast<float>(height), 0.0f, static_cast<float>(kGridRows - 1));
    const int y0 = std::min(kGridRows - 1, static_cast<int>(std::floor(gy)));
    const int y1 = std::min(kGridRows - 1, y0 + 1);
    const float fy = gy - static_cast<float>(y0);
    for (int x = 0; x < width; ++x) {
      const float gx = std::clamp((x + 0.5f) * static_cast<float>(kGridCols) / static_cast<float>(width), 0.0f, static_cast<float>(kGridCols - 1));
      const int x0 = std::min(kGridCols - 1, static_cast<int>(std::floor(gx)));
      const int x1 = std::min(kGridCols - 1, x0 + 1);
      const float fx = gx - static_cast<float>(x0);
      const float v00 = grid[static_cast<size_t>(y0 * kGridCols + x0)];
      const float v10 = grid[static_cast<size_t>(y0 * kGridCols + x1)];
      const float v01 = grid[static_cast<size_t>(y1 * kGridCols + x0)];
      const float v11 = grid[static_cast<size_t>(y1 * kGridCols + x1)];
      const float vTop = v00 + (v10 - v00) * fx;
      const float vBottom = v01 + (v11 - v01) * fx;
      localToneMap[static_cast<size_t>(y * width + x)] = vTop + (vBottom - vTop) * fy;
    }
  }
  return localToneMap;
}

static int cfaPatternToIndex(CfaPattern pattern) {
  switch (pattern) {
    case CfaPattern::RGGB: return 0;
    case CfaPattern::GRBG: return 1;
    case CfaPattern::GBRG: return 2;
    case CfaPattern::BGGR: return 3;
  }
  return 0;
}

static void runDemosaicSelfTest() {
  constexpr int width = 64;
  constexpr int height = 64;
  constexpr float expected = 0.5f;
  constexpr float tolerance = 0.005f;
  std::vector<float> raw(static_cast<size_t>(width) * height, expected);
  std::vector<float> rgb(static_cast<size_t>(width) * height * 3U, 0.0f);
  rawcamera::demosaic_rcd(raw.data(), width, height, 2, rgb.data(), width * 3);

  std::array<double, 3> means = {0.0, 0.0, 0.0};
  for (size_t index = 0; index < raw.size(); ++index) {
    for (int channel = 0; channel < 3; ++channel) {
      means[channel] += rgb[index * 3U + static_cast<size_t>(channel)];
    }
  }
  for (double& mean : means) mean /= static_cast<double>(raw.size());
  const bool passed = std::abs(means[0] - expected) < tolerance &&
                      std::abs(means[1] - expected) < tolerance &&
                      std::abs(means[2] - expected) < tolerance;
  __android_log_print(passed ? ANDROID_LOG_INFO : ANDROID_LOG_ERROR,
                      "DEVELOP",
                      "DEMOSAIC_SELFTEST R=%.6f G=%.6f B=%.6f pass=%d",
                      means[0], means[1], means[2], passed ? 1 : 0);
}

static std::once_flag demosaicSelfTestFlag;

static std::array<float, 3> applyColorTransform(
    const std::array<float, 3>& rgb,
    const std::array<float, 9>& matrix) {
  std::array<float, 3> linear = {0.0f, 0.0f, 0.0f};
  for (int row = 0; row < 3; ++row) {
    linear[row] =
        matrix[row * 3 + 0] * rgb[0] +
        matrix[row * 3 + 1] * rgb[1] +
        matrix[row * 3 + 2] * rgb[2];
  }
  return linear;
}

struct DevelopBandTimings {
  SampledTiming colorTransform;
  SampledTiming tonePreparation;
  SampledTiming gamma;
  SampledTiming toneCurve;
  SampledTiming quantize;

  void merge(const DevelopBandTimings& other) {
    colorTransform.merge(other.colorTransform);
    tonePreparation.merge(other.tonePreparation);
    gamma.merge(other.gamma);
    toneCurve.merge(other.toneCurve);
    quantize.merge(other.quantize);
  }
};

struct DevelopBandTask {
  const float* demosaicedRgb;
  int width;
  std::array<float, 9> colorMatrix;
  float globalGain;
  const float* localToneMap;
  float shoulderEnd;
  int yStart;
  int yEnd;
  uint8_t* rgba;
  std::array<double, 15>* sums;
  DevelopBandTimings* timings;
};

static void processDevelopBand(const DevelopBandTask& task) {
  const int width = task.width;
  auto& sums = *task.sums;
  constexpr float kShoulderStart = 0.8f;
  for (int y = task.yStart; y < task.yEnd; ++y) {
    for (int x = 0; x < width; ++x) {
      const size_t pixelIndex = static_cast<size_t>(y * width + x);
      const auto processPixel = [&](auto measure) {
        const size_t rgbIndex = pixelIndex * 3U;
        const std::array<float, 3> demosaiced = {
            task.demosaicedRgb[rgbIndex],
            task.demosaicedRgb[rgbIndex + 1],
            task.demosaicedRgb[rgbIndex + 2]};
        PixelTimer<decltype(measure)::value> timer;
        const auto matrixRgb = applyColorTransform(demosaiced, task.colorMatrix);
        timer.finishStage(task.timings->colorTransform, matrixRgb);
        const float localGain = task.localToneMap != nullptr
            ? task.localToneMap[static_cast<size_t>(y * task.width + x)]
            : 1.0f;
        const std::array<float, 3> gained = {
            std::max(0.0f, matrixRgb[0]) * task.globalGain * localGain,
            std::max(0.0f, matrixRgb[1]) * task.globalGain * localGain,
            std::max(0.0f, matrixRgb[2]) * task.globalGain * localGain};
        const float gainedLuminance = luminance(gained);
        const float shoulderLuminance = shoulderCompress(gainedLuminance, kShoulderStart, task.shoulderEnd);
        const float highlightFactor =
            gainedLuminance > 1.0e-6f ? shoulderLuminance / gainedLuminance : 0.0f;
        std::array<float, 3> highlighted = {
            gained[0] * highlightFactor,
            gained[1] * highlightFactor,
            gained[2] * highlightFactor};
        const float highlightedLuminance = luminance(highlighted);
        if (std::max({highlighted[0], highlighted[1], highlighted[2]}) > 1.0f) {
          highlighted = blendToGrayAtSameLuminance(highlighted, highlightedLuminance);
        }
        const float saturationLuminance = luminance(highlighted);
        const std::array<float, 3> saturated = {
            clamp01(saturationLuminance +
                    kSaturationMultiplier * (highlighted[0] - saturationLuminance)),
            clamp01(saturationLuminance +
                    kSaturationMultiplier * (highlighted[1] - saturationLuminance)),
            clamp01(saturationLuminance +
                    kSaturationMultiplier * (highlighted[2] - saturationLuminance))};
        timer.finishStage(task.timings->tonePreparation, saturated);
        const std::array<float, 3> gamma = {
            srgbGamma(saturated[0]),
            srgbGamma(saturated[1]),
            srgbGamma(saturated[2])};
        timer.finishStage(task.timings->gamma, gamma);
        const float gammaLuminance = luminance(gamma);
        const float tonedLuminance = toneCurve(clamp01(gammaLuminance));
        const float toneFactor =
            gammaLuminance > 1.0e-6f ? tonedLuminance / gammaLuminance : 0.0f;
        const std::array<float, 3> toned = {
            clamp01(gamma[0] * toneFactor),
            clamp01(gamma[1] * toneFactor),
            clamp01(gamma[2] * toneFactor)};
        timer.finishStage(task.timings->toneCurve, toned);
        sums[0] += demosaiced[0];
        sums[1] += demosaiced[1];
        sums[2] += demosaiced[2];
        sums[3] += matrixRgb[0];
        sums[4] += matrixRgb[1];
        sums[5] += matrixRgb[2];
        sums[6] += gained[0];
        sums[7] += gained[1];
        sums[8] += gained[2];
        sums[9] += highlighted[0];
        sums[10] += highlighted[1];
        sums[11] += highlighted[2];
        sums[12] += toned[0];
        sums[13] += toned[1];
        sums[14] += toned[2];
        timer.restart();
        const size_t index = pixelIndex * 4U;
        task.rgba[index] = static_cast<uint8_t>(std::clamp(std::lround(toned[0] * 255.0f), 0L, 255L));
        task.rgba[index + 1] = static_cast<uint8_t>(std::clamp(std::lround(toned[1] * 255.0f), 0L, 255L));
        task.rgba[index + 2] = static_cast<uint8_t>(std::clamp(std::lround(toned[2] * 255.0f), 0L, 255L));
        task.rgba[index + 3] = 255;
        timer.finishStage(task.timings->quantize, task.rgba[index]);
      };
      if (samplePixelTiming(pixelIndex)) {
        processPixel(std::true_type{});
      } else {
        processPixel(std::false_type{});
      }
    }
  }
}

}  // namespace

extern "C" JNIEXPORT jbyteArray JNICALL
Java_expo_modules_rawcamera_RawCameraModule_nativeDevelopRaw(
    JNIEnv* env,
    jobject,
    jobject rawBuffer,
    jint width,
    jint height,
    jstring cfaPattern,
    jfloat blackLevel,
    jfloat whiteLevel,
    jfloat gainR,
    jfloat gainGe,
    jfloat gainGo,
    jfloat gainB,
    jfloatArray colorMatrix,
    jfloatArray sharedToneParameters,
    jboolean reuseToneParameters) {
  if ((reuseToneParameters && sharedToneParameters == nullptr) ||
      (sharedToneParameters != nullptr &&
       env->GetArrayLength(sharedToneParameters) != kToneParameterCount)) {
    return nullptr;
  }
  if (rawBuffer == nullptr || width <= 0 || height <= 0) {
    return nullptr;
  }

  auto* raw = static_cast<const uint16_t*>(env->GetDirectBufferAddress(rawBuffer));
  const jlong capacity = env->GetDirectBufferCapacity(rawBuffer);
  if (raw == nullptr || capacity < static_cast<jlong>(width) * height * static_cast<jlong>(sizeof(uint16_t))) {
    return nullptr;
  }

  const char* patternValue = env->GetStringUTFChars(cfaPattern, nullptr);
  const CfaPattern pattern = parseCfaPattern(patternValue);
  env->ReleaseStringUTFChars(cfaPattern, patternValue);

  std::array<float, 9> matrix = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
  if (colorMatrix != nullptr) {
    const jsize count = env->GetArrayLength(colorMatrix);
    const jfloat* matrixValues = env->GetFloatArrayElements(colorMatrix, nullptr);
    if (matrixValues != nullptr && count >= 9) {
      for (int i = 0; i < 9; ++i) {
        matrix[i] = matrixValues[i];
      }
      env->ReleaseFloatArrayElements(colorMatrix, const_cast<jfloat*>(matrixValues), JNI_ABORT);
    }
  }

  std::call_once(demosaicSelfTestFlag, runDemosaicSelfTest);

  const int cfaIndex = cfaPatternToIndex(pattern);
  const float normalizationRange = std::max(1.0f, whiteLevel - blackLevel);
  auto allocationStarted = DevelopClock::now();
  std::vector<float> mosaic(static_cast<size_t>(width) * height);
  DevelopDuration allocationTime = DevelopClock::now() - allocationStarted;
  uint64_t clippedCount = 0;
  SampledTiming normalizationTiming;
  SampledTiming whiteBalanceTiming;
  const auto rawPreparationStarted = DevelopClock::now();
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const size_t index = static_cast<size_t>(y) * width + x;
      const auto preparePixel = [&](auto measure) {
        PixelTimer<decltype(measure)::value> timer;
        const float normalized = clamp01((static_cast<float>(raw[index]) - blackLevel) /
                                         normalizationRange);
        timer.finishStage(normalizationTiming, normalized);
        const int channel = rawcamera::cfaPatternIndex(x, y, cfaIndex);
        const float gain = channel == 0 ? gainR
            : channel == 2 ? gainB
            : (y % 2 == 0 ? gainGe : gainGo);
        const float scaled = normalized * gain;
        if (scaled > 1.0f) {
          ++clippedCount;
        }
        mosaic[index] = std::min(scaled, 1.0f);
        timer.finishStage(whiteBalanceTiming, mosaic[index]);
      };
      if (samplePixelTiming(index)) {
        preparePixel(std::true_type{});
      } else {
        preparePixel(std::false_type{});
      }
    }
  }
  const auto rawPreparationTime = DevelopClock::now() - rawPreparationStarted;

  allocationStarted = DevelopClock::now();
  std::vector<float> demosaicedRgb(static_cast<size_t>(width) * height * 3U);
  allocationTime += DevelopClock::now() - allocationStarted;
  const auto demosaicStarted = DevelopClock::now();
  rawcamera::demosaic_rcd(
      mosaic.data(), width, height, cfaIndex, demosaicedRgb.data(), width * 3);
  const auto demosaicTime = DevelopClock::now() - demosaicStarted;

  const size_t pixelCount = static_cast<size_t>(width) * height;
  double luminanceSum = 0.0;
  std::vector<float> luminanceHistogram;
  allocationStarted = DevelopClock::now();
  luminanceHistogram.reserve(pixelCount);
  allocationTime += DevelopClock::now() - allocationStarted;
  SampledTiming statisticsColorTiming;
  const auto luminanceStarted = DevelopClock::now();
  for (size_t index = 0; index < pixelCount; ++index) {
    const size_t rgbIndex = index * 3U;
    const std::array<float, 3> demosaiced = {
        demosaicedRgb[rgbIndex], demosaicedRgb[rgbIndex + 1], demosaicedRgb[rgbIndex + 2]};
    const auto transformPixel = [&](auto measure) {
      PixelTimer<decltype(measure)::value> timer;
      const auto matrixRgb = applyColorTransform(demosaiced, matrix);
      timer.finishStage(statisticsColorTiming, matrixRgb);
      return matrixRgb;
    };
    const auto matrixRgb = samplePixelTiming(index)
        ? transformPixel(std::true_type{}) : transformPixel(std::false_type{});
    const float luma = luminance({
        std::max(0.0f, matrixRgb[0]),
        std::max(0.0f, matrixRgb[1]),
        std::max(0.0f, matrixRgb[2])});
    luminanceHistogram.push_back(luma);
    luminanceSum += luma;
  }
  const float meanLuminance = static_cast<float>(luminanceSum / pixelCount);
  const auto globalGainStarted = DevelopClock::now();
  const auto luminanceTime = globalGainStarted - luminanceStarted;
  float medianLuminance = 0.0f;
  if (!luminanceHistogram.empty()) {
    constexpr int kHistogramBins = 4096;
    allocationStarted = DevelopClock::now();
    std::vector<uint32_t> histogram(static_cast<size_t>(kHistogramBins), 0U);
    allocationTime += DevelopClock::now() - allocationStarted;
    const size_t sampleStride = 4U;
    size_t sampledCount = 0U;
    for (size_t index = 0; index < luminanceHistogram.size(); index += sampleStride) {
      const float clamped = std::clamp(luminanceHistogram[index], 0.0f, 1.0f);
      const int bin = std::min(
          kHistogramBins - 1,
          std::max(0, static_cast<int>(std::floor(clamped * static_cast<float>(kHistogramBins)))));
      ++histogram[static_cast<size_t>(bin)];
      ++sampledCount;
    }
    if (sampledCount > 0U) {
      const size_t target = (sampledCount / 2U) + 1U;
      size_t cumulative = 0U;
      for (int bin = 0; bin < kHistogramBins; ++bin) {
        cumulative += histogram[static_cast<size_t>(bin)];
        if (cumulative >= target) {
          medianLuminance = static_cast<float>(bin + 0.5f) / static_cast<float>(kHistogramBins);
          break;
        }
      }
    }
  }
  float globalGain = medianLuminance >= 1.0e-6f
      ? std::clamp(kTargetMedian / medianLuminance, 1.0f, 4.0f)
      : 4.0f;

  std::array<float, kToneParameterCount> toneParameters{};
  if (reuseToneParameters) {
    env->GetFloatArrayRegion(sharedToneParameters, 0, kToneParameterCount, toneParameters.data());
    if (env->ExceptionCheck()) return nullptr;
    globalGain = toneParameters[0];
  }
  const auto localGainStarted = DevelopClock::now();
  const auto globalGainTime = localGainStarted - globalGainStarted;
  if (!reuseToneParameters) {
    const auto grid = computeLocalToneGrid(luminanceHistogram, width, height, allocationTime);
    std::copy(grid.begin(), grid.end(), toneParameters.begin() + 2);
  }
  const auto localToneMap = interpolateLocalToneMap(
      toneParameters.data() + 2, width, height, allocationTime);
  const auto localStatsStarted = DevelopClock::now();
  const auto localGainTime = localStatsStarted - localGainStarted;
  float localToneMin = 1.0f;
  float localToneMax = 1.0f;
  float localToneMean = 1.0f;
  if (!localToneMap.empty()) {
    localToneMin = *std::min_element(localToneMap.begin(), localToneMap.end());
    localToneMax = *std::max_element(localToneMap.begin(), localToneMap.end());
    double localToneSum = 0.0;
    for (float gain : localToneMap) {
      localToneSum += gain;
    }
    localToneMean = static_cast<float>(localToneSum / static_cast<double>(localToneMap.size()));
  }
  const auto localStatsTime = DevelopClock::now() - localStatsStarted;
  __android_log_print(
      ANDROID_LOG_DEBUG,
      "DEVELOP",
      "LOCAL_TM grid=16x12 gain_min=%.6f gain_max=%.6f gain_mean=%.6f",
      localToneMin,
      localToneMax,
      localToneMean);

  const auto shoulderStarted = DevelopClock::now();
  float shoulderW = 1.0f;
  if (!luminanceHistogram.empty()) {
    const float maxLuminance = *std::max_element(luminanceHistogram.begin(), luminanceHistogram.end());
    if (maxLuminance > 0.0f) {
      const int bins = 4096;
      allocationStarted = DevelopClock::now();
      std::vector<uint32_t> histogram(static_cast<size_t>(bins) + 1U, 0U);
      allocationTime += DevelopClock::now() - allocationStarted;
      for (float value : luminanceHistogram) {
        const int bin = std::min(
            bins,
            std::max(0, static_cast<int>(std::floor(std::clamp(value, 0.0f, maxLuminance) /
                                               std::max(maxLuminance, 1.0e-6f) * bins))));
        ++histogram[static_cast<size_t>(bin)];
      }
      const size_t target = std::max<size_t>(1U, static_cast<size_t>(std::ceil(0.999f * luminanceHistogram.size())));
      size_t cumulative = 0;
      for (int bin = 0; bin <= bins; ++bin) {
        cumulative += histogram[static_cast<size_t>(bin)];
        if (cumulative >= target) {
          shoulderW = static_cast<float>(bin) / static_cast<float>(bins) * maxLuminance;
          break;
        }
      }
    }
  }
  shoulderW = std::max(0.8f, shoulderW);
  if (reuseToneParameters) {
    shoulderW = toneParameters[1];
  } else if (sharedToneParameters != nullptr) {
    toneParameters[0] = globalGain;
    toneParameters[1] = shoulderW;
    env->SetFloatArrayRegion(sharedToneParameters, 0, kToneParameterCount, toneParameters.data());
    if (env->ExceptionCheck()) return nullptr;
  }
  const auto shoulderTime = DevelopClock::now() - shoulderStarted;

  allocationStarted = DevelopClock::now();
  std::vector<uint8_t> rgba(static_cast<size_t>(width) * height * 4U, 0);
  allocationTime += DevelopClock::now() - allocationStarted;
  const int workers = std::max(1, std::min(4, static_cast<int>(std::thread::hardware_concurrency())));
  const int bandHeight = std::max(1, (height + workers - 1) / workers);
  allocationStarted = DevelopClock::now();
  std::vector<std::thread> threads;
  std::vector<std::array<double, 15>> bandSums(static_cast<size_t>(workers));
  std::vector<DevelopBandTimings> bandTimings(static_cast<size_t>(workers));
  threads.reserve(static_cast<size_t>(workers));
  allocationTime += DevelopClock::now() - allocationStarted;

  const auto renderStarted = DevelopClock::now();
  for (int band = 0; band < workers; ++band) {
    const int yStart = band * bandHeight;
    const int yEnd = std::min(height, yStart + bandHeight);
    if (yStart >= yEnd) break;
    threads.emplace_back(processDevelopBand, DevelopBandTask{
        demosaicedRgb.data(),
        width,
        matrix,
        globalGain,
        localToneMap.data(),
        shoulderW,
        yStart,
        yEnd,
        rgba.data(),
        &bandSums[static_cast<size_t>(band)],
        &bandTimings[static_cast<size_t>(band)]});
  }

  for (auto& thread : threads) {
    thread.join();
  }
  const auto renderTime = DevelopClock::now() - renderStarted;
  DevelopBandTimings renderTimings;
  for (const auto& timings : bandTimings) {
    renderTimings.merge(timings);
  }

  std::array<double, 15> sums = {};
  for (const auto& bandSum : bandSums) {
    for (size_t index = 0; index < sums.size(); ++index) {
      sums[index] += bandSum[index];
    }
  }
  const double pixelCountDouble = static_cast<double>(pixelCount);
  __android_log_print(
      ANDROID_LOG_DEBUG,
      "DEVELOP",
      "BRIGHTNESS median=%.6f mean=%.6f gain=%.6f W=%.6f clipped_count=%llu",
      medianLuminance,
      meanLuminance,
      globalGain,
      shoulderW,
      static_cast<unsigned long long>(clippedCount));
  __android_log_print(
      ANDROID_LOG_DEBUG,
      "DEVELOP",
      "RGB_RCD=%.6f,%.6f,%.6f "
      "RGB_MATRIX=%.6f,%.6f,%.6f",
      sums[0] / pixelCountDouble,
      sums[1] / pixelCountDouble,
      sums[2] / pixelCountDouble,
      sums[3] / pixelCountDouble,
      sums[4] / pixelCountDouble,
      sums[5] / pixelCountDouble);
  __android_log_print(
      ANDROID_LOG_DEBUG,
      "DEVELOP",
      "final_mean_rgb_8bit=%.6f,%.6f,%.6f",
      sums[12] / pixelCountDouble,
      sums[13] / pixelCountDouble,
      sums[14] / pixelCountDouble);

  allocationStarted = DevelopClock::now();
  jbyteArray result = env->NewByteArray(static_cast<jsize>(rgba.size()));
  allocationTime += DevelopClock::now() - allocationStarted;
  if (result == nullptr) {
    return nullptr;
  }
  const auto jniCopyStarted = DevelopClock::now();
  env->SetByteArrayRegion(result, 0, static_cast<jsize>(rgba.size()),
                          reinterpret_cast<const jbyte*>(rgba.data()));
  const auto jniCopyTime = DevelopClock::now() - jniCopyStarted;
  __android_log_print(
      ANDROID_LOG_DEBUG, "RAW_TIMING",
      "develop_passes width=%d height=%d reuse_tone=%d workers=%zu "
      "allocation_excluding_rcd_ms=%.3f raw_preparation_ms=%.3f demosaic_rcd_ms=%.3f "
      "luminance_pass_ms=%.3f global_gain_ms=%.3f local_gain_ms=%.3f local_gain_stats_ms=%.3f "
      "shoulder_setup_ms=%.3f render_ms=%.3f jni_copy_ms=%.3f",
      width, height, static_cast<int>(reuseToneParameters), threads.size(),
      milliseconds(allocationTime), milliseconds(rawPreparationTime), milliseconds(demosaicTime),
      milliseconds(luminanceTime), milliseconds(globalGainTime), milliseconds(localGainTime),
      milliseconds(localStatsTime), milliseconds(shoulderTime), milliseconds(renderTime),
      milliseconds(jniCopyTime));
  __android_log_print(
      ANDROID_LOG_DEBUG, "RAW_TIMING",
      "develop_sampled_work reuse_tone=%d pixels=%zu samples_per_pass=%zu "
      "normalization_est_ms=%.3f white_balance_est_ms=%.3f "
      "color_transform_stats_est_ms=%.3f color_transform_render_est_ms=%.3f "
      "tone_preparation_est_ms=%.3f srgb_gamma_est_ms=%.3f tone_curve_est_ms=%.3f "
      "quantize_8bit_est_ms=%.3f",
      static_cast<int>(reuseToneParameters), pixelCount, normalizationTiming.samples,
      normalizationTiming.estimatedMilliseconds(pixelCount),
      whiteBalanceTiming.estimatedMilliseconds(pixelCount),
      statisticsColorTiming.estimatedMilliseconds(pixelCount),
      renderTimings.colorTransform.estimatedMilliseconds(pixelCount),
      renderTimings.tonePreparation.estimatedMilliseconds(pixelCount),
      renderTimings.gamma.estimatedMilliseconds(pixelCount),
      renderTimings.toneCurve.estimatedMilliseconds(pixelCount),
      renderTimings.quantize.estimatedMilliseconds(pixelCount));
  return result;
}
