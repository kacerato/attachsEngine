// BC7 para GPUs de desktop: codificação da cadeia, qualidade medida contra o
// RGBA8 de origem, bordas de níveis com lado não múltiplo de 4 e o cabeçalho
// AETX com os códigos novos.
#include "renderer/astc_decode.h"
#include "renderer/bc7_codec.h"
#include "renderer/texture_payload.h"
#include "harness.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

using namespace ae;
using namespace ae::renderer;

namespace {
// Imagem "de foto": gradientes suaves, uma borda forte e ruído de alta
// frequência, com alfa variando, e a cadeia de mips por média 2x2.
std::vector<u8> syntheticChain(u32 width, u32 height, u32 &levels) {
  std::vector<u8> top(static_cast<usize>(width) * height * 4);
  u32 seed = 12345;
  for (u32 y = 0; y < height; ++y)
    for (u32 x = 0; x < width; ++x) {
      seed = seed * 1664525u + 1013904223u;
      const float fx = float(x) / float(width), fy = float(y) / float(height);
      const float noise = float((seed >> 24) & 15) - 7.5f;
      const bool edge = (x / 37 + y / 53) % 2 == 0;
      u8 *p = top.data() + (static_cast<usize>(y) * width + x) * 4;
      p[0] = static_cast<u8>(std::clamp(255.f * fx + noise, 0.f, 255.f));
      p[1] = static_cast<u8>(std::clamp(edge ? 200.f - 120.f * fy : 40.f + 60.f * fy + noise, 0.f, 255.f));
      p[2] = static_cast<u8>(std::clamp(128.f + 100.f * std::sin(fx * 12.f) * std::cos(fy * 9.f), 0.f, 255.f));
      p[3] = static_cast<u8>(std::clamp(255.f - 90.f * fy, 0.f, 255.f));
    }
  std::vector<u8> chain = top;
  levels = 1;
  for (u32 w = width, h = height; w > 1 || h > 1; ++levels) {
    const u32 nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
    const usize base = chain.size() - static_cast<usize>(w) * h * 4;
    std::vector<u8> level(static_cast<usize>(nw) * nh * 4);
    for (u32 y = 0; y < nh; ++y)
      for (u32 x = 0; x < nw; ++x)
        for (u32 c = 0; c < 4; ++c) {
          u32 sum = 0;
          for (u32 dy = 0; dy < 2; ++dy)
            for (u32 dx = 0; dx < 2; ++dx) {
              const u32 sx = std::min(x * 2 + dx, w - 1), sy = std::min(y * 2 + dy, h - 1);
              sum += chain[base + (static_cast<usize>(sy) * w + sx) * 4 + c];
            }
          level[(static_cast<usize>(y) * nw + x) * 4 + c] = static_cast<u8>((sum + 2) / 4);
        }
    chain.insert(chain.end(), level.begin(), level.end());
    w = nw;
    h = nh;
  }
  return chain;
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

AE_TEST(bc7_chain_encodes_every_level_with_photo_quality_and_decodes_back) {
  constexpr u32 width = 512, height = 256;
  u32 levels = 0;
  const auto chain = syntheticChain(width, height, levels);
  AE_EXPECT_EQ(levels, 10u, "cadeia completa 512x256");
  AE_EXPECT_EQ(static_cast<u64>(chain.size()), rgba8ChainBytes(width, height, levels), "layout RGBA8 contíguo");
  for (const auto quality : {Bc7Quality::Fast, Bc7Quality::Balanced}) {
    Bc7EncodeOptions options;
    options.quality = quality;
    std::vector<u8> blocks;
    const auto start = std::chrono::steady_clock::now();
    AE_EXPECT_TRUE(encodeBc7Chain(chain, width, height, levels, options, blocks), "cadeia codificada");
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    AE_EXPECT_EQ(static_cast<u64>(blocks.size()), bc7ChainBytes(width, height, levels), "um bloco de 16 bytes por 4x4");
    AE_EXPECT_EQ(bc7LevelBytes(width, height) * 4, u64{width} * height * 4, "nível 0: um quarto do RGBA8");
    std::vector<u8> decoded;
    AE_EXPECT_TRUE(decodeBc7Level(std::span(blocks.data(), static_cast<usize>(bc7LevelBytes(width, height))), width, height, decoded),
                   "nível 0 decodificado");
    const double db = psnr(decoded.data(), chain.data(), decoded.size());
    std::printf("BC7 %s: 512x256 com %u níveis em %.1f ms; PSNR nível 0 = %.2f dB; %.1f Mtexel/s\n",
                quality == Bc7Quality::Fast ? "rápido" : "equilibrado", levels, ms, db,
                double(chain.size() / 4) / (ms * 1000.0));
    AE_EXPECT_TRUE(db > 36.0, "qualidade de foto (PSNR > 36 dB)");
  }
}

AE_TEST(bc7_edges_of_levels_not_multiple_of_four_repeat_the_last_texel) {
  // 6x3 (um nível): os blocos devem ser idênticos aos de um 8x4 em que a
  // última coluna e a última linha foram repetidas à mão.
  u32 levels = 0;
  const auto chain = syntheticChain(6, 3, levels);
  std::vector<u8> top(chain.begin(), chain.begin() + 6 * 3 * 4), padded(8 * 4 * 4);
  for (u32 y = 0; y < 4; ++y)
    for (u32 x = 0; x < 8; ++x)
      std::memcpy(padded.data() + (y * 8 + x) * 4, top.data() + (std::min(y, 2u) * 6 + std::min(x, 5u)) * 4, 4);
  Bc7EncodeOptions options;
  options.threads = 1;
  std::vector<u8> edge, reference;
  AE_EXPECT_TRUE(encodeBc7Chain(top, 6, 3, 1, options, edge) && encodeBc7Chain(padded, 8, 4, 1, options, reference),
                 "6x3 e 8x4 codificados");
  AE_EXPECT_EQ(static_cast<u32>(edge.size()), 32u, "6x3 ocupa 2 blocos");
  AE_EXPECT_TRUE(edge == reference, "borda repetida: mesmos blocos do 8x4 preenchido");
  std::vector<u8> decoded, decodedPadded;
  AE_EXPECT_TRUE(decodeBc7Level(edge, 6, 3, decoded) && decoded.size() == 6 * 3 * 4, "nível 0 só com os texels reais");
  AE_EXPECT_TRUE(decodeBc7Level(reference, 8, 4, decodedPadded), "8x4 decodificado");
  bool same = true;
  for (u32 y = 0; y < 3; ++y) same = same && std::memcmp(decoded.data() + y * 6 * 4, decodedPadded.data() + y * 8 * 4, 6 * 4) == 0;
  AE_EXPECT_TRUE(same, "decodificar recorta o bloco parcial no lugar certo");
  // Cadeia inteira 6x3 -> 3x1 -> 1x1 (todos parciais) num gradiente suave.
  std::vector<u8> smooth;
  for (u32 w = 6, h = 3;; w = w > 1 ? w / 2 : 1, h = h > 1 ? h / 2 : 1) {
    for (u32 y = 0; y < h; ++y)
      for (u32 x = 0; x < w; ++x) smooth.insert(smooth.end(), {u8(60 + 20 * x), u8(90 + 15 * y), 140, 255});
    if (w == 1 && h == 1) break;
  }
  std::vector<u8> blocks;
  AE_EXPECT_TRUE(encodeBc7Chain(smooth, 6, 3, 3, options, blocks), "cadeia parcial codificada");
  AE_EXPECT_EQ(static_cast<u64>(blocks.size()), u64{2 * 16 + 16 + 16}, "2 blocos + 1 + 1");
  AE_EXPECT_TRUE(decodeBc7Level(std::span(blocks.data(), 32), 6, 3, decoded), "nível 0 do gradiente");
  const double smoothDb = psnr(decoded.data(), smooth.data(), decoded.size());
  std::printf("BC7 gradiente 6x3: PSNR %.2f dB\n", smoothDb);
  AE_EXPECT_TRUE(smoothDb > 34.0, "gradiente pequeno fiel");
  // Tamanho incoerente e cancelamento falham fechados.
  AE_EXPECT_TRUE(!encodeBc7Chain(std::span(chain.data(), chain.size() - 4), 6, 3, levels, options, blocks) && blocks.empty(),
                 "tamanho errado recusado");
  std::atomic<bool> cancel{true};
  options.cancel = &cancel;
  AE_EXPECT_TRUE(!encodeBc7Chain(chain, 6, 3, levels, options, blocks) && blocks.empty(), "cancelado");
}

AE_TEST(bc7_aetex_header_round_trips_with_the_new_format_codes) {
  for (const auto format : {VK_FORMAT_BC7_SRGB_BLOCK, VK_FORMAT_BC7_UNORM_BLOCK}) {
    rhi::ImageDesc description{};
    description.width = 300;
    description.height = 200;
    description.mipLevels = 9;
    description.format = format;
    description.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    description.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    const u64 payload = rhi::sampledChainByteSize(description);
    AE_EXPECT_EQ(payload, bc7ChainBytes(300, 200, 9), "RHI e codec concordam no tamanho da cadeia");
    u8 header[32];
    AE_EXPECT_TRUE(encodeTextureHeader(description, payload, header), "cabeçalho escrito");
    TexturePayload decoded;
    AE_EXPECT_TRUE(decodeTextureHeader(header, 32 + payload, decoded), "cabeçalho lido");
    AE_EXPECT_TRUE(decoded.description.format == format && decoded.description.width == 300 &&
                       decoded.description.height == 200 && decoded.description.mipLevels == 9 && decoded.payloadBytes == payload,
                   "mesma descrição");
    AE_EXPECT_TRUE(!decodeTextureHeader(header, 31 + payload, decoded), "arquivo truncado recusado");
  }
}

namespace {
std::vector<u8> readAll(const char *path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}
} // namespace

// O desktop sem ASTC cria o BC7 a partir do mestre ASTC decodificado (a reserva
// RGBA8 do pacote é limitada a 512 px). O nível do mestre do tamanho da reserva
// tem de bater com ela; bytes ou formato errados falham fechados.
AE_TEST(astc_master_chain_decodes_to_rgba8_matching_the_package_reserve) {
  const auto master = readAll("samples/dirt-road/Imported/texture_067.aetex");
  const auto reserve = readAll("samples/dirt-road/Imported/texture_067-fallback.aetex");
  TexturePayload masterPayload, reservePayload;
  AE_EXPECT_TRUE(master.size() > 32 && decodeTextureHeader(std::span(master.data(), 32), master.size(), masterPayload),
                 "mestre lido");
  AE_EXPECT_TRUE(reserve.size() > 32 && decodeTextureHeader(std::span(reserve.data(), 32), reserve.size(), reservePayload),
                 "reserva lida");
  const auto &m = masterPayload.description;
  const auto &r = reservePayload.description;
  AE_EXPECT_TRUE(astcBlockSide(m.format) == 6, "mestre em ASTC 6x6");
  AE_EXPECT_TRUE(r.format == VK_FORMAT_R8G8B8A8_SRGB && m.width >= r.width, "reserva RGBA8 não maior que o mestre");
  std::vector<u8> rgba;
  const std::span<const u8> blocks(master.data() + 32, master.size() - 32);
  const u32 side = astcBlockSide(m.format);
  const bool srgb = astcSrgb(m.format);
  AE_EXPECT_TRUE(srgb, "mestre do albedo em sRGB");
  AE_EXPECT_TRUE(decodeAstcChain(blocks, side, srgb, m.width, m.height, m.mipLevels, rgba), "cadeia ASTC decodificada");
  AE_EXPECT_EQ(static_cast<u64>(rgba.size()), rgba8ChainBytes(m.width, m.height, m.mipLevels), "RGBA8 da cadeia inteira");
  usize offset = 0;
  u32 w = m.width, h = m.height;
  while (w > r.width) {
    offset += usize(w) * h * 4;
    w = std::max(w / 2, 1u);
    h = std::max(h / 2, 1u);
  }
  AE_EXPECT_TRUE(w == r.width && h == r.height, "um nível do mestre tem o tamanho da reserva");
  const double db = psnr(rgba.data() + offset, reserve.data() + 32, usize(w) * h * 4);
  std::printf("ASTC 6x6 decodificado x reserva %ux%u: PSNR %.2f dB\n", w, h, db);
  AE_EXPECT_TRUE(db > 30.0, "mestre decodificado fiel à reserva");
  // O BC7 da cadeia do mestre ocupa um quarto do RGBA8.
  std::vector<u8> bc7;
  Bc7EncodeOptions options;
  AE_EXPECT_TRUE(encodeBc7Chain(rgba, m.width, m.height, m.mipLevels, options, bc7), "BC7 do mestre");
  AE_EXPECT_EQ(static_cast<u64>(bc7.size()), bc7ChainBytes(m.width, m.height, m.mipLevels), "tamanho BC7");
  // Falha fechada.
  AE_EXPECT_TRUE(!decodeAstcChain(std::span(blocks.data(), blocks.size() - 16), side, srgb, m.width, m.height, m.mipLevels, rgba),
                 "cadeia truncada recusada");
  AE_EXPECT_TRUE(!decodeAstcChain(blocks, side, srgb, m.width, m.height, m.mipLevels - 1, rgba), "bytes sobrando recusados");
  AE_EXPECT_TRUE(!decodeAstcChain(blocks, 5, srgb, m.width, m.height, m.mipLevels, rgba),
                 "bloco que não é 4, 6 ou 8 recusado");
  AE_EXPECT_EQ(astcBlockSide(VK_FORMAT_R8G8B8A8_SRGB), 0u, "RGBA8 não é ASTC");
}
