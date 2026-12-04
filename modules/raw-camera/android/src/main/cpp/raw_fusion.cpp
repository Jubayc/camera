#include <jni.h>

// RCD is the only RAW demosaicing mode used by this app.

#include <android/log.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace {

struct RawPlane {
  const uint8_t* data;
  jlong capacity;
};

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

uint16_t readRawPixel(const RawPlane& plane, int x, int y, int rowStride, int pixelStride) {
  const jlong offset = static_cast<jlong>(y) * rowStride +
                       static_cast<jlong>(x) * pixelStride;
  uint16_t value = 0;
  std::memcpy(&value, plane.data + offset, sizeof(value));
  return value;
}

std::vector<GrayImage> buildPyramid(
    const RawPlane& plane,
    int width,
    int height,
    int rowStride,
    int pixelStride) {
  GrayImage base;
  base.width = width / 2;
  base.height = height / 2;
  base.pixels.resize(static_cast<size_t>(base.width) * base.height);

  for (int y = 0; y < base.height; ++y) {
    for (int x = 0; x < base.width; ++x) {
      const int sensorX = x * 2;
      const int sensorY = y * 2;
      const uint32_t sum =
          readRawPixel(plane, sensorX, sensorY, rowStride, pixelStride) +
          readRawPixel(plane, sensorX + 1, sensorY, rowStride, pixelStride) +
          readRawPixel(plane, sensorX, sensorY + 1, rowStride, pixelStride) +
          readRawPixel(plane, sensorX + 1, sensorY + 1, rowStride, pixelStride);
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

static float estimateGrNoise(const uint16_t* pixels, int width, int height) {
  std::vector<float> diffs;
  diffs.reserve(static_cast<size_t>(width) * height / 32U);
  for (int y = 0; y < height; ++y) {
    const int startX = (y % 2 == 0) ? 1 : 0;
    for (int x = startX; x + 2 < width; x += 16) {
      const uint16_t left = pixels[static_cast<size_t>(y) * width + x];
      const uint16_t right = pixels[static_cast<size_t>(y) * width + x + 2];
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
    jint pixelStride) {
  if (inputBuffers == nullptr || outputBuffer == nullptr ||
      width < 2 || height < 2 || rowStride <= 0 || pixelStride < 2) {
    return -1;
  }

  const jsize frameCount = env->GetArrayLength(inputBuffers);
  if (frameCount < 2) return -2;

  try {
    std::vector<RawPlane> planes;
    planes.reserve(frameCount);
    for (jsize i = 0; i < frameCount; ++i) {
      jobject buffer = env->GetObjectArrayElement(inputBuffers, i);
      if (buffer == nullptr) return -3;
      auto* data = static_cast<const uint8_t*>(env->GetDirectBufferAddress(buffer));
      const jlong capacity = env->GetDirectBufferCapacity(buffer);
      env->DeleteLocalRef(buffer);
      const jlong required =
          static_cast<jlong>(height - 1) * rowStride +
          static_cast<jlong>(width - 1) * pixelStride + 2;
      if (data == nullptr || capacity < required) return -4;
      planes.push_back({data, capacity});
    }

    auto* output = static_cast<uint8_t*>(env->GetDirectBufferAddress(outputBuffer));
    const jlong outputCapacity = env->GetDirectBufferCapacity(outputBuffer);
    const jlong requiredOutput = static_cast<jlong>(width) * height * 2;
    if (output == nullptr || outputCapacity < requiredOutput) return -5;

    std::vector<std::vector<GrayImage>> pyramids;
    pyramids.reserve(frameCount);
    for (const RawPlane& plane : planes) {
      pyramids.push_back(buildPyramid(plane, width, height, rowStride, pixelStride));
    }

    int referenceIndex = 0;
    double bestSharpness = sharpness(pyramids[0][0]);
    for (int i = 1; i < frameCount; ++i) {
      const double score = sharpness(pyramids[i][0]);
      if (score > bestSharpness) {
        bestSharpness = score;
        referenceIndex = i;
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
            readRawPixel(planes[referenceIndex], x, y, rowStride, pixelStride);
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
              readRawPixel(planes[frame], sourceX, sourceY, rowStride, pixelStride);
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

    const uint16_t* fusedPixels = reinterpret_cast<const uint16_t*>(output);
    const uint16_t* referencePixels = reinterpret_cast<const uint16_t*>(planes[referenceIndex].data);
    const float referenceNoise = estimateGrNoise(referencePixels, width, height);
    const float fusedNoise = estimateGrNoise(fusedPixels, width, height);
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
