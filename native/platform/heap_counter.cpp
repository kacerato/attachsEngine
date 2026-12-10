#include "platform/heap_counter.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#if defined(_WIN32)
#include <malloc.h>
#endif

#if defined(__linux__) && __has_include(<execinfo.h>) && __has_include(<dlfcn.h>)
#include <dlfcn.h>
#include <execinfo.h>
#define AE_HEAP_TRACE 1
#else
#define AE_HEAP_TRACE 0
#endif

namespace ae::platform::heap {
namespace {

std::atomic<u64> gAllocations{0};
std::atomic<u64> gFrees{0};
std::atomic<u64> gBytes{0};
thread_local u64 tAllocations = 0, tFrees = 0, tBytes = 0;

#if AE_HEAP_TRACE
// Tabela fixa (sem heap) de locais: chave = hash da pilha.
constexpr int Depth = 10;
constexpr int Skip = 2; // record() e operator new
constexpr unsigned Slots = 4096;
struct Site {
  std::atomic<u64> key{0};
  u64 count = 0, bytes = 0;
  void *frames[Depth]{};
  int depth = 0;
};
Site gSites[Slots];
std::atomic<bool> gTracing{false};
std::atomic<u64> gDropped{0};
thread_local bool tInside = false;

void record(std::size_t size) {
  if (!gTracing.load(std::memory_order_relaxed) || tInside) return;
  tInside = true; // backtrace() pode alocar na primeira chamada
  void *frames[Depth + Skip];
  const int got = backtrace(frames, Depth + Skip);
  const int depth = got > Skip ? got - Skip : 0;
  u64 hash = 1469598103934665603ull;
  for (int i = 0; i < depth; ++i) {
    hash ^= reinterpret_cast<u64>(frames[Skip + i]);
    hash *= 1099511628211ull;
  }
  if (hash == 0) hash = 1;
  for (unsigned probe = 0; probe < 64; ++probe) {
    Site &site = gSites[(hash + probe) % Slots];
    u64 expected = 0;
    if (site.key.load(std::memory_order_acquire) == hash ||
        site.key.compare_exchange_strong(expected, hash)) {
      if (site.depth == 0) {
        std::memcpy(site.frames, frames + Skip, sizeof(void *) * static_cast<unsigned>(depth));
        site.depth = depth;
      }
      // Diagnóstico: contagem aproximada entre threads é aceitável.
      ++site.count;
      site.bytes += size;
      tInside = false;
      return;
    }
  }
  gDropped.fetch_add(1, std::memory_order_relaxed);
  tInside = false;
}
#else
inline void record(std::size_t) {}
#endif

inline void *countedAlloc(std::size_t size) {
  gAllocations.fetch_add(1, std::memory_order_relaxed);
  gBytes.fetch_add(size, std::memory_order_relaxed);
  ++tAllocations;
  tBytes += size;
  record(size);
  return std::malloc(size == 0 ? 1 : size);
}

inline void *countedAlignedAlloc(std::size_t size, std::size_t alignment) {
  gAllocations.fetch_add(1, std::memory_order_relaxed);
  gBytes.fetch_add(size, std::memory_order_relaxed);
  ++tAllocations;
  tBytes += size;
  record(size);
  if (alignment < sizeof(void *)) alignment = sizeof(void *);
#if defined(_WIN32)
  return _aligned_malloc(size == 0 ? alignment : size, alignment);
#else
  const std::size_t rounded = ((size == 0 ? 1 : size) + alignment - 1) & ~(alignment - 1);
  return std::aligned_alloc(alignment, rounded);
#endif
}

inline void countedFree(void *pointer) {
  if (pointer == nullptr) return;
  gFrees.fetch_add(1, std::memory_order_relaxed);
  ++tFrees;
  std::free(pointer);
}

inline void countedAlignedFree(void *pointer) {
  if (pointer == nullptr) return;
  gFrees.fetch_add(1, std::memory_order_relaxed);
  ++tFrees;
#if defined(_WIN32)
  _aligned_free(pointer);
#else
  std::free(pointer);
#endif
}

} // namespace

Counters snapshot() {
  return {gAllocations.load(std::memory_order_relaxed), gFrees.load(std::memory_order_relaxed),
          gBytes.load(std::memory_order_relaxed)};
}

Counters threadSnapshot() { return {tAllocations, tFrees, tBytes}; }

bool traceSupported() { return AE_HEAP_TRACE != 0; }

void setTracing(bool enabled) {
#if AE_HEAP_TRACE
  gTracing.store(enabled, std::memory_order_release);
#else
  (void)enabled;
#endif
}

void printTopSites(unsigned top, u64 frames) {
#if AE_HEAP_TRACE
  const bool was = gTracing.exchange(false);
  unsigned order[Slots];
  unsigned used = 0;
  for (unsigned i = 0; i < Slots; ++i)
    if (gSites[i].key.load() != 0 && gSites[i].count != 0) order[used++] = i;
  // Ordena por contagem (seleção parcial; poucos milhares de entradas).
  for (unsigned i = 0; i < used && i < top; ++i) {
    unsigned best = i;
    for (unsigned j = i + 1; j < used; ++j)
      if (gSites[order[j]].count > gSites[order[best]].count) best = j;
    const unsigned swap = order[i]; order[i] = order[best]; order[best] = swap;
  }
  const double perFrame = frames ? 1.0 / static_cast<double>(frames) : 0.0;
  std::fprintf(stderr, "[Heap] %u locais distintos, %llu descartados; top %u por quadro:\n", used,
               static_cast<unsigned long long>(gDropped.load()), top);
  for (unsigned i = 0; i < used && i < top; ++i) {
    const Site &site = gSites[order[i]];
    std::fprintf(stderr, "[Heap] #%u %.2f aloc/quadro, %.0f B/quadro\n", i + 1, site.count * perFrame,
                 site.bytes * perFrame);
    for (int f = 0; f < site.depth; ++f) {
      Dl_info info{};
      if (dladdr(site.frames[f], &info) != 0 && info.dli_fbase != nullptr) {
        const auto offset = reinterpret_cast<const char *>(site.frames[f]) -
                            static_cast<const char *>(info.dli_fbase);
        const char *file = info.dli_fname ? std::strrchr(info.dli_fname, '/') : nullptr;
        std::fprintf(stderr, "[Heap]     %s+0x%lx %s\n", file ? file + 1 : "?", static_cast<unsigned long>(offset),
                     info.dli_sname ? info.dli_sname : "");
      }
    }
  }
  gTracing.store(was);
#else
  (void)top;
  (void)frames;
  std::fprintf(stderr, "[Heap] rastreio por pilha indisponível nesta plataforma.\n");
#endif
}

} // namespace ae::platform::heap

