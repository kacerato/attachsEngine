#pragma once
#include "core/base.h"

#include <atomic>
#include <span>
#include <vector>

namespace ae::renderer {
// BC7 (BPTC) para GPUs de desktop sem ASTC — o caso do Windows.
//
// Referências: Unity 6000.0, formato padrão por plataforma do Texture Importer
// (Standalone: BC7 para RGBA de alta qualidade;
// https://docs.unity3d.com/6000.0/Documentation/Manual/class-TextureImporterOverride.html)
// e Godot 4.3, modo VRAM Compressed (S3TC/BPTC no desktop, ETC2/ASTC no
// celular; https://docs.godotengine.org/en/4.3/tutorials/assets_pipeline/importing_images.html).
// O codificador de bloco é o bc7enc de Rich Geldreich (third_party/bc7enc).
//
// Blocos de 4x4 texels em 16 bytes (8 bits/texel), metade do RGBA8 em banda e
// um quarto em memória. As bordas de um nível com lado não múltiplo de 4
// repetem o último texel, como o Vulkan espera de um formato em blocos.

// Bytes de um nível BC7.
constexpr u64 bc7LevelBytes(u32 width, u32 height) {
  return static_cast<u64>((width + 3) / 4) * ((height + 3) / 4) * 16;
}
u64 bc7ChainBytes(u32 width, u32 height, u32 levels);
// Bytes de uma cadeia RGBA8 contígua (o layout de `mipChain` e do AETX).
u64 rgba8ChainBytes(u32 width, u32 height, u32 levels);

enum class Bc7Quality : u8 {
  // Importação e primeira abertura no desktop: modos 1 e 6 com poucas
  // partições, ~5x mais rápido que Balanced, ~0,5 dB abaixo.
  Fast,
  // Ferramenta de cozimento: todos os modos, partições completas.
  Balanced,
};

struct Bc7EncodeOptions {
  // Cor em sRGB usa pesos perceptuais (Y mais pesado); dados (normal,
  // rugosidade, oclusão) usam pesos iguais por canal.
  bool perceptual = true;
  Bc7Quality quality = Bc7Quality::Fast;
  // 0 = núcleos da máquina. Cada trabalhador codifica faixas de blocos.
  u32 threads = 0;
  const std::atomic<bool> *cancel = nullptr;
};

// Codifica a cadeia RGBA8 inteira (níveis contíguos, maior primeiro) em BC7.
// Falha fechada: tamanhos inconsistentes ou cancelamento deixam `out` vazio.
bool encodeBc7Chain(std::span<const u8> rgba, u32 width, u32 height, u32 levels,
                    const Bc7EncodeOptions &options, std::vector<u8> &out);
// Decodifica um nível BC7 em RGBA8 (prévia e testes).
bool decodeBc7Level(std::span<const u8> blocks, u32 width, u32 height, std::vector<u8> &rgba);
} // namespace ae::renderer
