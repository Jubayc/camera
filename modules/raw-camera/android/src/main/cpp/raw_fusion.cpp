#include <jni.h>

#include "burst_buffers.h"
#include "raw_quality.h"

#include <android/log.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace {

using rawcamera::sr::Frame;
namespace quality = rawcamera::quality;

const char* rawNoise(JNIEnv* env, jdoubleArray profile, const Frame& frame,
                     rawcamera::sr::Calibration& calibration) {
  if (profile && env->GetArrayLength(profile) == 8) {
    std::array<double, 8> values{};
    env->GetDoubleArrayRegion(profile, 0, 8, values.data());
    bool valid = !env->ExceptionCheck();
    for (int site = 0; site < 4; ++site) {
      const int channel = calibration.gainIndex(site % 2, site / 2);
      const float shot = static_cast<float>(values[2 * site]);
      const float read = static_cast<float>(values[2 * site + 1]);
      valid &= std::isfinite(shot) && std::isfinite(read) && shot >= 0 && read >= 0 &&
               (shot > 0 || read > 0);
      calibration.shot[channel] = shot;
      calibration.read[channel] = read;
    }
    if (valid) return "camera2";
  }
  if (rawcamera::sr::estimateNoise(frame, calibration)) return "estimated";
  calibration.shot.fill(0);
  calibration.read.fill(0);
  return "unavailable_uncorrected";
}

void reportRawQuality(JNIEnv* env, const quality::Context& context, const Frame& frame,
                      int index, int cfa, float black, float white, jdoubleArray profile) {
  const auto start = quality::Clock::now();
  rawcamera::sr::Calibration calibration{cfa, black, white, {1, 1, 1, 1}, {}, {}};
  const char* noise = rawNoise(env, profile, frame, calibration);
  const auto details = quality::measure<1>(frame.width, frame.height, cfa, [&](int x, int y) {
    const uint16_t code = frame.at(x, y);
    const double signal = calibration.normalized(code);
    const int channel = calibration.gainIndex(x, y);
    const double variance = calibration.shot[channel] * signal + calibration.read[channel];
    return std::array{quality::Sample{signal, variance, code >= white, code <= black}};
  });
  quality::report(context, "raw_green", details[0], index, noise);
  quality::reportBayerBounds(context, "raw_bayer_bounds", index, frame.width, frame.height,
      [&](int x, int y) {
        const uint16_t code = frame.at(x, y);
        return quality::Sample{static_cast<double>(code), 0, code >= white, code <= black};
      });
  quality::overhead(context, "raw_green_diagnostics", start, index);
}

struct GrayImage {
  int width;
  int height;
  std::vector<uint16_t> pixels;
};

struct TileAlignment {
  int dx;
  int dy;
  float confidence;
};

constexpr int kTileSize = 32;
constexpr float kMaxTileError = 0.20f;

std::vector<GrayImage> buildPyramid(
    const Frame& plane) {
  GrayImage base;
  base.width = plane.width / 2;
  base.height = plane.height / 2;
  base.pixels.resize(static_cast<size_t>(base.width) * base.height);

  for (int y = 0; y < base.height; ++y) {
    for (int x = 0; x < base.width; ++x) {
      const int sensorX = x * 2;
      const int sensorY = y * 2;
      const uint32_t sum =
          plane.at(sensorX, sensorY) + plane.at(sensorX + 1, sensorY) +
          plane.at(sensorX, sensorY + 1) + plane.at(sensorX + 1, sensorY + 1);
      base.pixels[static_cast<size_t>(y) * base.width + x] =
          static_cast<uint16_t>(sum / 4);
    }
  }

  std::vector<GrayImage> pyramid;
  pyramid.push_back(std::move(base));
  while (pyramid.size() < 6) {
    const GrayImage& source = pyramid.back();
    if (source.width < 48 || source.height < 48) break;

    GrayImage next;
    next.width = source.width / 2;
    next.height = source.height / 2;
    next.pixels.resize(static_cast<size_t>(next.width) * next.height);
    for (int y = 0; y < next.height; ++y) {
      for (int x = 0; x < next.width; ++x) {
        const int sx = x * 2;
        const int sy = y * 2;
        const uint32_t sum =
            source.pixels[static_cast<size_t>(sy) * source.width + sx] +
            source.pixels[static_cast<size_t>(sy) * source.width + sx + 1] +
            source.pixels[static_cast<size_t>(sy + 1) * source.width + sx] +
            source.pixels[static_cast<size_t>(sy + 1) * source.width + sx + 1];
        next.pixels[static_cast<size_t>(y) * next.width + x] =
            static_cast<uint16_t>(sum / 4);
      }
    }
    pyramid.push_back(std::move(next));
  }
  return pyramid;
}

