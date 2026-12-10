// Reabertura do projeto, portátil (editor/project_source_reopen.h): o carimbo
// tamanho+data dispensa reler a fonte quando o derivado está íntegro, e as
// fontes são preparadas em paralelo mantendo a ordem.
#include "editor/project_source_reopen.h"
#include "resources/source_stamp.h"
#include "harness.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace ae;
using namespace ae::editor;

namespace {

std::filesystem::path freshProject(const char *name) {
  const auto root = std::filesystem::temp_directory_path() / name;
  std::error_code error;
  std::filesystem::remove_all(root, error);
  std::filesystem::create_directories(root / "Fontes", error);
  return root;
}

void copyFixture(const char *fixture, const std::filesystem::path &target) {
  std::filesystem::copy_file(std::string(AETHER_REPOSITORY_ROOT) + "/tests/native/fixtures/gltf/" + fixture, target,
                             std::filesystem::copy_options::overwrite_existing);
}

double msSince(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

} // namespace

AE_TEST(source_stamps_round_trip_and_refuse_a_changed_file) {
  resources::SourceStampCache cache;
  resources::SourceStamp stamp;
  stamp.size = 8110040;
  stamp.modifiedNs = 1765300000123456789;
  stamp.hash = "ab12";
  stamp.folder = true;
  stamp.manifestSize = 77;
  stamp.manifestModifiedNs = 42;
  cache.store("Fontes/Avocado.glb", stamp);
  cache.store("Fontes/com\ttab.glb", stamp); // caminho que o formato não guarda
  resources::SourceStampCache back;
  AE_EXPECT_TRUE(back.parse(cache.serialize()), "texto do carimbo relido");
  AE_EXPECT_EQ(back.size(), usize{1}, "só o caminho guardável volta");
  bool folder = false;
  AE_EXPECT_TRUE(back.find("Fontes/Avocado.glb", stamp, &folder) == "ab12" && folder, "mesmo carimbo libera o hash");
  auto touched = stamp;
  touched.modifiedNs += 1;
  AE_EXPECT_TRUE(back.find("Fontes/Avocado.glb", touched).empty(), "data diferente exige reler");
  auto grown = stamp;
  grown.size += 1;
  AE_EXPECT_TRUE(back.find("Fontes/Avocado.glb", grown).empty(), "tamanho diferente exige reler");
  auto manifest = stamp;
  manifest.manifestModifiedNs += 1;
  AE_EXPECT_TRUE(back.find("Fontes/Avocado.glb", manifest).empty(), "manifesto da pasta mudou exige reler");
  resources::SourceStampCache foreign;
  AE_EXPECT_TRUE(!foreign.parse("astra-source-stamps 99\nx\t0\t1\t2\t0\t0\ta.glb\n"), "versão desconhecida recusa");
  AE_EXPECT_EQ(foreign.size(), usize{0}, "e começa vazio");
}

AE_TEST(reopen_skips_reading_the_source_when_stamp_and_derived_cache_agree) {
  const auto root = freshProject("astra-reopen-stamp");
  copyFixture("Avocado.glb", root / "Fontes" / "Avocado.glb");
  ReopenOptions options;
  options.root = root.string();
  const ReopenSourceRequest request{"Fontes/Avocado.glb", {}};
  resources::SourceStampCache stamps;

  auto start = std::chrono::steady_clock::now();
  const auto first = prepareReopenSource(request, options, stamps);
  const double coldMs = msSince(start);
  AE_EXPECT_TRUE(first.status == ReopenSourceStatus::Ready, first.diagnostic.c_str());
  AE_EXPECT_TRUE(first.sourceRead && !first.cacheHit && first.derivedWritten, "primeira abertura importa e grava");
  AE_EXPECT_TRUE(!first.reopened.model.draws.empty(), "modelo importado");

  // O carimbo vai para o disco e volta, como entre duas aberturas do app.
  const auto stampFile = root / std::string(resources::SourceStampCache::RelativePath);
  AE_EXPECT_TRUE(stamps.save(stampFile), "carimbos gravados");
  resources::SourceStampCache reloaded;
  AE_EXPECT_TRUE(reloaded.load(stampFile), "carimbos relidos");
  start = std::chrono::steady_clock::now();
  const auto second = prepareReopenSource(request, options, reloaded);
  const double warmMs = msSince(start);
  AE_EXPECT_TRUE(second.status == ReopenSourceStatus::Ready && second.cacheHit, "segunda abertura acerta o derivado");
  AE_EXPECT_TRUE(!second.sourceRead, "e não lê a fonte");
  AE_EXPECT_TRUE(second.reopened.hash == first.reopened.hash, "mesmo hash de conteúdo");
  AE_EXPECT_EQ(second.reopened.model.draws.size(), first.reopened.model.draws.size(), "mesmo modelo");

  // Sem carimbo (projeto antigo): lê e calcula o hash, mas ainda acerta o derivado.
  resources::SourceStampCache empty;
  start = std::chrono::steady_clock::now();
  const auto legacy = prepareReopenSource(request, options, empty);
  const double legacyMs = msSince(start);
  AE_EXPECT_TRUE(legacy.sourceRead && legacy.cacheHit, "sem carimbo: lê a fonte e acerta o derivado");
  AE_EXPECT_TRUE(empty.dirty(), "e passa a ter carimbo");

  // Data alterada sem mudar o conteúdo: relê, o hash é o mesmo, o derivado vale.
  std::filesystem::last_write_time(root / "Fontes" / "Avocado.glb",
                                   std::filesystem::last_write_time(root / "Fontes" / "Avocado.glb") +
                                       std::chrono::seconds(5));
  const auto touched = prepareReopenSource(request, options, reloaded);
  AE_EXPECT_TRUE(touched.sourceRead && touched.cacheHit && touched.reopened.hash == first.reopened.hash,
                 "data nova: relê, mesmo conteúdo, acerta");

  // Conteúdo trocado: hash novo e importação nova.
  copyFixture("CesiumMan.glb", root / "Fontes" / "Avocado.glb");
  const auto replaced = prepareReopenSource(request, options, reloaded);
  AE_EXPECT_TRUE(replaced.status == ReopenSourceStatus::Ready && replaced.sourceRead && !replaced.cacheHit,
                 "conteúdo novo importa de novo");
  AE_EXPECT_TRUE(replaced.reopened.hash != first.reopened.hash, "hash novo");

  std::filesystem::remove(root / "Fontes" / "Avocado.glb");
  AE_EXPECT_TRUE(prepareReopenSource(request, options, reloaded).status == ReopenSourceStatus::Missing,
                 "fonte apagada é relatada como ausente");
  std::printf("REOPEN: Avocado 8 MB — importação %.0f ms; com carimbo %.0f ms (fonte não lida); sem carimbo %.0f ms\n",
              coldMs, warmMs, legacyMs);
  std::error_code error;
  std::filesystem::remove_all(root, error);
}

AE_TEST(reopen_prepares_sources_in_parallel_and_keeps_their_order) {
  const auto root = freshProject("astra-reopen-parallel");
  const char *fixtures[] = {"Fox.glb", "CesiumMan.glb", "AnimatedMorphCube.glb", "Avocado.glb"};
  std::vector<ReopenSourceRequest> requests;
  for (const char *fixture : fixtures) {
    copyFixture(fixture, root / "Fontes" / fixture);
    requests.push_back({std::string("Fontes/") + fixture, {}});
  }
  requests.push_back({"Fontes/inexistente.glb", {}});
  ReopenOptions options;
  options.root = root.string();
  std::atomic<u32> finished{0};
  options.finished = [&](const ReopenSourceOutcome &) { ++finished; };
  resources::SourceStampCache stamps;
  const auto outcomes = prepareReopenSources(requests, options, stamps, 3);
  AE_EXPECT_EQ(outcomes.size(), requests.size(), "um resultado por fonte");
  AE_EXPECT_EQ(finished.load(), static_cast<u32>(requests.size()), "cada fonte avisou o fim");
  for (usize i = 0; i + 1 < requests.size(); ++i) {
    AE_EXPECT_TRUE(outcomes[i].reopened.sourceName == requests[i].source, "ordem preservada");
    AE_EXPECT_TRUE(outcomes[i].status == ReopenSourceStatus::Ready, outcomes[i].diagnostic.c_str());
  }
  AE_EXPECT_TRUE(outcomes.back().status == ReopenSourceStatus::Missing, "ausente continua ausente");
  const auto again = prepareReopenSources(requests, options, stamps, 3);
  usize skipped = 0;
  for (usize i = 0; i + 1 < again.size(); ++i) skipped += again[i].cacheHit && !again[i].sourceRead;
  AE_EXPECT_EQ(skipped, requests.size() - 1, "na segunda abertura nenhuma fonte é lida");
  std::atomic<bool> cancel{true};
  options.cancel = &cancel;
  const auto stopped = prepareReopenSources(requests, options, stamps, 3);
  AE_EXPECT_TRUE(stopped.front().status == ReopenSourceStatus::Cancelled, "cancelamento respeitado");
  std::error_code error;
  std::filesystem::remove_all(root, error);
}
