// Base Vulkan universal, partes puras: envelope do cache de pipeline
// persistente e escolha de GPU. Os testes que precisam de um dispositivo real
// ficam em test_vulkan_device.cpp (alvo aether_gpu_tests).
#include "rhi/physical_device_choice.h"
#include "rhi/pipeline_cache.h"
#include "harness.h"

#include <cstdio>
#include <cstring>
#include <vector>

using namespace ae;
using namespace ae::rhi;

namespace {

PipelineCacheIdentity identity(u32 vendor, u32 device, u32 driver, u8 seed) {
  PipelineCacheIdentity id{};
  id.vendorId = vendor;
  id.deviceId = device;
  id.driverVersion = driver;
  for (u32 i = 0; i < VK_UUID_SIZE; ++i) id.cacheUuid[i] = static_cast<u8>(seed + i);
  return id;
}

// Blob no formato que o driver devolve: cabeçalho VersionOne + dados.
std::vector<u8> driverBlob(const PipelineCacheIdentity &id, usize payload) {
  std::vector<u8> blob(16 + VK_UUID_SIZE + payload);
  const u32 header[4] = {static_cast<u32>(16 + VK_UUID_SIZE), VK_PIPELINE_CACHE_HEADER_VERSION_ONE, id.vendorId,
                         id.deviceId};
  std::memcpy(blob.data(), header, sizeof(header));
  std::memcpy(blob.data() + 16, id.cacheUuid, VK_UUID_SIZE);
  for (usize i = 0; i < payload; ++i) blob[16 + VK_UUID_SIZE + i] = static_cast<u8>(i * 7);
  return blob;
}

} // namespace

AE_TEST(vulkan_pipeline_cache_file_round_trips_only_for_the_same_gpu_and_driver) {
  const auto id = identity(0x5143, 0x43050a01, 512, 3);
  const auto blob = driverBlob(id, 4096);
  const auto file = wrapPipelineCacheBlob(id, blob);
  const auto back = unwrapPipelineCacheBlob(id, file);
  AE_EXPECT_TRUE(back.size() == blob.size() && std::memcmp(back.data(), blob.data(), blob.size()) == 0,
                 "o mesmo aparelho recebe o blob intacto");
  AE_EXPECT_TRUE(unwrapPipelineCacheBlob(identity(0x5143, 0x43050a01, 513, 3), file).empty(),
                 "driver atualizado descarta o cache");
  AE_EXPECT_TRUE(unwrapPipelineCacheBlob(identity(0x10de, 0x2684, 512, 3), file).empty(), "outra GPU descarta");
  AE_EXPECT_TRUE(unwrapPipelineCacheBlob(identity(0x5143, 0x43050a01, 512, 9), file).empty(), "outro UUID descarta");
  auto corrupted = file;
  corrupted[corrupted.size() - 5] ^= 0x40;
  AE_EXPECT_TRUE(unwrapPipelineCacheBlob(id, corrupted).empty(), "um bit trocado no blob descarta (hash)");
  auto truncated = file;
  truncated.resize(truncated.size() - 100);
  AE_EXPECT_TRUE(unwrapPipelineCacheBlob(id, truncated).empty(), "arquivo truncado descarta");
  AE_EXPECT_TRUE(unwrapPipelineCacheBlob(id, {}).empty(), "arquivo ausente não semeia");
  // Envelope íntegro com cabeçalho do driver de outra GPU: o driver não o
  // validaria por nós em todo aparelho, então o envelope recusa.
  const auto foreign = wrapPipelineCacheBlob(id, driverBlob(identity(0x10de, 0x2684, 512, 3), 64));
  AE_EXPECT_TRUE(unwrapPipelineCacheBlob(id, foreign).empty(), "cabeçalho interno de outra GPU descarta");
}

AE_TEST(vulkan_device_choice_prefers_discrete_then_version_then_memory_and_honors_override) {
  std::vector<PhysicalDeviceCandidate> laptop{
      {0, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, VK_API_VERSION_1_3, 2ull << 30, "Intel(R) Iris(R) Xe"},
      {1, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, VK_API_VERSION_1_3, 8ull << 30, "NVIDIA GeForce RTX 4060"},
      {2, VK_PHYSICAL_DEVICE_TYPE_CPU, VK_API_VERSION_1_3, 0, "llvmpipe"}};
  AE_EXPECT_EQ(choosePhysicalDevice(laptop, nullptr), 1, "dedicada vence a integrada que aparece antes");
  AE_EXPECT_EQ(choosePhysicalDevice(laptop, "0"), 0, "índice força a integrada");
  AE_EXPECT_EQ(choosePhysicalDevice(laptop, "llvmpipe"), 2, "trecho do nome força a GPU de software");
  AE_EXPECT_EQ(choosePhysicalDevice(laptop, "AMD"), 1, "nome inexistente cai na pontuação");
  std::vector<PhysicalDeviceCandidate> twoDiscrete{
      {0, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, VK_API_VERSION_1_2, 16ull << 30, "antiga"},
      {1, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, VK_API_VERSION_1_3, 8ull << 30, "nova"}};
  AE_EXPECT_EQ(choosePhysicalDevice(twoDiscrete, nullptr), 1, "empate de tipo: maior versão da API");
  std::vector<PhysicalDeviceCandidate> phone{
      {0, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, VK_API_VERSION_1_3, 12ull << 30, "Adreno (TM) 735"}};
  AE_EXPECT_EQ(choosePhysicalDevice(phone, nullptr), 0, "celular com uma GPU não muda");
  AE_EXPECT_EQ(choosePhysicalDevice({}, nullptr), -1, "nenhuma GPU");
}
