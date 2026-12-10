#include "resources/source_stamp.h"

#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <system_error>
#include <vector>

namespace ae::resources {

namespace {
constexpr std::string_view kHeader = "astra-source-stamps 1";

// Caminho relativo com tabulação ou quebra de linha não cabe no formato:
// fica sem carimbo (a fonte só volta a ser lida, como antes).
bool storable(const std::string &relative) {
  return !relative.empty() && relative.find_first_of("\t\n\r") == std::string::npos;
}
} // namespace

bool probeSourceFile(const std::filesystem::path &file, u64 &size, i64 &modifiedNs) {
  std::error_code error;
  const auto status = std::filesystem::status(file, error);
  if (error || !std::filesystem::is_regular_file(status)) return false;
  size = static_cast<u64>(std::filesystem::file_size(file, error));
  if (error) return false;
  const auto time = std::filesystem::last_write_time(file, error);
  if (error) return false;
  modifiedNs = static_cast<i64>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count());
  return true;
}

bool SourceStampCache::parse(std::string_view text) {
  std::lock_guard<std::mutex> hold(lock_);
  entries_.clear();
  dirty_ = false;
  usize at = 0;
  bool first = true;
  while (at < text.size()) {
    usize end = text.find('\n', at);
    if (end == std::string_view::npos) end = text.size();
    const std::string line(text.substr(at, end - at));
    at = end + 1;
    if (line.empty()) continue;
    if (first) {
      first = false;
      if (line != kHeader) return false; // versão desconhecida: começa vazio
      continue;
    }
    // hash \t pasta \t tamanho \t data \t tamanho_manifesto \t data_manifesto \t relativo
    std::vector<std::string> fields;
    usize start = 0;
    for (usize i = 0; i <= line.size(); ++i)
      if (i == line.size() || line[i] == '\t') {
        fields.emplace_back(line.substr(start, i - start));
        start = i + 1;
      }
    if (fields.size() != 7 || fields[0].empty() || fields[6].empty()) continue;
    SourceStamp stamp;
    stamp.hash = fields[0];
    stamp.folder = fields[1] == "1";
    stamp.size = std::strtoull(fields[2].c_str(), nullptr, 10);
    stamp.modifiedNs = std::strtoll(fields[3].c_str(), nullptr, 10);
    stamp.manifestSize = std::strtoull(fields[4].c_str(), nullptr, 10);
    stamp.manifestModifiedNs = std::strtoll(fields[5].c_str(), nullptr, 10);
    entries_[fields[6]] = std::move(stamp);
  }
  return true;
}

std::string SourceStampCache::serialize() const {
  std::lock_guard<std::mutex> hold(lock_);
  std::string out(kHeader);
  out += '\n';
  for (const auto &[relative, stamp] : entries_) {
    out += stamp.hash;
    out += stamp.folder ? "\t1\t" : "\t0\t";
    out += std::to_string(stamp.size) + '\t' + std::to_string(stamp.modifiedNs) + '\t' +
           std::to_string(stamp.manifestSize) + '\t' + std::to_string(stamp.manifestModifiedNs) + '\t' + relative +
           '\n';
  }
  return out;
}

bool SourceStampCache::load(const std::filesystem::path &file) {
  std::string text;
  if (FILE *input = std::fopen(file.string().c_str(), "rb")) {
    char chunk[4096];
    usize read = 0;
    while ((read = std::fread(chunk, 1, sizeof(chunk), input)) > 0) text.append(chunk, read);
    std::fclose(input);
  }
  return !text.empty() && parse(text);
}

bool SourceStampCache::save(const std::filesystem::path &file) const {
  const std::string text = serialize();
  std::error_code error;
  std::filesystem::create_directories(file.parent_path(), error);
  const auto temporary = file.string() + ".tmp";
  FILE *output = std::fopen(temporary.c_str(), "wb");
  if (output == nullptr) return false;
  const bool written = std::fwrite(text.data(), 1, text.size(), output) == text.size();
  if (std::fclose(output) != 0 || !written) {
    std::remove(temporary.c_str());
    return false;
  }
  std::filesystem::rename(temporary, file, error);
  if (error) {
    std::filesystem::remove(file, error);
    std::filesystem::rename(temporary, file, error);
  }
  return !error;
}

std::string SourceStampCache::find(const std::string &relative, const SourceStamp &current, bool *folder) const {
  std::lock_guard<std::mutex> hold(lock_);
  const auto found = entries_.find(relative);
  if (found == entries_.end() || !found->second.sameFile(current)) return {};
  if (folder != nullptr) *folder = found->second.folder;
  return found->second.hash;
}

void SourceStampCache::store(const std::string &relative, SourceStamp stamp) {
  if (!storable(relative) || stamp.hash.empty() || stamp.hash.find_first_of("\t\n") != std::string::npos) return;
  std::lock_guard<std::mutex> hold(lock_);
  auto &slot = entries_[relative];
  if (slot.hash == stamp.hash && slot.folder == stamp.folder && slot.sameFile(stamp)) return;
  slot = std::move(stamp);
  dirty_ = true;
}

void SourceStampCache::forget(const std::string &relative) {
  std::lock_guard<std::mutex> hold(lock_);
  dirty_ = entries_.erase(relative) > 0 || dirty_;
}

usize SourceStampCache::size() const {
  std::lock_guard<std::mutex> hold(lock_);
  return entries_.size();
}

bool SourceStampCache::dirty() const {
  std::lock_guard<std::mutex> hold(lock_);
  return dirty_;
}

} // namespace ae::resources
