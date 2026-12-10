// Orçamento de heap do quadro no nativo: o equivalente C++ de Harness.NoAlloc.
// O runner liga platform/heap_counter.cpp, que conta new/delete por thread.
#include "editor/editor_map_scene.h"
#include "platform/heap_counter.h"
#include "renderer/map_package.h"
#include "harness.h"

#include <chrono>
#include <cstdio>
#include <vector>

using namespace ae;
using namespace ae::editor;

namespace {

bool loadRealMap(const char *relative, std::vector<u8> &bytes) {
  const std::string path = std::string(AETHER_REPOSITORY_ROOT) + "/" + relative;
  FILE *file = std::fopen(path.c_str(), "rb");
  if (!file) return false;
  std::fseek(file, 0, SEEK_END);
  const auto length = std::ftell(file);
  std::rewind(file);
  bytes.resize(static_cast<usize>(length));
  const auto read = std::fread(bytes.data(), 1, bytes.size(), file);
  std::fclose(file);
  return read == bytes.size();
}

} // namespace

// Play publica a cena inteira a cada quadro (editor_session_render.cpp:
// playScene_.extract). Com o mesmo vetor de saída de um quadro para o outro,
// o regime não pode tocar o heap: no POCO, alocar ~1000 registros por quadro
// custa tempo e fragmenta, e é o tipo de custo que vira engasgo.
AE_TEST(frame_memory_play_extract_of_the_real_map_does_not_allocate_in_steady_state) {
  std::vector<u8> bytes;
  AE_EXPECT_TRUE(loadRealMap("samples/dirt-road/Imported/scene.aemap", bytes), "mapa real disponível");
  renderer::MapPackageView package;
  AE_EXPECT_TRUE(renderer::decodeMapPackage(bytes, package), "pacote válido");
  EditorDocument doc;
  EditorMapScene scene;
  AE_EXPECT_TRUE(scene.import(doc, package.draws, package.materials), "importa");
  std::vector<EditorMapUpdate> out;
  for (int warm = 0; warm < 3; ++warm) AE_EXPECT_TRUE(scene.extract(doc, out), "aquece");
  constexpr int Frames = 20;
  const auto before = platform::heap::threadSnapshot();
  const auto start = std::chrono::steady_clock::now();
  for (int frame = 0; frame < Frames; ++frame) AE_EXPECT_TRUE(scene.extract(doc, out), "extrai");
  const double ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / Frames;
  const auto after = platform::heap::threadSnapshot();
  const double allocations = static_cast<double>(after.allocations - before.allocations) / Frames;
  const double kib = static_cast<double>(after.bytes - before.bytes) / Frames / 1024.0;
  std::printf("FRAME_MEMORY extract: %zu desenhos, %.1f alocações/quadro, %.1f KiB/quadro, %.3f ms/quadro (host)\n",
              out.size(), allocations, kib, ms);
  // Antes de 12/2026: 14 alocações e 788 KiB por quadro.
  AE_EXPECT_EQ(after.allocations - before.allocations, u64{0}, "extract do Play em regime não aloca");
}
