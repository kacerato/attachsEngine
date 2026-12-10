// Envelope do arquivo de cache de pipeline (rhi/pipeline_cache.h). Separado
// de pipeline_cache.cpp por não chamar Vulkan: os testes puros o usam sem
// ligar o loader.
#include "rhi/pipeline_cache.h"

#include <cstring>

namespace ae::rhi {

namespace {
constexpr u32 kEnvelopeMagic = 0x43504541u; // "AEPC"
constexpr u32 kEnvelopeVersion = 1;
// Envelope: magic, versão, tamanho do blob, FNV-1a 64 do blob, identidade.
constexpr usize kEnvelopeBytes = 4 + 4 + 8 + 8 + 4 + 4 + 4 + VK_UUID_SIZE;
// Cabeçalho VkPipelineCacheHeaderVersionOne (spec 1.1, §10.6).
constexpr usize kDriverHeaderBytes = 16 + VK_UUID_SIZE;

u64 fnv1a64(std::span<const u8> bytes) {
  u64 hash = 0xcbf29ce484222325ull;
  for (const u8 byte : bytes) hash = (hash ^ byte) * 0x100000001b3ull;
  return hash;
}
void put32(std::vector<u8> &out, u32 value) {
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<u8>(value >> (8 * i)));
}
void put64(std::vector<u8> &out, u64 value) {
  for (int i = 0; i < 8; ++i) out.push_back(static_cast<u8>(value >> (8 * i)));
}
u32 get32(std::span<const u8> in, usize at) {
  u32 value = 0;
  for (int i = 0; i < 4; ++i) value |= static_cast<u32>(in[at + i]) << (8 * i);
  return value;
}
u64 get64(std::span<const u8> in, usize at) {
  u64 value = 0;
  for (int i = 0; i < 8; ++i) value |= static_cast<u64>(in[at + i]) << (8 * i);
  return value;
}
} // namespace

std::vector<u8> wrapPipelineCacheBlob(const PipelineCacheIdentity &identity, std::span<const u8> driverBlob) {
  std::vector<u8> out;
  out.reserve(kEnvelopeBytes + driverBlob.size());
  put32(out, kEnvelopeMagic);
  put32(out, kEnvelopeVersion);
  put64(out, driverBlob.size());
  put64(out, fnv1a64(driverBlob));
  put32(out, identity.vendorId);
  put32(out, identity.deviceId);
  put32(out, identity.driverVersion);
  out.insert(out.end(), identity.cacheUuid, identity.cacheUuid + VK_UUID_SIZE);
  out.insert(out.end(), driverBlob.begin(), driverBlob.end());
  return out;
}

std::span<const u8> unwrapPipelineCacheBlob(const PipelineCacheIdentity &identity, std::span<const u8> file) {
  if (file.size() < kEnvelopeBytes + kDriverHeaderBytes) return {};
  if (get32(file, 0) != kEnvelopeMagic || get32(file, 4) != kEnvelopeVersion) return {};
  const u64 size = get64(file, 8);
  if (size != file.size() - kEnvelopeBytes) return {};
  if (get32(file, 24) != identity.vendorId || get32(file, 28) != identity.deviceId ||
      get32(file, 32) != identity.driverVersion ||
      std::memcmp(file.data() + 36, identity.cacheUuid, VK_UUID_SIZE) != 0)
    return {};
  const auto blob = file.subspan(kEnvelopeBytes);
  if (fnv1a64(blob) != get64(file, 16)) return {};
  // O cabeçalho do próprio driver tem de concordar com o envelope.
  if (get32(blob, 0) < kDriverHeaderBytes || get32(blob, 4) != VK_PIPELINE_CACHE_HEADER_VERSION_ONE ||
      get32(blob, 8) != identity.vendorId || get32(blob, 12) != identity.deviceId ||
      std::memcmp(blob.data() + 16, identity.cacheUuid, VK_UUID_SIZE) != 0)
    return {};
  return blob;
}

} // namespace ae::rhi