double sharpness(const GrayImage& image) {
  if (image.width < 3 || image.height < 3) return 0.0;

  double total = 0.0;
  uint64_t count = 0;
  for (int y = 1; y < image.height - 1; ++y) {
    for (int x = 1; x < image.width - 1; ++x) {
      const size_t index = static_cast<size_t>(y) * image.width + x;
      const int laplacian =
          4 * static_cast<int>(image.pixels[index]) -
          image.pixels[index - 1] -
          image.pixels[index + 1] -
          image.pixels[index - image.width] -
          image.pixels[index + image.width];
      total += std::abs(laplacian);
      ++count;
    }
  }
  return count == 0 ? 0.0 : total / count;
}

float tileError(
    const GrayImage& reference,
    const GrayImage& source,
    int centerX,
    int centerY,
    int shiftX,
    int shiftY,
    int tileSize) {
  const int left = std::max(0, centerX - tileSize / 2);
  const int top = std::max(0, centerY - tileSize / 2);
  const int right = std::min(reference.width, left + tileSize);
  const int bottom = std::min(reference.height, top + tileSize);

  double difference = 0.0;
  double brightness = 0.0;
  uint64_t count = 0;
  const int sampleStep = std::max(1, tileSize / 8);
  for (int y = top; y < bottom; y += sampleStep) {
    const int sourceY = y + shiftY;
    if (sourceY < 0 || sourceY >= source.height) continue;
    for (int x = left; x < right; x += sampleStep) {
      const int sourceX = x + shiftX;
      if (sourceX < 0 || sourceX >= source.width) continue;
      const int refValue = reference.pixels[static_cast<size_t>(y) * reference.width + x];
      const int sourceValue = source.pixels[static_cast<size_t>(sourceY) * source.width + sourceX];
      difference += std::abs(refValue - sourceValue);
      brightness += refValue;
      ++count;
    }
  }

  if (count < 4) return std::numeric_limits<float>::infinity();
  const double meanDifference = difference / count;
  const double meanBrightness = brightness / count;
  return static_cast<float>(meanDifference / (meanBrightness + 256.0));
}

TileAlignment alignTile(
    const std::vector<GrayImage>& referencePyramid,
    const std::vector<GrayImage>& sourcePyramid,
    int centerX,
    int centerY) {
  const int coarsest = static_cast<int>(referencePyramid.size()) - 1;
  int shiftX = 0;
  int shiftY = 0;
  float finalError = std::numeric_limits<float>::infinity();

  for (int level = coarsest; level >= 0; --level) {
    const int scale = 1 << level;
    const GrayImage& reference = referencePyramid[level];
    const GrayImage& source = sourcePyramid[level];
    const int levelCenterX = centerX / scale;
    const int levelCenterY = centerY / scale;
    const int tileSize = std::max(3, kTileSize / scale);
    const int searchRadius = level == coarsest ? 4 : 2;
    const int predictedX = level == coarsest ? 0 : shiftX * 2;
    const int predictedY = level == coarsest ? 0 : shiftY * 2;
    float bestError = std::numeric_limits<float>::infinity();
    int bestX = predictedX;
    int bestY = predictedY;

    for (int dy = predictedY - searchRadius; dy <= predictedY + searchRadius; ++dy) {
      for (int dx = predictedX - searchRadius; dx <= predictedX + searchRadius; ++dx) {
        const float error = tileError(
            reference, source, levelCenterX, levelCenterY, dx, dy, tileSize);
        if (error < bestError) {
          bestError = error;
          bestX = dx;
          bestY = dy;
        }
      }
    }
    shiftX = bestX;
    shiftY = bestY;
    finalError = bestError;
  }

  const float confidence = finalError >= kMaxTileError
      ? 0.0f
      : std::max(0.0f, 1.0f - finalError / kMaxTileError);
  return {shiftX, shiftY, confidence};
}

