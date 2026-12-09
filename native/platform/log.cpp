#include "platform/log.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>

#if defined(__ANDROID__)
#include <android/log.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace ae::platform {
namespace {
std::atomic<int> desktopLevel{static_cast<int>(LogLevel::Info)};

[[maybe_unused]] const char *levelName(LogLevel level) {
  switch (level) {
  case LogLevel::Debug: return "D";
  case LogLevel::Info: return "I";
  case LogLevel::Warn: return "W";
  case LogLevel::Error: return "E";
  }
  return "?";
}
} // namespace

void setDesktopLogLevel(LogLevel level) { desktopLevel.store(static_cast<int>(level)); }

void logPrint(LogLevel level, const char *tag, const char *format, ...) {
  va_list arguments;
  va_start(arguments, format);
#if defined(__ANDROID__)
  __android_log_vprint(static_cast<int>(level), tag, format, arguments);
#else
  if (static_cast<int>(level) >= desktopLevel.load()) {
    char message[2048];
    std::vsnprintf(message, sizeof(message), format, arguments);
    std::fprintf(stderr, "%s/%s: %s\n", levelName(level), tag, message);
#if defined(_WIN32)
    char line[2200];
    std::snprintf(line, sizeof(line), "%s/%s: %s\n", levelName(level), tag, message);
    OutputDebugStringA(line);
#endif
  }
#endif
  va_end(arguments);
}

} // namespace ae::platform
