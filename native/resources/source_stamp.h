#pragma once

#include "core/base.h"

#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

namespace ae::resources {

// Carimbo de uma fonte importada: tamanho e data de modificação do arquivo
// (e do manifesto `.deps`, quando a fonte é uma pasta glTF) ligados ao hash
// de conteúdo já calculado. Na reabertura, carimbo igual = hash conhecido sem
// ler a fonte: com o derivado em cache, uma fonte de 90 MB não é mais lida
// nem passada por SHA-256 a cada abertura (R1-R2, "validar a fonte sem
// relê-la"). É a mesma troca que make/ninja e o AssetDatabase da Unity
// fazem: uma edição que preserve tamanho E data ao nanossegundo passa
// despercebida; reimportar à mão continua disponível para esse caso.
struct SourceStamp {
  u64 size = 0;
  i64 modifiedNs = 0;
  u64 manifestSize = 0;      // 0 sem manifesto
  i64 manifestModifiedNs = 0;
  bool folder = false;       // fonte glTF em pasta (S0)
  std::string hash;          // hash de conteúdo que o carimbo libera
  bool sameFile(const SourceStamp &other) const {
    return size == other.size && modifiedNs == other.modifiedNs && manifestSize == other.manifestSize &&
           manifestModifiedNs == other.manifestModifiedNs;
  }
};

// Lê tamanho e data de `file`; falso se não existir.
bool probeSourceFile(const std::filesystem::path &file, u64 &size, i64 &modifiedNs);

// Tabela de carimbos do projeto (`.astra/cache/source-stamps.txt`). Segura
// para várias threads: a reabertura prepara fontes em paralelo.
class SourceStampCache {
public:
  static constexpr std::string_view RelativePath = ".astra/cache/source-stamps.txt";

  bool parse(std::string_view text);
  std::string serialize() const;
  bool load(const std::filesystem::path &file);
  bool save(const std::filesystem::path &file) const;

  // Hash guardado quando o arquivo atual tem o mesmo carimbo; vazio se não.
  std::string find(const std::string &relative, const SourceStamp &current, bool *folder = nullptr) const;
  void store(const std::string &relative, SourceStamp stamp);
  void forget(const std::string &relative);
  usize size() const;
  bool dirty() const;

private:
  mutable std::mutex lock_;
  std::map<std::string, SourceStamp> entries_;
  bool dirty_ = false;
};

} // namespace ae::resources
