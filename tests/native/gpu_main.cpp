// Runner do aether_gpu_tests: o mesmo harness, sem as sondas de importação.
#include "harness.h"

#include <cstdio>
#include <cstring>

int main(int argc, char **argv) {
  int failCount = 0;
  int total = 0;
  for (const auto &tc : ae::test::registry()) {
    if (argc > 1 && !std::strstr(tc.name, argv[1])) continue;
    ae::test::currentTestFailed() = false;
    ae::test::currentTestName() = tc.name;
    tc.fn();
    ++total;
    if (ae::test::currentTestFailed()) {
      ++failCount;
      std::fprintf(stderr, "[FALHOU] %s\n", tc.name);
    } else {
      std::printf("[ok] %s\n", tc.name);
    }
  }
  std::printf("\n%d/%d testes passaram\n", total - failCount, total);
  return failCount == 0 ? 0 : 1;
}
