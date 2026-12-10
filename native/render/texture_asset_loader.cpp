#include "render/texture_asset_loader.h"

#include "renderer/astc_decode.h"
#include "renderer/bc7_codec.h"
#include "renderer/texture_payload.h"

#include "platform/log.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string_view>

namespace ae::render {
namespace {
TextureTranscodeOptions &transcodeOptions() {
  static TextureTranscodeOptions options;
  return options;
}

bool formatSupported(rhi::VulkanDevice &device, VkFormat format) {
  VkFormatProperties properties{};
  vkGetPhysicalDeviceFormatProperties(device.physicalDevice(), format, &properties);
  constexpr auto required = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                            VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
  return (properties.optimalTilingFeatures & required) == required;
}

bool rgba8(VkFormat format) {
  return format == VK_FORMAT_R8G8B8A8_SRGB || format == VK_FORMAT_R8G8B8A8_UNORM;
}

// Textura a enviar: um stream AETX (pacote ou cache) ou bytes já na memória
// (acabou de ser codificada). A descrição é a da cadeia inteira.
struct TextureSource {
  std::unique_ptr<platform::AssetStream> stream;
  std::vector<u8> memory;
  renderer::TexturePayload payload;
  const char *origin = "pacote";
};

bool openAetx(platform::AssetSource &assets, const char *name, TextureSource &source,
              const std::atomic<bool> *cancel) {
  auto stream = assets.open(name);
  if (!stream) return false;
  std::array<u8, 32> header{};
  renderer::TexturePayload payload;
  if (!platform::readExact(*stream, header.data(), header.size(), cancel) ||
      !renderer::decodeTextureHeader(header, stream->size(), payload)) return false;
  source.stream = std::move(stream);
  source.payload = payload;
  return true;
}

bool sameShape(const rhi::ImageDesc &a, const rhi::ImageDesc &b) {
  return a.width == b.width && a.height == b.height && a.mipLevels == b.mipLevels;
}

void fnv(u64 &hash, const void *data, usize bytes) {
  const auto *p = static_cast<const u8 *>(data);
  for (usize i = 0; i < bytes; ++i) hash = (hash ^ p[i]) * 0x100000001b3ull;
}

// Identidade do RGBA8 de origem sem lê-lo inteiro: nome, cabeçalho, tamanho e
// três amostras de 64 KiB (começo, meio e fim do payload), mais a versão do
// codificador. Trocar a textura do pacote muda o cabeçalho ou as amostras.
bool sourceFingerprint(platform::AssetStream &stream, const char *name, const std::atomic<bool> *cancel, u64 &out) {
  u64 hash = 0xcbf29ce484222325ull;
  static constexpr std::string_view codec = "bc7enc-b9438627-fast-2";
  fnv(hash, codec.data(), codec.size());
  fnv(hash, name, std::char_traits<char>::length(name));
  const u64 size = stream.size();
  fnv(hash, &size, sizeof size);
  std::vector<u8> sample(64 * 1024);
  const u64 offsets[]{0, size > sample.size() ? (size - sample.size()) / 2 : 0, size > sample.size() ? size - sample.size() : 0};
  for (const u64 offset : offsets) {
    const usize bytes = static_cast<usize>(std::min<u64>(sample.size(), size - offset));
    if (!stream.seek(offset) || !platform::readExact(stream, sample.data(), bytes, cancel)) return false;
    fnv(hash, sample.data(), bytes);
  }
  out = hash;
  return true;
}

bool writeAtomically(const std::filesystem::path &path, const u8 (&header)[32], const std::vector<u8> &payload) {
  std::error_code error;
  std::filesystem::create_directories(path.parent_path(), error);
  if (error) return false;
  auto temporary = path;
  temporary += ".tmp";
  {
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    if (!file) return false;
    file.write(reinterpret_cast<const char *>(header), 32);
    file.write(reinterpret_cast<const char *>(payload.data()), static_cast<std::streamsize>(payload.size()));
    if (!file) return false;
  }
#if defined(_WIN32)
  std::filesystem::remove(path, error);
#endif
  std::filesystem::rename(temporary, path, error);
  if (error) {std::filesystem::remove(temporary, error);return false;}
  return true;
}

// RGBA8 de reserva -> BC7. A reserva do pacote é limitada a 512 px; o mestre
// de resolução cheia (`<nome>.aetex`, ASTC) é a fonte preferida: decodificado
// e recodificado em BC7, ocupa a mesma memória da reserva RGBA8 com 4x os
// texels. Ordem: `<nome>-bc7.aetex` cozido no pacote, cache do usuário e, por
// último, a codificação (gravada no cache). Falha devolve falso e a fonte não
// muda: quem chamou segue com o RGBA8.
bool chooseBc7(rhi::VulkanDevice &device, platform::AssetSource &assets, const char *name, TextureSource &source,
               const std::atomic<bool> *cancel, const char *category) {
  const auto &options = transcodeOptions();
  const auto sourceFormat = source.payload.description.format;
  if (!options.bc7 || !rgba8(sourceFormat)) return false;
  const bool srgb = sourceFormat == VK_FORMAT_R8G8B8A8_SRGB;
  const VkFormat target = srgb ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK;
  if (!formatSupported(device, target)) return false;
  const std::string_view text(name);
  static constexpr std::string_view suffix = "-fallback.aetex";
  static constexpr std::string_view extension = ".aetex";
  const bool reserve = text.ends_with(suffix);
  // `<base>-fallback.aetex` (reserva de um mestre) ou `<base>.aetex` (RGBA8 sem mestre).
  const std::string base = reserve                    ? std::string(text.substr(0, text.size() - suffix.size()))
                           : text.ends_with(extension) ? std::string(text.substr(0, text.size() - extension.size()))
                                                       : std::string();
  // Mestre ASTC no mesmo espaço de cor e maior que a reserva.
  TextureSource master;
  bool hasMaster = false;
  if (reserve && openAetx(assets, (base + ".aetex").c_str(), master, cancel)) {
    const auto format = master.payload.description.format;
    hasMaster = renderer::astcBlockSide(format) != 0 && renderer::astcSrgb(format) == srgb &&
                master.payload.description.width >= source.payload.description.width;
  }
  const auto &shape = hasMaster ? master.payload.description : source.payload.description;
  const auto accepted = [&](const TextureSource &candidate) {
    return candidate.payload.description.format == target &&
           (sameShape(candidate.payload.description, shape) || sameShape(candidate.payload.description, source.payload.description));
  };
  if (!base.empty()) {
    TextureSource candidate;
    if (openAetx(assets, (base + "-bc7.aetex").c_str(), candidate, cancel) && accepted(candidate)) {
      candidate.origin = "pacote BC7";
      source = std::move(candidate);
      return true;
    }
  }
  const std::string origin = hasMaster ? base + ".aetex" : std::string(name);
  u64 key = 0;
  if (!sourceFingerprint(hasMaster ? *master.stream : *source.stream, origin.c_str(), cancel, key)) return false;
  char file[40];
  std::snprintf(file, sizeof file, "%016llx.aetex", static_cast<unsigned long long>(key));
  if (!options.cacheDirectory.empty()) {
    platform::DirectoryAssetSource cache(options.cacheDirectory);
    TextureSource candidate;
    if (openAetx(cache, file, candidate, cancel) && accepted(candidate)) {
      candidate.origin = "cache BC7";
      source = std::move(candidate);
      return true;
    }
  }
  // Codifica a cadeia inteira uma vez; os mips não residentes também vão para
  // o cache, para que outro orçamento na próxima abertura não recodifique.
  auto &from = hasMaster ? master : source;
  const auto &description = from.payload.description;
  std::vector<u8> payload(static_cast<usize>(from.payload.payloadBytes));
  if (!from.stream->seek(32) || !platform::readExact(*from.stream, payload.data(), payload.size(), cancel)) return false;
  const auto start = std::chrono::steady_clock::now();
  std::vector<u8> rgbaChain;
  if (hasMaster) {
    if (!renderer::decodeAstcChain(payload, renderer::astcBlockSide(description.format), srgb, description.width, description.height,
                                   description.mipLevels, rgbaChain)) return false;
  } else rgbaChain = std::move(payload);
  renderer::Bc7EncodeOptions encode;
  encode.perceptual = srgb;
  encode.cancel = cancel;
  std::vector<u8> blocks;
  if (!renderer::encodeBc7Chain(rgbaChain, description.width, description.height, description.mipLevels, encode, blocks)) return false;
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  auto encoded = description;
  encoded.format = target;
  u8 header[32];
  if (!renderer::encodeTextureHeader(encoded, blocks.size(), header)) return false;
  bool stored = false;
  if (!options.cacheDirectory.empty())
    stored = writeAtomically(std::filesystem::path(options.cacheDirectory) / file, header, blocks);
  platform::logPrint(platform::LogLevel::Info, "Aether.Android",
                     "[%s] texture=%s BC7 de %s %ux%u mips=%u em %.0f ms; cache=%s", category, name,
                     hasMaster ? "mestre ASTC" : "reserva RGBA8", description.width, description.height,
                     description.mipLevels, ms, stored ? "gravado" : options.cacheDirectory.empty() ? "desligado" : "falhou");
  source.stream.reset();
  source.memory = std::move(blocks);
  source.payload.description = encoded;
  source.payload.payloadBytes = source.memory.size();
  source.origin = "codificada BC7";
  return true;
}
} // namespace

void setTextureTranscodeOptions(TextureTranscodeOptions options) { transcodeOptions() = std::move(options); }
const TextureTranscodeOptions &textureTranscodeOptions() { return transcodeOptions(); }

bool loadAssetTexture(rhi::VulkanDevice &device, rhi::VulkanUploadContext &upload,
                      platform::AssetSource *assets, const char *name, u32 maxDimension,
                      u64 budgetBytes, const rhi::SamplerDesc &samplerDescription,
                      bool sampleMipChain,
                      rhi::VulkanImage &image, rhi::VulkanSampler &sampler,
                      const std::atomic<bool> *cancel, const char *diagnosticCategory,
                      u32 residencyMipBias, AssetTextureResidency *residency) {
  TextureSource source;
  if (assets == nullptr || name == nullptr || !openAetx(*assets, name, source, cancel)) {
    platform::logPrint(platform::LogLevel::Error, "Aether.Android", "[%s] Asset ausente ou inválido: %s",
                       diagnosticCategory, name != nullptr ? name : "(null)");
    return false;
  }
  // Desktop sem ASTC: o RGBA8 de reserva vira BC7 quando dá; se não der, segue
  // o RGBA8 como antes (a fonte não muda em caso de falha).
  chooseBc7(device, *assets, name, source, cancel, diagnosticCategory);
  const auto sourceDescription = source.payload.description;
  auto description = sourceDescription;
  VkFormatProperties properties{};
  vkGetPhysicalDeviceFormatProperties(device.physicalDevice(), description.format, &properties);
  constexpr auto required = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
  if ((properties.optimalTilingFeatures & required) != required) return false;
  const auto resident=renderer::chooseResidentRange(description,maxDimension,budgetBytes,residencyMipBias);
  if (!resident.valid()) {
    platform::logPrint(platform::LogLevel::Error,"Aether.Android",
        "[%s] texture=%s não possui mip residente para bias=%u.",diagnosticCategory,name,residencyMipBias);
    return false;
  }
  description=resident.description;
  const u32 baseMip=resident.baseMip;
  const u64 size=resident.byteSize;
  std::vector<u8> streamed;
  const u8 *bytes=nullptr;
  if (source.stream) {
    if (!source.stream->seek(32+resident.byteOffset)) return false;
    streamed.resize(static_cast<usize>(size));
    if (!platform::readExact(*source.stream, streamed.data(), streamed.size(), cancel)) return false;
    bytes=streamed.data();
  } else {
    if (resident.byteOffset+size>source.memory.size()) return false;
    bytes=source.memory.data()+resident.byteOffset;
  }
  if ((cancel != nullptr && cancel->load()) ||
      !device.memoryAllocator().createImage(description, &image) ||
      !upload.uploadSampledMipChain(device.memoryAllocator(), bytes, size, image)) return false;
  rhi::SamplerDesc residentSampler = samplerDescription;
  if (sampleMipChain)
    residentSampler.maxLod = static_cast<float>(description.mipLevels - 1);
  if (!sampler.initialize(device.handle(), residentSampler)) return false;
  if(residency) *residency={sourceDescription.width,sourceDescription.height,sourceDescription.mipLevels,
      description.width,description.height,description.mipLevels,baseMip,source.payload.payloadBytes,size};
  platform::logPrint(platform::LogLevel::Info, "Aether.Android",
      "[%s] texture=%s resident=%ux%u mips=%u bytes=%llu origem=%s", diagnosticCategory, name,
      description.width, description.height, description.mipLevels,
      static_cast<unsigned long long>(size), source.origin);
  return true;
}

} // namespace ae::render