static float medianByHistogram(const std::vector<float>& values) {
  if (values.empty()) return 0.0f;
  if (values.size() == 1U) return values.front();

  float minValue = values.front();
  float maxValue = values.front();
  for (float value : values) {
    minValue = std::min(minValue, value);
    maxValue = std::max(maxValue, value);
  }
  const float span = std::max(1.0e-6f, maxValue - minValue);
  constexpr int histogramBins = 4096;
  std::vector<uint32_t> histogram(static_cast<size_t>(histogramBins), 0U);

  for (float value : values) {
    const int bin = std::clamp(
        static_cast<int>(std::floor((value - minValue) / span * static_cast<float>(histogramBins - 1))),
        0,
        histogramBins - 1);
    ++histogram[static_cast<size_t>(bin)];
  }

  const size_t target = (values.size() + 1U) / 2U;
  size_t cumulative = 0U;
  for (int bin = 0; bin < histogramBins; ++bin) {
    cumulative += histogram[static_cast<size_t>(bin)];
    if (cumulative >= target) {
      const float binStart = minValue + (static_cast<float>(bin) / static_cast<float>(histogramBins)) * span;
      const float binEnd = minValue + (static_cast<float>(bin + 1) / static_cast<float>(histogramBins)) * span;
      return 0.5f * (binStart + binEnd);
    }
  }
  return values.back();
}

static float estimateGrNoise(const Frame& plane) {
  const int width = plane.width, height = plane.height;
  std::vector<float> diffs;
  diffs.reserve(static_cast<size_t>(width) * height / 32U);
  for (int y = 0; y < height; ++y) {
    const int startX = y & 1;  // Green sites on GBRG.
    for (int x = startX; x + 2 < width; x += 16) {
      const uint16_t left = plane.at(x, y);
      const uint16_t right = plane.at(x + 2, y);
      if (left < 70U || left > 900U || right < 70U || right > 900U) continue;
      diffs.push_back(std::abs(static_cast<float>(left) - static_cast<float>(right)));
    }
  }
  if (diffs.empty()) return 0.0f;
  const float medianAbs = medianByHistogram(diffs);
  return 1.4826f * medianAbs / 1.414f;
}

static float percentUsedTiles(const std::vector<TileAlignment>& alignments) {
  if (alignments.empty()) return 0.0f;
  int usedTiles = 0;
  for (const TileAlignment& alignment : alignments) {
    if (alignment.confidence > 0.0f) {
      ++usedTiles;
    }
  }
  return 100.0f * static_cast<float>(usedTiles) / static_cast<float>(alignments.size());
}

}  // namespace

