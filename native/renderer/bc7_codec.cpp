#include "renderer/bc7_codec.h"

#include <bc7decomp.h>
#include <bc7enc.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <thread>

namespace ae::renderer {
namespace {
std::once_flag bc7Tables;

u32 next(u32 value) { return value > 1 ? value / 2 : 1; }

// Copia o bloco 4x4 em (bx,by), repetindo a última linha/coluna nas bordas.
void gatherBlock(const u8 *level, u32 width, u32 height, u32 bx, u32 by, u8 (&block)[64]) {
  for (u32 y = 0; y < 4; ++y) {
    const u32 sy = std::min(by * 4 + y, height - 1);
    for (u32 x = 0; x < 4; ++x) {
      const u32 sx = std::min(bx * 4 + x, width - 1);
      std::memcpy(block + (y * 4 + x) * 4, level + (static_cast<usize>(sy) * width + sx) * 4, 4);
    }
  }
}

bc7enc_compress_block_params parameters(const Bc7EncodeOptions &options) {
  bc7enc_compress_block_params params;
  bc7enc_compress_block_params_init(&params);
  if (options.perceptual) bc7enc_compress_block_params_init_perceptual_weights(&params);
  else bc7enc_compress_block_params_init_linear_weights(&params);
  if (options.quality == Bc7Quality::Fast) {
    // Modo 6 (uma partição, 7 bits) cobre a maioria dos blocos; o modo 1 com
    // poucas partições salva as bordas de duas cores.
    params.m_mode_mask = (1u << 1) | (1u << 6);
    params.m_max_partitions = 16;
    params.m_try_least_squares = false;
    params.m_uber_level = 0;
  } else {
    params.m_max_partitions = BC7ENC_MAX_PARTITIONS;
    params.m_uber_level = 1;
  }
  return params;
}
} // namespace

u64 bc7ChainBytes(u32 width, u32 height, u32 levels) {
  u64 total = 0;
  for (u32 level = 0; level < levels; ++level, width = next(width), height = next(height))
    total += bc7LevelBytes(width, height);
  return total;
}

u64 rgba8ChainBytes(u32 width, u32 height, u32 levels) {
  u64 total = 0;
  for (u32 level = 0; level < levels; ++level, width = next(width), height = next(height))
    total += static_cast<u64>(width) * height * 4;
  return total;
}

bool encodeBc7Chain(std::span<const u8> rgba, u32 width, u32 height, u32 levels,
                    const Bc7EncodeOptions &options, std::vector<u8> &out) {
  out.clear();
  if (!width || !height || !levels || levels > 32 || rgba.size() != rgba8ChainBytes(width, height, levels)) return false;
  std::call_once(bc7Tables, [] { bc7enc_compress_block_init(); });
  const auto params = parameters(options);
  // Cada nível vira uma lista de faixas (linhas de blocos); a fila é única
  // para a cadeia inteira, então os níveis pequenos não deixam núcleo parado.
  struct Band {const u8 *source; u8 *target; u32 width, height, row;};
  std::vector<u8> encoded(static_cast<usize>(bc7ChainBytes(width, height, levels)));
  std::vector<Band> bands;
  {
    usize source = 0, target = 0;
    for (u32 level = 0, w = width, h = height; level < levels; ++level, w = next(w), h = next(h)) {
      for (u32 row = 0; row < (h + 3) / 4; ++row) bands.push_back({rgba.data() + source, encoded.data() + target, w, h, row});
      source += static_cast<usize>(w) * h * 4;
      target += static_cast<usize>(bc7LevelBytes(w, h));
    }
  }
  std::atomic<usize> cursor{0};
  std::atomic<bool> stopped{false};
  const auto work = [&] {
    u8 block[64];
    for (usize index = cursor.fetch_add(1); index < bands.size(); index = cursor.fetch_add(1)) {
      if (options.cancel && options.cancel->load(std::memory_order_relaxed)) {stopped = true;return;}
      const auto &band = bands[index];
      const u32 columns = (band.width + 3) / 4;
      u8 *row = band.target + static_cast<usize>(band.row) * columns * 16;
      for (u32 bx = 0; bx < columns; ++bx) {
        gatherBlock(band.source, band.width, band.height, bx, band.row, block);
        bc7enc_compress_block(row + bx * 16, block, &params);
      }
    }
  };
  u32 threads = options.threads ? options.threads : std::max(1u, std::thread::hardware_concurrency());
  threads = static_cast<u32>(std::min<usize>(threads, bands.size()));
  std::vector<std::thread> pool;
  for (u32 i = 1; i < threads; ++i) pool.emplace_back(work);
  work();
  for (auto &thread : pool) thread.join();
  if (stopped) return false;
  out = std::move(encoded);
  return true;
}

bool decodeBc7Level(std::span<const u8> blocks, u32 width, u32 height, std::vector<u8> &rgba) {
  rgba.clear();
  if (!width || !height || blocks.size() != bc7LevelBytes(width, height)) return false;
  rgba.resize(static_cast<usize>(width) * height * 4);
  const u32 columns = (width + 3) / 4, rows = (height + 3) / 4;
  bc7decomp::color_rgba pixels[16];
  for (u32 by = 0; by < rows; ++by)
    for (u32 bx = 0; bx < columns; ++bx) {
      if (!bc7decomp::unpack_bc7(blocks.data() + (static_cast<usize>(by) * columns + bx) * 16, pixels)) {
        rgba.clear();
        return false;
      }
      for (u32 y = 0; y < 4 && by * 4 + y < height; ++y)
        for (u32 x = 0; x < 4 && bx * 4 + x < width; ++x)
          std::memcpy(rgba.data() + ((static_cast<usize>(by) * 4 + y) * width + bx * 4 + x) * 4, &pixels[y * 4 + x], 4);
    }
  return true;
}
} // namespace ae::renderer
