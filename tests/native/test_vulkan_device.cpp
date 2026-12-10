// Base Vulkan com dispositivo real (lavapipe no host, a GPU no Windows):
// alvo aether_gpu_tests, criado só quando há loader Vulkan. Sem dispositivo,
// os testes avisam e passam — a máquina não tem o que medir.
#include "rhi/device.h"
#include "rhi/upload_context.h"
#include "harness.h"

#include <cstdio>
#include <cstring>
#include <vector>

using namespace ae;
using namespace ae::rhi;

// Upload em lote num dispositivo real: N buffers numa submissão; fora do lote,
// uma por recurso. O conteúdo é conferido lendo de volta da GPU.
AE_TEST(vulkan_upload_batch_publishes_many_resources_in_one_submission) {
  VulkanDevice device;
  if (!device.initialize("aether_tests")) {
    std::printf("VULKAN_BASE: sem dispositivo Vulkan nesta máquina; teste de lote pulado\n");
    return;
  }
  VulkanUploadContext upload;
  AE_EXPECT_TRUE(upload.initialize(device.handle(), device.graphicsQueueFamily()), "contexto de upload");
  auto &allocator = device.memoryAllocator();
  constexpr u32 Count = 24;
  std::vector<VulkanBuffer> buffers(Count);
  std::vector<std::vector<u32>> sources(Count);
  for (u32 i = 0; i < Count; ++i) {
    sources[i].resize(1024 + i * 97);
    for (usize v = 0; v < sources[i].size(); ++v) sources[i][v] = i * 100000u + static_cast<u32>(v);
    BufferDesc desc{};
    desc.sizeBytes = sources[i].size() * sizeof(u32);
    desc.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    AE_EXPECT_TRUE(allocator.createBuffer(desc, &buffers[i]), "buffer de destino");
  }
  const u32 before = upload.submissions();
  AE_EXPECT_TRUE(upload.beginBatch(), "abre o lote");
  for (u32 i = 0; i < Count; ++i)
    AE_EXPECT_TRUE(upload.uploadBuffer(allocator, sources[i].data(), sources[i].size() * sizeof(u32), buffers[i],
                                       VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT),
                   "grava a cópia no lote");
  AE_EXPECT_EQ(upload.submissions(), before, "nada é submetido antes de fechar o lote");
  AE_EXPECT_TRUE(upload.endBatch(), "fecha o lote");
  AE_EXPECT_EQ(upload.submissions(), before + 1, "uma submissão para 24 buffers");

  // Leitura de volta: copia cada destino para um buffer de host e compara.
  VulkanUploadContext readback;
  AE_EXPECT_TRUE(readback.initialize(device.handle(), device.graphicsQueueFamily()), "contexto de leitura");
  bool allMatch = true;
  for (u32 i = 0; i < Count; ++i) {
    BufferDesc hostDesc{};
    hostDesc.sizeBytes = buffers[i].sizeBytes();
    hostDesc.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    hostDesc.cpuAccess = CpuAccess::Random;
    hostDesc.preferDeviceMemory = false;
    VulkanBuffer host;
    AE_EXPECT_TRUE(allocator.createBuffer(hostDesc, &host) && host.mappedData(), "buffer de leitura");
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = device.graphicsQueueFamily();
    vkCreateCommandPool(device.handle(), &poolInfo, nullptr, &pool);
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo allocInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool,
                                          VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    vkAllocateCommandBuffers(device.handle(), &allocInfo, &command);
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    vkBeginCommandBuffer(command, &begin);
    VkBufferCopy copy{0, 0, buffers[i].sizeBytes()};
    vkCmdCopyBuffer(command, buffers[i].handle(), host.handle(), 1, &copy);
    vkEndCommandBuffer(command);
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &command;
    vkQueueSubmit(device.graphicsQueue(), 1, &submit, VK_NULL_HANDLE);
    vkQueueWaitIdle(device.graphicsQueue());
    allocator.invalidateBuffer(host);
    allMatch = allMatch && std::memcmp(host.mappedData(), sources[i].data(), buffers[i].sizeBytes()) == 0;
    vkDestroyCommandPool(device.handle(), pool, nullptr);
  }
  AE_EXPECT_TRUE(allMatch, "a GPU recebeu os 24 conteúdos certos");

  // Fora de lote: cada upload continua síncrono, uma submissão por recurso.
  const u32 single = upload.submissions();
  for (u32 i = 0; i < 3; ++i)
    AE_EXPECT_TRUE(upload.uploadBuffer(allocator, sources[i].data(), sources[i].size() * sizeof(u32), buffers[i],
                                       VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT),
                   "upload avulso");
  AE_EXPECT_EQ(upload.submissions(), single + 3, "três avulsos, três submissões");

  // Lote abortado não submete nada.
  const u32 aborted = upload.submissions();
  upload.beginBatch();
  upload.uploadBuffer(allocator, sources[0].data(), sources[0].size() * sizeof(u32), buffers[0],
                      VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT);
  upload.abortBatch();
  AE_EXPECT_EQ(upload.submissions(), aborted, "lote abortado é descartado");
  std::printf("VULKAN_BASE: lote de %u buffers em 1 submissão; staging total %.1f KiB\n", Count,
              static_cast<double>(upload.stagedBytes()) / 1024.0);
  buffers.clear();
  upload.shutdown();
  readback.shutdown();
}
