// astra_texture_cook: coze o BC7 de um pacote de assets para GPUs de desktop.
//
// Para cada `<nome>-fallback.aetex` (RGBA8 de reserva) e cada `<nome>.aetex`
// RGBA8 sem mestre (ambiente, UI) da pasta, escreve `<nome>-bc7.aetex` ao lado,
// com a cadeia inteira em BC7 no modo equilibrado. A fonte de uma reserva é o
// mestre `<nome>.aetex` (ASTC, resolução cheia) quando existe; a reserva é
// limitada a 512 px pelo cozinheiro e só serve quando não há mestre.
// O carregador do desktop prefere esse arquivo; sem ele, codifica na primeira
// abertura (modo rápido) e guarda no cache do usuário. Rodar no empacotamento
// do Windows tira esse custo do primeiro uso e melhora um pouco a qualidade.
//
// Mede a qualidade do nível 0 de cada textura (PSNR contra a fonte decodificada)
// e recusa gravar uma textura abaixo de --min-psnr, para que um defeito do
// codificador apareça aqui e não no jogo. Referência: nos normal maps do
// dirt_road o próprio ASTC 6x6 do Android fica em 25-28 dB contra a reserva.
#include "renderer/astc_decode.h"
#include "renderer/bc7_codec.h"
#include "renderer/texture_payload.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace ae;
namespace fs = std::filesystem;

namespace {
bool readFile(const fs::path &path, std::vector<u8> &bytes) {
  std::ifstream file(path, std::ios::binary);
  if (!file) return false;
  file.seekg(0, std::ios::end);
  const auto size = static_cast<std::streamoff>(file.tellg());
  if (size < 32) return false;
  file.seekg(0);
  bytes.resize(static_cast<usize>(size));
  return static_cast<bool>(file.read(reinterpret_cast<char *>(bytes.data()), size));
}

bool writeFile(const fs::path &path, const u8 (&header)[32], const std::vector<u8> &payload) {
  auto temporary = path;
  temporary += ".tmp";
  {
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    if (!file) return false;
    file.write(reinterpret_cast<const char *>(header), 32);
    file.write(reinterpret_cast<const char *>(payload.data()), static_cast<std::streamsize>(payload.size()));
    if (!file) return false;
  }
  std::error_code error;
#if defined(_WIN32)
  fs::remove(path, error);
#endif
  fs::rename(temporary, path, error);
  return !error;
}

double psnr(const u8 *a, const u8 *b, usize bytes) {
  double error = 0;
  for (usize i = 0; i < bytes; ++i) {
    const double d = double(a[i]) - double(b[i]);
    error += d * d;
  }
  const double mse = error / double(bytes);
  return mse <= 1e-12 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
}
} // namespace

