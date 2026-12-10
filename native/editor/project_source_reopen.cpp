#include "editor/project_source_reopen.h"

#include "core/sha256.h"
#include "editor/editor_import_transaction.h"
#include "resources/gltf_folder_source.h"
#include "resources/import_cache.h"
#include "resources/model_import.h"

#include <algorithm>
#include <chrono>
#include <thread>

namespace ae::editor {

namespace {
using Transaction = EditorImportTransaction;
using Clock = std::chrono::steady_clock;

double msSince(Clock::time_point start) {
  return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

bool cancelled(const ReopenOptions &options) {
  return options.cancel != nullptr && options.cancel->load();
}

void report(const ReopenOptions &options, const std::string &source, const char *stage) {
  if (options.stage) options.stage(source, stage);
}

resources::SourceStamp currentStamp(const std::filesystem::path &main, const std::filesystem::path &manifest,
                                    bool &exists) {
  resources::SourceStamp stamp;
  exists = resources::probeSourceFile(main, stamp.size, stamp.modifiedNs);
  if (!resources::probeSourceFile(manifest, stamp.manifestSize, stamp.manifestModifiedNs)) {
    stamp.manifestSize = 0;
    stamp.manifestModifiedNs = 0;
  }
  return stamp;
}
} // namespace

ReopenSourceOutcome prepareReopenSource(const ReopenSourceRequest &request, const ReopenOptions &options,
                                        resources::SourceStampCache &stamps) {
  ReopenSourceOutcome outcome;
  outcome.reopened.sourceName = request.source;
  if (cancelled(options)) {
    outcome.status = ReopenSourceStatus::Cancelled;
    return outcome;
  }
  const auto started = Clock::now();
  const auto mainPath = Transaction::fromUtf8(options.root + "/" + request.source);
  const auto manifestPath = Transaction::fromUtf8(options.root + "/" + request.source + ".deps");
  bool exists = false;
  resources::SourceStamp stamp = currentStamp(mainPath, manifestPath, exists);
  if (!exists) {
    outcome.status = ReopenSourceStatus::Missing;
    return outcome;
  }

  // 1. Carimbo: hash sem ler a fonte.
  bool folderSource = false;
  outcome.reopened.hash = stamps.find(request.source, stamp, &folderSource);
  std::vector<u8> bytes;
  std::string manifest;
  const auto readSource = [&]() -> bool {
    report(options, request.source, "lendo");
    outcome.sourceRead = true;
    if (!Transaction::read(mainPath, bytes, usize{1} << 31) || bytes.empty()) return false;
    outcome.sourceBytes = bytes.size();
    folderSource = resources::gltfIsFolderSource(bytes);
    if (folderSource) {
      std::vector<u8> text;
      Transaction::read(manifestPath, text, 8u << 20);
      manifest.assign(text.begin(), text.end());
    }
    return true;
  };
  if (outcome.reopened.hash.empty()) {
    if (!readSource()) {
      outcome.status = ReopenSourceStatus::Missing;
      return outcome;
    }
    outcome.reopened.hash = folderSource ? resources::gltfFolderContentHash(bytes, manifest) : Sha256::hex(bytes);
  }
  outcome.readHashMs = msSince(started);

  // 2. Derivado regenerável por conteúdo + limites (R2).
  outcome.cacheKey = resources::importCacheKey(outcome.reopened.hash, request.limits);
  const std::string relativeCache = resources::importCacheRelativePath(outcome.cacheKey);
  const auto cachePath = Transaction::fromUtf8(options.root + "/" + relativeCache);
  {
    report(options, request.source, "lendo derivado");
    const auto derivedStart = Clock::now();
    std::vector<u8> derived;
    resources::ImportCachePartialTextures partial;
    partial.path = options.root + "/" + relativeCache;
    if (Transaction::read(cachePath, derived, usize{1} << 30))
      outcome.cacheHit = resources::readImportCache(derived, outcome.cacheKey, outcome.reopened.model,
                                                    options.partialTextures ? &partial : nullptr);
    outcome.derivedReadMs = msSince(derivedStart);
  }
  if (outcome.cacheHit) {
    stamp.folder = folderSource;
    stamp.hash = outcome.reopened.hash;
    stamps.store(request.source, stamp);
    outcome.status = ReopenSourceStatus::Ready;
    return outcome;
  }

  // 3. Importador. O carimbo pode ter dispensado a leitura: agora ela é necessária.
  if (bytes.empty() && !readSource()) {
    outcome.status = ReopenSourceStatus::Missing;
    return outcome;
  }
  if (cancelled(options)) {
    outcome.status = ReopenSourceStatus::Cancelled;
    return outcome;
  }
  report(options, request.source, "importando");
  const auto importStart = Clock::now();
  resources::GltfImportProgress watch{};
  watch.context = const_cast<std::atomic<bool> *>(options.cancel);
  if (options.cancel != nullptr)
    watch.cancelled = [](void *context) { return static_cast<std::atomic<bool> *>(context)->load(); };
  std::vector<u8> packed;
  const bool imported =
      folderSource ? resources::importGltfFolder(bytes, mainPath.parent_path(), resources::GltfFolderMaximumFileBytes,
                                                 request.limits, watch, outcome.reopened.model, packed)
                   : resources::importModelSource(bytes, request.limits, watch, outcome.reopened.model);
  outcome.importMs = msSince(importStart);
  if (!imported) {
    outcome.diagnostic = outcome.reopened.model.diagnostic;
    outcome.status = cancelled(options) ? ReopenSourceStatus::Cancelled : ReopenSourceStatus::Refused;
    return outcome;
  }
  report(options, request.source, "gravando derivado");
  const auto writeStart = Clock::now();
  std::vector<u8> derived;
  std::vector<u64> offsets;
  std::error_code error;
  std::filesystem::create_directories(cachePath.parent_path(), error);
  outcome.derivedWritten = !error && resources::writeImportCache(outcome.reopened.model, outcome.cacheKey, derived,
                                                                 &offsets) &&
                           Transaction::write(cachePath, derived);
  // Bloco C: com o derivado no disco, a cadeia grande sai da RAM já nesta abertura.
  if (outcome.derivedWritten && options.partialTextures)
    resources::makeTexturesPartial(outcome.reopened.model, offsets, options.root + "/" + relativeCache);
  outcome.derivedWriteMs = msSince(writeStart);
  // Só carimba o que tem derivado: sem ele, a próxima abertura relê de qualquer forma.
  if (outcome.derivedWritten) {
    stamp.folder = folderSource;
    stamp.hash = outcome.reopened.hash;
    stamps.store(request.source, stamp);
  }
  outcome.status = ReopenSourceStatus::Ready;
  return outcome;
}

std::vector<ReopenSourceOutcome> prepareReopenSources(const std::vector<ReopenSourceRequest> &requests,
                                                      const ReopenOptions &options,
                                                      resources::SourceStampCache &stamps, u32 workers) {
  std::vector<ReopenSourceOutcome> outcomes(requests.size());
  std::atomic<usize> next{0};
  const auto work = [&]() {
    for (usize index = next.fetch_add(1); index < requests.size(); index = next.fetch_add(1)) {
      outcomes[index] = prepareReopenSource(requests[index], options, stamps);
      if (options.finished) options.finished(outcomes[index]);
    }
  };
  const u32 count = std::clamp<u32>(workers, 1u, static_cast<u32>(std::max<usize>(requests.size(), 1)));
  std::vector<std::thread> threads;
  threads.reserve(count - 1);
  for (u32 i = 1; i < count; ++i) threads.emplace_back(work);
  work();
  for (auto &thread : threads) thread.join();
  return outcomes;
}

} // namespace ae::editor
