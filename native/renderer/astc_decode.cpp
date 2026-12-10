#include "renderer/astc_decode.h"

#include <astcenc.h>

namespace ae::renderer {
bool decodeAstcChain(std::span<const u8> blocks, u32 side, bool srgb, u32 width, u32 height, u32 levels,
                     std::vector<u8> &rgba) {
  rgba.clear();
  if ((side != 4 && side != 6 && side != 8) || !width || !height || !levels || levels > 32) return false;
  astcenc_config config{};
  if (astcenc_config_init(srgb ? ASTCENC_PRF_LDR_SRGB : ASTCENC_PRF_LDR, side, side, 1, ASTCENC_PRE_FASTEST,
                          ASTCENC_FLG_DECOMPRESS_ONLY, &config) != ASTCENC_SUCCESS) return false;
  astcenc_context *context = nullptr;
  if (astcenc_context_alloc(&config, 1, &context, nullptr) != ASTCENC_SUCCESS || !context) return false;
  const astcenc_swizzle swizzle{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
  usize total = 0;
  for (u32 level = 0, w = width, h = height; level < levels; ++level, w = w > 1 ? w / 2 : 1, h = h > 1 ? h / 2 : 1)
    total += static_cast<usize>(w) * h * 4;
  std::vector<u8> out(total);
  usize source = 0, target = 0;
  bool ok = true;
  for (u32 level = 0, w = width, h = height; ok && level < levels; ++level, w = w > 1 ? w / 2 : 1, h = h > 1 ? h / 2 : 1) {
    const usize bytes = static_cast<usize>((w + side - 1) / side) * ((h + side - 1) / side) * 16;
    void *slice = out.data() + target;
    astcenc_image image{};
    image.dim_x = w;
    image.dim_y = h;
    image.dim_z = 1;
    image.data_type = ASTCENC_TYPE_U8;
    image.data = &slice;
    ok = source + bytes <= blocks.size() &&
         astcenc_decompress_image(context, blocks.data() + source, bytes, &image, &swizzle, 0) == ASTCENC_SUCCESS &&
         astcenc_decompress_reset(context) == ASTCENC_SUCCESS;
    source += bytes;
    target += static_cast<usize>(w) * h * 4;
  }
  astcenc_context_free(context);
  if (!ok || source != blocks.size()) return false;
  rgba = std::move(out);
  return true;
}
} // namespace ae::renderer
