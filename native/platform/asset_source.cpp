#include "platform/asset_source.h"

#include <algorithm>
#include <cstdio>

namespace ae::platform {
namespace {

class FileAssetStream final : public AssetStream {
public:
  FileAssetStream(std::FILE *file, u64 size) : file_(file), size_(size) {}
  ~FileAssetStream() override { std::fclose(file_); }
  u64 size() const override { return size_; }
  bool seek(u64 offset) override {
    if (offset > size_) return false;
#if defined(_WIN32)
    return _fseeki64(file_, static_cast<__int64>(offset), SEEK_SET) == 0;
#else
    return fseeko(file_, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
  }
  i64 read(void *destination, usize bytes) override {
    const usize read = std::fread(destination, 1, bytes, file_);
    if (read == 0 && std::ferror(file_)) return -1;
    return static_cast<i64>(read);
  }

private:
  std::FILE *file_;
  u64 size_;
};

} // namespace

bool readExact(AssetStream &stream, void *destination, usize size, const std::atomic<bool> *cancel) {
  auto *bytes = static_cast<u8 *>(destination);
  while (size != 0) {
    if (cancel != nullptr && cancel->load()) return false;
    const i64 read = stream.read(bytes, std::min<usize>(size, 1024 * 1024));
    if (read <= 0) return false;
    bytes += read;
    size -= static_cast<usize>(read);
  }
  return true;
}

bool readAsset(AssetSource *assets, const char *name, std::vector<u8> &bytes,
               const std::atomic<bool> *cancel) {
  if (assets == nullptr || name == nullptr) return false;
  auto stream = assets->open(name);
  if (!stream) return false;
  const u64 length = stream->size();
  if (length == 0 || length > 1024ull * 1024 * 1024) return false;
  std::vector<u8> loaded(static_cast<usize>(length));
  if (!readExact(*stream, loaded.data(), loaded.size(), cancel)) return false;
  bytes = std::move(loaded);
  return true;
}

std::unique_ptr<AssetStream> DirectoryAssetSource::open(const char *name) {
  if (name == nullptr) return nullptr;
  const std::string path = root_ + "/" + name;
  std::FILE *file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) return nullptr;
#if defined(_WIN32)
  if (_fseeki64(file, 0, SEEK_END) != 0) { std::fclose(file); return nullptr; }
  const __int64 end = _ftelli64(file);
#else
  if (fseeko(file, 0, SEEK_END) != 0) { std::fclose(file); return nullptr; }
  const off_t end = ftello(file);
#endif
  if (end < 0) { std::fclose(file); return nullptr; }
  std::rewind(file);
  return std::make_unique<FileAssetStream>(file, static_cast<u64>(end));
}

} // namespace ae::platform
