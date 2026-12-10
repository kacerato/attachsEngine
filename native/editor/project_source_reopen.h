#pragma once

#include "editor/editor_session.h"
#include "resources/gltf_import.h"
#include "resources/source_stamp.h"

#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace ae::editor {

// Preparo de uma fonte de modelo na reabertura do projeto, portátil (antes
// vivia só no shell Android). Ordem de trabalho, da mais barata à mais cara:
//   1. carimbo (tamanho + data) igual ao guardado -> hash conhecido, a fonte
//      não é lida;
//   2. derivado `.aic` da chave (hash + limites) íntegro -> pronto, sem
//      importador;
//   3. senão: lê a fonte, calcula o hash, importa e grava o derivado.
struct ReopenSourceRequest {
  std::string source;                 // relativo à raiz do projeto
  resources::GltfImportLimits limits; // do perfil da própria fonte (R3)
};

enum class ReopenSourceStatus : u8 { Ready, Missing, Refused, Cancelled };

struct ReopenSourceOutcome {
  ReopenSourceStatus status = ReopenSourceStatus::Missing;
  EditorSession::ReopenedSource reopened;
  std::string diagnostic;
  std::string cacheKey;
  bool cacheHit = false;
  bool sourceRead = false;  // falso quando o carimbo dispensou a leitura
  bool derivedWritten = false;
  usize sourceBytes = 0;
  double readHashMs = 0, derivedReadMs = 0, importMs = 0, derivedWriteMs = 0;
};

struct ReopenOptions {
  std::string root;
  bool partialTextures = false; // bloco C: só a cauda dos mips fica na RAM
  const std::atomic<bool> *cancel = nullptr;
  // Etapa atual de uma fonte ("lendo", "importando"...); chamada de várias threads.
  std::function<void(const std::string &source, const char *stage)> stage;
  // Uma fonte terminou (qualquer status); chamada de várias threads.
  std::function<void(const ReopenSourceOutcome &)> finished;
};

ReopenSourceOutcome prepareReopenSource(const ReopenSourceRequest &request, const ReopenOptions &options,
                                        resources::SourceStampCache &stamps);

// Prepara todas as fontes com até `workers` threads; o resultado mantém a
// ordem de `requests`. Acertos de cache são quase só leitura de disco e se
// sobrepõem bem; o limite protege a RAM quando várias fontes caem no importador.
std::vector<ReopenSourceOutcome> prepareReopenSources(const std::vector<ReopenSourceRequest> &requests,
                                                      const ReopenOptions &options,
                                                      resources::SourceStampCache &stamps, u32 workers);

} // namespace ae::editor
