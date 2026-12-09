#pragma once

#include "platform/asset_source.h"

#include <android/asset_manager.h>

namespace ae::platform::android {

// AssetSource sobre o AAssetManager do APK. Não é dono do gerenciador.
class AndroidAssetSource final : public platform::AssetSource {
public:
  explicit AndroidAssetSource(AAssetManager *assets) : assets_(assets) {}
  std::unique_ptr<platform::AssetStream> open(const char *name) override;
  AAssetManager *manager() const { return assets_; }
  void reset(AAssetManager *assets) { assets_ = assets; }

private:
  AAssetManager *assets_;
};

} // namespace ae::platform::android
