#include "platform/android/android_asset_source.h"

#include <cstdio>

namespace ae::platform::android {
namespace {

class AndroidAssetStream final : public platform::AssetStream {
public:
  explicit AndroidAssetStream(AAsset *asset) : asset_(asset) {}
  ~AndroidAssetStream() override { AAsset_close(asset_); }
  u64 size() const override {
    const off64_t length = AAsset_getLength64(asset_);
    return length > 0 ? static_cast<u64>(length) : 0;
  }
  bool seek(u64 offset) override {
    return AAsset_seek64(asset_, static_cast<off64_t>(offset), SEEK_SET) == static_cast<off64_t>(offset);
  }
  i64 read(void *destination, usize bytes) override {
    return static_cast<i64>(AAsset_read(asset_, destination, bytes));
  }

private:
  AAsset *asset_;
};

} // namespace

std::unique_ptr<platform::AssetStream> AndroidAssetSource::open(const char *name) {
  if (assets_ == nullptr || name == nullptr) return nullptr;
  AAsset *asset = AAssetManager_open(assets_, name, AASSET_MODE_RANDOM);
  if (asset == nullptr) return nullptr;
  return std::make_unique<AndroidAssetStream>(asset);
}

} // namespace ae::platform::android