// --- Substituições globais (C++17: todas as formas que a biblioteca chama) ---
using ae::platform::heap::countedAlignedAlloc;

void *operator new(std::size_t size) {
  void *pointer = ae::platform::heap::countedAlloc(size);
  if (pointer == nullptr) std::abort(); // engine sem exceções: falta de memória é fatal
  return pointer;
}
void *operator new[](std::size_t size) { return ::operator new(size); }
void *operator new(std::size_t size, const std::nothrow_t &) noexcept {
  return ae::platform::heap::countedAlloc(size);
}
void *operator new[](std::size_t size, const std::nothrow_t &) noexcept {
  return ae::platform::heap::countedAlloc(size);
}
void *operator new(std::size_t size, std::align_val_t alignment) {
  void *pointer = countedAlignedAlloc(size, static_cast<std::size_t>(alignment));
  if (pointer == nullptr) std::abort(); // engine sem exceções: falta de memória é fatal
  return pointer;
}
void *operator new[](std::size_t size, std::align_val_t alignment) { return ::operator new(size, alignment); }
void *operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t &) noexcept {
  return countedAlignedAlloc(size, static_cast<std::size_t>(alignment));
}
void *operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t &) noexcept {
  return countedAlignedAlloc(size, static_cast<std::size_t>(alignment));
}

void operator delete(void *pointer) noexcept { ae::platform::heap::countedFree(pointer); }
void operator delete[](void *pointer) noexcept { ae::platform::heap::countedFree(pointer); }
void operator delete(void *pointer, std::size_t) noexcept { ae::platform::heap::countedFree(pointer); }
void operator delete[](void *pointer, std::size_t) noexcept { ae::platform::heap::countedFree(pointer); }
void operator delete(void *pointer, const std::nothrow_t &) noexcept { ae::platform::heap::countedFree(pointer); }
void operator delete[](void *pointer, const std::nothrow_t &) noexcept { ae::platform::heap::countedFree(pointer); }
void operator delete(void *pointer, std::align_val_t) noexcept { ae::platform::heap::countedAlignedFree(pointer); }
void operator delete[](void *pointer, std::align_val_t) noexcept { ae::platform::heap::countedAlignedFree(pointer); }
void operator delete(void *pointer, std::size_t, std::align_val_t) noexcept {
  ae::platform::heap::countedAlignedFree(pointer);
}
void operator delete[](void *pointer, std::size_t, std::align_val_t) noexcept {
  ae::platform::heap::countedAlignedFree(pointer);
}
void operator delete(void *pointer, std::align_val_t, const std::nothrow_t &) noexcept {
  ae::platform::heap::countedAlignedFree(pointer);
}
void operator delete[](void *pointer, std::align_val_t, const std::nothrow_t &) noexcept {
  ae::platform::heap::countedAlignedFree(pointer);
}
