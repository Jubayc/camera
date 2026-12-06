#pragma once

#include "super_res.h"

#include <jni.h>
#include <stdexcept>

namespace rawcamera::sr {

inline std::vector<Frame> burstBuffers(JNIEnv* env, jobjectArray buffers, int width, int height,
                                       int rowStride, int pixelStride) {
  const jlong rowBytes = static_cast<jlong>(width - 1) * pixelStride + 2;
  if (!buffers || width < 2 || height < 2 || pixelStride < 2 || rowStride < rowBytes)
    throw std::invalid_argument("Invalid RAW16 dimensions or stride");
  const jlong required = static_cast<jlong>(height - 1) * rowStride + rowBytes;
  std::vector<Frame> frames;
  const int count = env->GetArrayLength(buffers);
  frames.reserve(count);
  for (int i = 0; i < count; ++i) {
    jobject buffer = env->GetObjectArrayElement(buffers, i);
    if (!buffer) throw std::invalid_argument("Missing burst frame");
    auto* data = static_cast<const uint8_t*>(env->GetDirectBufferAddress(buffer));
    const jlong capacity = env->GetDirectBufferCapacity(buffer);
    env->DeleteLocalRef(buffer);
    if (!data || capacity < required) throw std::invalid_argument("Incomplete RAW16 frame");
    frames.push_back({data, width, height, rowStride, pixelStride});
  }
  return frames;
}

}  // namespace rawcamera::sr
