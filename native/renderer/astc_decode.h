#pragma once
#include "core/base.h"

#include <span>
#include <vector>

namespace ae::renderer {
// Decodifica uma cadeia ASTC LDR (4x4, 6x6 ou 8x8; sRGB ou linear) para RGBA8
// contíguo, nível por nível. Serve ao desktop sem ASTC: o mestre de resolução
// cheia do pacote vira a fonte do BC7 (o RGBA8 de reserva é limitado a 512 px).
// Sem Vulkan (aether_renderer não depende do backend): o formato chega como
// lado do bloco e espaço de cor; `astcBlockSide`/`astcSrgb` em texture_payload.h
// traduzem um VkFormat. Falha fechada: bloco que não é 4, 6 ou 8 ou bytes que
// não fecham a cadeia.
bool decodeAstcChain(std::span<const u8> blocks, u32 blockSide, bool srgb, u32 width, u32 height, u32 levels,
                     std::vector<u8> &rgba);
} // namespace ae::renderer
