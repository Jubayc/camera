#pragma once

// Host test adapter for the logcat calls in the production native sources.
#include <cstdarg>
#include <cstdio>

enum { ANDROID_LOG_DEBUG = 3, ANDROID_LOG_INFO, ANDROID_LOG_WARN, ANDROID_LOG_ERROR };

inline int __android_log_print(int, const char* tag, const char* format, ...) {
  std::fprintf(stderr, "%s ", tag);
  va_list args;
  va_start(args, format);
  const int count = std::vfprintf(stderr, format, args);
  va_end(args);
  std::fputc('\n', stderr);
  return count;
}