int main(int argc, char **argv) {
  std::string root;
  renderer::Bc7Quality quality = renderer::Bc7Quality::Balanced;
  double minimum = 24.0;
  bool force = false;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--quality" && i + 1 < argc) {
      const std::string value = argv[++i];
      quality = value == "fast" ? renderer::Bc7Quality::Fast : renderer::Bc7Quality::Balanced;
    } else if (arg == "--min-psnr" && i + 1 < argc) minimum = std::atof(argv[++i]);
    else if (arg == "--force") force = true;
    else if (root.empty() && !arg.starts_with("--")) root = arg;
    else root.clear(), i = argc;
  }
  if (root.empty()) {
    std::fprintf(stderr, "uso: astra_texture_cook <pasta de assets> [--quality fast|balanced] [--min-psnr dB] [--force]\n");
    return 2;
  }
  std::error_code error;
  std::vector<fs::path> sources;
  for (fs::recursive_directory_iterator it(root, error), end; !error && it != end; it.increment(error))
    if (const auto file = it->path().filename().string();
        it->is_regular_file(error) && file.ends_with(".aetex") && !file.ends_with("-bc7.aetex"))
      sources.push_back(it->path());
  if (error) {
    std::fprintf(stderr, "pasta ilegível: %s\n", root.c_str());
    return 1;
  }
  std::sort(sources.begin(), sources.end());
  u32 written = 0, skipped = 0, refused = 0;
  u64 rgbaBytes = 0, bc7Bytes = 0;
  double worst = 99.0, totalMs = 0;
  for (const auto &path : sources) {
    auto name = path.filename().string();
    const bool reserve = name.ends_with("-fallback.aetex");
    name.resize(name.size() - std::strlen(reserve ? "-fallback.aetex" : ".aetex"));
    const auto target = path.parent_path() / (name + "-bc7.aetex");
    const auto masterPath = path.parent_path() / (name + ".aetex");
    const bool masterExists = reserve && fs::exists(masterPath, error);
    // Um mestre é tratado junto da sua reserva.
    if (!reserve && fs::exists(path.parent_path() / (name + "-fallback.aetex"), error)) continue;
    if (!force && fs::exists(target, error) && fs::last_write_time(target, error) >= fs::last_write_time(path, error) &&
        (!masterExists || fs::last_write_time(target, error) >= fs::last_write_time(masterPath, error))) {
      ++skipped;
      continue;
    }
    std::vector<u8> bytes;
    renderer::TexturePayload payload;
    if (!readFile(path, bytes) || !renderer::decodeTextureHeader(std::span(bytes.data(), 32), bytes.size(), payload)) {
      std::fprintf(stderr, "recusado (AETX inválido): %s\n", path.string().c_str());
      ++refused;
      continue;
    }
    auto description = payload.description;
    const bool srgb = description.format == VK_FORMAT_R8G8B8A8_SRGB;
    if (!srgb && description.format != VK_FORMAT_R8G8B8A8_UNORM) {
      // Uma reserva fora de RGBA8 é anomalia; um avulso (HDR, BRDF) só não é alvo.
      if (reserve) std::fprintf(stderr, "ignorado (não é RGBA8): %s\n", path.string().c_str());
      ++skipped;
      continue;
    }
    // Mestre ASTC no mesmo espaço de cor: decodificado vira a fonte.
    std::vector<u8> masterBytes, masterRgba;
    renderer::TexturePayload masterPayload;
    const char *from = reserve ? "reserva" : "RGBA8 avulso";
    if (masterExists && readFile(masterPath, masterBytes) &&
        renderer::decodeTextureHeader(std::span(masterBytes.data(), 32), masterBytes.size(), masterPayload)) {
      const auto format = masterPayload.description.format;
      if (renderer::astcBlockSide(format) && renderer::astcSrgb(format) == srgb &&
          renderer::decodeAstcChain(std::span(masterBytes.data() + 32, masterBytes.size() - 32),
                                    renderer::astcBlockSide(format), srgb,
                                    masterPayload.description.width, masterPayload.description.height,
                                    masterPayload.description.mipLevels, masterRgba)) {
        description.width = masterPayload.description.width;
        description.height = masterPayload.description.height;
        description.mipLevels = masterPayload.description.mipLevels;
        from = "mestre ASTC";
      }
    }
    renderer::Bc7EncodeOptions options;
    options.perceptual = srgb;
    options.quality = quality;
    std::vector<u8> blocks;
    const std::span<const u8> rgba = masterRgba.empty() ? std::span<const u8>(bytes.data() + 32, bytes.size() - 32)
                                                         : std::span<const u8>(masterRgba);
    const auto start = std::chrono::steady_clock::now();
    if (!renderer::encodeBc7Chain(rgba, description.width, description.height, description.mipLevels, options, blocks)) {
      std::fprintf(stderr, "recusado (codificação): %s\n", path.string().c_str());
      ++refused;
      continue;
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::vector<u8> decoded;
    const auto level0 = static_cast<usize>(renderer::bc7LevelBytes(description.width, description.height));
    if (!renderer::decodeBc7Level(std::span(blocks.data(), level0), description.width, description.height, decoded)) {
      ++refused;
      continue;
    }
    const double db = psnr(decoded.data(), rgba.data(), decoded.size());
    auto encoded = description;
    encoded.format = srgb ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK;
    u8 header[32];
    if (db < minimum || !renderer::encodeTextureHeader(encoded, blocks.size(), header) || !writeFile(target, header, blocks)) {
      std::fprintf(stderr, "recusado (PSNR %.2f dB ou gravação): %s\n", db, path.string().c_str());
      ++refused;
      continue;
    }
    std::printf("%s de %s %ux%u mips=%u %s PSNR=%.2f dB %.0f ms\n", target.filename().string().c_str(), from,
                description.width, description.height, description.mipLevels, srgb ? "sRGB" : "linear", db, ms);
    ++written;
    rgbaBytes += rgba.size();
    bc7Bytes += blocks.size();
    worst = std::min(worst, db);
    totalMs += ms;
  }
  std::printf("BC7: %u gravadas, %u já atualizadas/ignoradas, %u recusadas; %.1f MiB RGBA8 -> %.1f MiB BC7; pior PSNR %.2f dB; %.1f s\n",
              written, skipped, refused, double(rgbaBytes) / 1048576.0, double(bc7Bytes) / 1048576.0,
              written ? worst : 0.0, totalMs / 1000.0);
  return refused ? 1 : 0;
}