extern "C" JNIEXPORT jint JNICALL
Java_expo_modules_rawcamera_RawCameraModule_nativeFuseRawFrames(
    JNIEnv* env,
    jobject,
    jobjectArray inputBuffers,
    jobject outputBuffer,
    jint width,
    jint height,
    jint rowStride,
    jint pixelStride,
    jlong qualityBurst,
    jint qualityCfa,
    jfloat qualityBlack,
    jfloat qualityWhite,
    jobjectArray noiseProfiles) {
  if (inputBuffers == nullptr || outputBuffer == nullptr ||
      width < 2 || height < 2 || rowStride <= 0 || pixelStride < 2) {
    return -1;
  }

  const jsize frameCount = env->GetArrayLength(inputBuffers);
  if (frameCount < 2) return -2;

  try {
    const auto planes = rawcamera::sr::burstBuffers(env, inputBuffers, width, height, rowStride, pixelStride);

    auto* output = static_cast<uint8_t*>(env->GetDirectBufferAddress(outputBuffer));
    const jlong outputCapacity = env->GetDirectBufferCapacity(outputBuffer);
    const jlong requiredOutput = static_cast<jlong>(width) * height * 2;
    if (output == nullptr || outputCapacity < requiredOutput) return -5;

    const bool reportQuality = qualityBurst && qualityCfa >= 0 && qualityCfa <= 3 &&
                               std::isfinite(qualityBlack) && qualityWhite > qualityBlack &&
                               std::isfinite(qualityWhite);
    if (reportQuality) {
      const jsize profileCount = noiseProfiles ? env->GetArrayLength(noiseProfiles) : 0;
      for (jsize i = 0; i < frameCount; ++i) {
        auto profile = i < profileCount
            ? static_cast<jdoubleArray>(env->GetObjectArrayElement(noiseProfiles, i)) : nullptr;
        if (env->ExceptionCheck()) return -6;
        reportRawQuality(env, {qualityBurst}, planes[i], i, qualityCfa, qualityBlack, qualityWhite, profile);
        if (profile) env->DeleteLocalRef(profile);
        if (env->ExceptionCheck()) return -6;
      }
    } else if (qualityBurst) {
      __android_log_print(ANDROID_LOG_DEBUG, quality::kTag,
          "burst=%lld stage=raw_green status=unavailable cfa=%d black=%.4f white=%.4f",
          quality::id(qualityBurst), qualityCfa, qualityBlack, qualityWhite);
    }

    std::vector<std::vector<GrayImage>> pyramids;
    pyramids.reserve(frameCount);
    for (const Frame& plane : planes) {
      pyramids.push_back(buildPyramid(plane));
    }

    int referenceIndex = 0;
    if (frameCount == 8) {
      const auto start = std::chrono::steady_clock::now();
      referenceIndex = rawcamera::sr::selectReference(planes, qualityBurst);
      __android_log_print(ANDROID_LOG_DEBUG, "RAW_TIMING", "sr_reference=%d selection_ms=%.3f",
          referenceIndex, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    } else {
      double bestSharpness = sharpness(pyramids[0][0]);
      for (int i = 1; i < frameCount; ++i) {
        const double score = sharpness(pyramids[i][0]);
        if (score > bestSharpness) {
          bestSharpness = score;
          referenceIndex = i;
        }
      }
      if (qualityBurst) {
        const auto diagnosticsStarted = quality::Clock::now();
        __android_log_print(ANDROID_LOG_DEBUG, quality::kTag,
            "burst=%lld stage=reference reference=%d score=%.6f method=legacy_laplacian",
            quality::id(qualityBurst), referenceIndex, bestSharpness);
        quality::overhead({qualityBurst}, "reference_logging", diagnosticsStarted);
      }
    }

    const GrayImage& referenceGray = pyramids[referenceIndex][0];
    const int tileColumns = (referenceGray.width + kTileSize - 1) / kTileSize;
    const int tileRows = (referenceGray.height + kTileSize - 1) / kTileSize;
    std::vector<std::vector<TileAlignment>> alignments(frameCount);

    for (int frame = 0; frame < frameCount; ++frame) {
      alignments[frame].resize(static_cast<size_t>(tileColumns) * tileRows);
      for (int tileY = 0; tileY < tileRows; ++tileY) {
        for (int tileX = 0; tileX < tileColumns; ++tileX) {
          const int centerX = std::min(
              tileX * kTileSize + kTileSize / 2, referenceGray.width - 1);
          const int centerY = std::min(
              tileY * kTileSize + kTileSize / 2, referenceGray.height - 1);
          const size_t index = static_cast<size_t>(tileY) * tileColumns + tileX;
          if (frame == referenceIndex) {
            alignments[frame][index] = {0, 0, 1.0f};
          } else {
            alignments[frame][index] = alignTile(
                pyramids[referenceIndex], pyramids[frame], centerX, centerY);
          }
        }
      }
    }

    for (int y = 0; y < height; ++y) {
      const int reducedY = y / 2;
      const int tileY = std::min(reducedY / kTileSize, tileRows - 1);
      for (int x = 0; x < width; ++x) {
        const int reducedX = x / 2;
        const int tileX = std::min(reducedX / kTileSize, tileColumns - 1);
        const size_t tileIndex = static_cast<size_t>(tileY) * tileColumns + tileX;
        const size_t outputIndex = (static_cast<size_t>(y) * width + x) * 2;
        const uint16_t referenceValue =
            planes[referenceIndex].at(x, y);
        double weightedSum = referenceValue;
        double totalWeight = 1.0;

        for (int frame = 0; frame < frameCount; ++frame) {
          if (frame == referenceIndex) continue;
          const TileAlignment& alignment = alignments[frame][tileIndex];
          if (alignment.confidence <= 0.0f) continue;
          const int sourceX = x + alignment.dx * 2;
          const int sourceY = y + alignment.dy * 2;
          if (sourceX < 0 || sourceX >= width || sourceY < 0 || sourceY >= height) continue;

          const uint16_t sample =
              planes[frame].at(sourceX, sourceY);
          const double difference = std::abs(static_cast<int>(sample) - referenceValue);
          const double outlierLimit = std::max(384.0, referenceValue * 0.22);
          if (difference >= outlierLimit) continue;

          const double robustWeight =
              alignment.confidence * (1.0 - difference / outlierLimit);
          weightedSum += sample * robustWeight;
          totalWeight += robustWeight;
        }

        const uint16_t fusedValue = static_cast<uint16_t>(
            std::clamp(std::lround(weightedSum / totalWeight), 0L, 65535L));
        std::memcpy(output + outputIndex, &fusedValue, sizeof(fusedValue));
      }
    }

    if (reportQuality) {
      reportRawQuality(env, {qualityBurst, "FUSED_RAW"}, {output, width, height, width * 2, 2},
                       -1, qualityCfa, qualityBlack, qualityWhite, nullptr);
    }
    const float referenceNoise = estimateGrNoise(planes[referenceIndex]);
    const float fusedNoise = estimateGrNoise({output, width, height, width * 2, 2});
    const float fusedRatio = referenceNoise > 0.0f ? (fusedNoise / referenceNoise) : 0.0f;
    __android_log_print(
        ANDROID_LOG_DEBUG,
        "DEVELOP",
        "FUSION_NOISE ref=%.3f fused=%.3f ratio=%.3f frames=%d",
        referenceNoise,
        fusedNoise,
        fusedRatio,
        frameCount);

    std::vector<float> tileUsage(frameCount, 0.0f);
    for (int frame = 1; frame < frameCount && frame <= 7; ++frame) {
      tileUsage[frame] = percentUsedTiles(alignments[frame]);
    }
    const float tile1 = tileUsage[1];
    const float tile2 = frameCount > 2 ? tileUsage[2] : 0.0f;
    const float tile3 = frameCount > 3 ? tileUsage[3] : 0.0f;
    const float tile4 = frameCount > 4 ? tileUsage[4] : 0.0f;
    const float tile5 = frameCount > 5 ? tileUsage[5] : 0.0f;
    const float tile6 = frameCount > 6 ? tileUsage[6] : 0.0f;
    const float tile7 = frameCount > 7 ? tileUsage[7] : 0.0f;
    __android_log_print(
        ANDROID_LOG_DEBUG,
        "DEVELOP",
        "FUSION_TILES frame=1 used_pct=%.2f frame=2 used_pct=%.2f frame=3 used_pct=%.2f "
        "frame=4 used_pct=%.2f frame=5 used_pct=%.2f frame=6 used_pct=%.2f frame=7 used_pct=%.2f",
        tile1,
        tile2,
        tile3,
        tile4,
        tile5,
        tile6,
        tile7);
    return referenceIndex;
  } catch (...) {
    return -6;
  }
}
