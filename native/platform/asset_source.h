#pragma once

#include "core/base.h"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

// Fonte de assets empacotados (fontes da UI, texturas cozidas, mapa de
// demonstração). No Android é o AAssetManager do APK
// (platform/android/android_asset_source.h); no Windows e no Linux é uma
// pasta com o mesmo layout de android/app/src/main/assets.

namespace ae::platform {

class AssetStream {
public:
  virtual ~AssetStream() = default;
  virtual u64 size() const = 0;
  virtual bool seek(u64 offset) = 0;
  // Lê até `bytes`; devolve quantos foram lidos (0 no fim, <0 em erro).
  virtual i64 read(void *destination, usize bytes) = 0;
};

class AssetSource {
public:
  virtual ~AssetSource() = default;
  virtual std::unique_ptr<AssetStream> open(const char *name) = 0;
};

// Lê exatamente `size` bytes, em blocos de 1 MiB, respeitando o cancelamento.
bool readExact(AssetStream &stream, void *destination, usize size,
               const std::atomic<bool> *cancel = nullptr);

// Lê o asset inteiro (até 1 GiB).
bool readAsset(AssetSource *assets, const char *name, std::vector<u8> &bytes,
               const std::atomic<bool> *cancel = nullptr);

// Pasta do disco com o layout dos assets do APK.
class DirectoryAssetSource final : public AssetSource {
public:
  explicit DirectoryAssetSource(std::string root) : root_(std::move(root)) {}
  std::unique_ptr<AssetStream> open(const char *name) override;
  const std::string &root() const { return root_; }

private:
  std::string root_;
};

} // namespace ae::platform
