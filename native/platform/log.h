#pragma once

// Log portátil da engine. No Android vai para o logcat (mesmas tags de
// antes, então os roteiros de medição que filtram `Aether.Android` continuam
// funcionando); no Windows vai para stderr e para o depurador; no Linux,
// para stderr. Usado pelo renderer, que deixou de depender de <android/log.h>.

namespace ae::platform {

enum class LogLevel : int { Debug = 3, Info = 4, Warn = 5, Error = 6 };

#if defined(__MINGW32__) && !defined(__clang__)
// No GCC/MinGW, `printf` como arquétipo é o printf da Microsoft (sem %zu); o
// vsnprintf usado em log.cpp é o da UCRT/C99, então o certo é gnu_printf. O
// clang (LLVM-MinGW, o toolchain do Windows) já trata `printf` como C99.
__attribute__((format(gnu_printf, 3, 4)))
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 3, 4)))
#endif
void logPrint(LogLevel level, const char *tag, const char *format, ...);

// Nível mínimo para a saída de desktop (o logcat tem o próprio filtro).
void setDesktopLogLevel(LogLevel level);

} // namespace ae::platform
