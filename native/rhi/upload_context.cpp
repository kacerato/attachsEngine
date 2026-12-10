#include "rhi/upload_context.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace ae::rhi {

namespace {
// Staging maior que isto é devolvido ao fim do lote: uma importação grande
// não deixa centenas de MB de memória de host presos depois de terminar.
constexpr u64 kRetainedStagingBytes = 64ull << 20;
constexpr u64 kMinimumStagingBytes = 4ull << 20;
constexpr u64 kStagingAlignment = 16;

u64 alignUp(u64 value, u64 alignment) { return (value + alignment - 1) / alignment * alignment; }
} // namespace

VulkanUploadContext::~VulkanUploadContext() {
  shutdown();
}

bool VulkanUploadContext::initialize(VkDevice device, u32 queueFamilyIndex) {
  if (device == VK_NULL_HANDLE || device_ != VK_NULL_HANDLE) return false;
  device_ = device;
  vkGetDeviceQueue(device_, queueFamilyIndex, 0, &queue_);

  VkCommandPoolCreateInfo poolInfo{};
  poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  poolInfo.flags =
      VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  poolInfo.queueFamilyIndex = queueFamilyIndex;
  if (vkCreateCommandPool(device_, &poolInfo, nullptr, &commandPool_) != VK_SUCCESS) {
    shutdown();
    return false;
  }

  VkCommandBufferAllocateInfo commandInfo{};
  commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  commandInfo.commandPool = commandPool_;
  commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  commandInfo.commandBufferCount = 1;
  if (vkAllocateCommandBuffers(device_, &commandInfo, &commandBuffer_) != VK_SUCCESS) {
    shutdown();
    return false;
  }

  VkFenceCreateInfo fenceInfo{};
  fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  if (vkCreateFence(device_, &fenceInfo, nullptr, &fence_) != VK_SUCCESS) {
    shutdown();
    return false;
  }
  return true;
}

void VulkanUploadContext::shutdown() {
  if (recording_) {
    // Nunca deixar comandos gravados sem submeter: quem gravou conta com eles.
    batchOpen_ = false;
    submitAndWait();
  }
  staging_.reset();
  stagingOwner_ = nullptr;
  stagingCursor_ = 0;
  if (device_ != VK_NULL_HANDLE) {
    if (fence_ != VK_NULL_HANDLE) vkDestroyFence(device_, fence_, nullptr);
    if (commandPool_ != VK_NULL_HANDLE) vkDestroyCommandPool(device_, commandPool_, nullptr);
  }
  fence_ = VK_NULL_HANDLE;
  commandBuffer_ = VK_NULL_HANDLE;
  commandPool_ = VK_NULL_HANDLE;
  queue_ = VK_NULL_HANDLE;
  device_ = VK_NULL_HANDLE;
  recording_ = batchOpen_ = false;
}

bool VulkanUploadContext::beginBatch() {
  if (device_ == VK_NULL_HANDLE || batchOpen_) return false;
  batchOpen_ = true;
  return true;
}

bool VulkanUploadContext::endBatch() {
  if (!batchOpen_) return false;
  batchOpen_ = false;
  const bool ok = !recording_ || submitAndWait();
  if (staging_.isReady() && staging_.sizeBytes() > kRetainedStagingBytes) {
    staging_.reset();
    stagingOwner_ = nullptr;
  }
  return ok;
}

void VulkanUploadContext::abortBatch() {
  batchOpen_ = false;
  if (!recording_) return;
  recording_ = false;
  stagingCursor_ = 0;
  vkEndCommandBuffer(commandBuffer_);
  vkResetCommandPool(device_, commandPool_, 0);
}

bool VulkanUploadContext::ensureRecording() {
  if (recording_) return true;
  if (vkResetCommandPool(device_, commandPool_, 0) != VK_SUCCESS) return false;
  VkCommandBufferBeginInfo beginInfo{};
  beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(commandBuffer_, &beginInfo) != VK_SUCCESS) return false;
  recording_ = true;
  return true;
}

bool VulkanUploadContext::submitAndWait() {
  if (!recording_) return true;
  recording_ = false;
  stagingCursor_ = 0;
  // Fecho global: cada operação declara o consumidor principal (vértice,
  // fragmento), mas o mesmo buffer pode ser lido por compute (skin) ou por
  // cópia num quadro posterior. Uma barreira de memória cobre todos.
  VkMemoryBarrier closing{};
  closing.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
  closing.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  closing.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
  vkCmdPipelineBarrier(commandBuffer_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1,
                       &closing, 0, nullptr, 0, nullptr);
  if (vkEndCommandBuffer(commandBuffer_) != VK_SUCCESS) return false;
  VkSubmitInfo submitInfo{};
  submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submitInfo.commandBufferCount = 1;
  submitInfo.pCommandBuffers = &commandBuffer_;
  if (vkQueueSubmit(queue_, 1, &submitInfo, fence_) != VK_SUCCESS) return false;
  ++submissions_;
  const VkResult waitResult = vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
  if (waitResult != VK_SUCCESS) {
    // Não libere o staging ainda em uso se a espera falhou por falta de memória.
    // Em device-lost, o caller encerra/recria todo o contexto.
    vkQueueWaitIdle(queue_);
    return false;
  }
  return vkResetFences(device_, 1, &fence_) == VK_SUCCESS;
}

bool VulkanUploadContext::finishOperation() {
  return batchOpen_ || submitAndWait();
}

u8 *VulkanUploadContext::reserveStaging(VulkanMemoryAllocator &allocator, u64 bytes, u64 &offset) {
  if (stagingOwner_ != &allocator && staging_.isReady()) {
    if (!submitAndWait()) return nullptr;
    staging_.reset();
    stagingOwner_ = nullptr;
  }
  u64 start = alignUp(stagingCursor_, kStagingAlignment);
  if (staging_.isReady() && start + bytes > staging_.sizeBytes()) {
    // O lote atual ainda lê o staging: descarrega antes de reutilizá-lo.
    if (!submitAndWait()) return nullptr;
    start = 0;
  }
  if (!staging_.isReady() || bytes > staging_.sizeBytes()) {
    const u64 previous = staging_.isReady() ? staging_.sizeBytes() : 0;
    staging_.reset();
    BufferDesc desc{};
    desc.sizeBytes = std::max({bytes, previous * 2, kMinimumStagingBytes});
    desc.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    desc.memoryClass = MemoryClass::Staging;
    desc.cpuAccess = CpuAccess::SequentialWrite;
    desc.preferDeviceMemory = false;
    if (!allocator.createBuffer(desc, &staging_) || staging_.mappedData() == nullptr) {
      // Sem orçamento para crescer: tenta o tamanho exato.
      staging_.reset();
      desc.sizeBytes = bytes;
      if (!allocator.createBuffer(desc, &staging_) || staging_.mappedData() == nullptr) {
        staging_.reset();
        stagingOwner_ = nullptr;
        return nullptr;
      }
    }
    stagingOwner_ = &allocator;
    start = 0;
  }
  offset = start;
  stagingCursor_ = start + bytes;
  stagedBytes_ += bytes;
  return static_cast<u8 *>(staging_.mappedData()) + start;
}

bool VulkanUploadContext::uploadRgba8ToSampledImage(VulkanMemoryAllocator &allocator,
                                                     const void *sourceBytes,
                                                     u64 sourceSizeBytes,
                                                     VulkanImage &destination) {
  if (!isRgba8UploadValid(destination.description(), sourceSizeBytes)) return false;
  return uploadSampledMipChain(allocator, sourceBytes, sourceSizeBytes, destination);
}

bool VulkanUploadContext::uploadSampledMipChain(VulkanMemoryAllocator &allocator,
    const void *sourceBytes, u64 sourceSizeBytes, VulkanImage &destination) {
  const ImageDesc desc = destination.description();
  constexpr auto requiredUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  if (device_ == VK_NULL_HANDLE || sourceBytes == nullptr || !allocator.isReady() ||
      allocator.device() != device_ || destination.owner_ != &allocator ||
      !destination.isReady() || destination.uploadSubmitted_ ||
      desc.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT || (desc.usage & requiredUsage) != requiredUsage ||
      sourceSizeBytes == 0 || sourceSizeBytes != sampledChainByteSize(desc) || desc.mipLevels > 32) {
    return false;
  }

  u64 stagingOffset = 0;
  u8 *mapped = reserveStaging(allocator, sourceSizeBytes, stagingOffset);
  if (mapped == nullptr) return false;
  std::memcpy(mapped, sourceBytes, static_cast<usize>(sourceSizeBytes));
  if (!allocator.flushBuffer(staging_) || !ensureRecording()) return false;

  VkImageMemoryBarrier toTransfer{};
  toTransfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  toTransfer.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  toTransfer.image = destination.handle();
  toTransfer.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  toTransfer.subresourceRange.levelCount = desc.mipLevels;
  toTransfer.subresourceRange.layerCount = 1;
  toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(commandBuffer_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                       &toTransfer);

  std::array<VkBufferImageCopy, 32> copies{};
  u64 offset = stagingOffset;
  for (u32 mip = 0; mip < desc.mipLevels; ++mip) {
    auto &copy = copies[mip];
    copy.bufferOffset = offset;
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.mipLevel = mip;
    copy.imageSubresource.layerCount = 1;
    copy.imageExtent = {std::max(1u,desc.width>>mip), std::max(1u,desc.height>>mip), 1};
    offset += sampledMipByteSize(desc.format, copy.imageExtent.width, copy.imageExtent.height);
  }
  vkCmdCopyBufferToImage(commandBuffer_, staging_.handle(), destination.handle(),
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, desc.mipLevels, copies.data());

  VkImageMemoryBarrier toShaderRead{};
  toShaderRead.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  toShaderRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  toShaderRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  toShaderRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  toShaderRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  toShaderRead.image = destination.handle();
  toShaderRead.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  toShaderRead.subresourceRange.levelCount = desc.mipLevels;
  toShaderRead.subresourceRange.layerCount = 1;
  toShaderRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  toShaderRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(commandBuffer_, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                       &toShaderRead);
  destination.uploadSubmitted_ = true;
  return finishOperation();
}

bool VulkanUploadContext::uploadBuffer(VulkanMemoryAllocator &allocator, const void *sourceBytes,
    u64 sourceSizeBytes, VulkanBuffer &destination, VkPipelineStageFlags destinationStage,
    VkAccessFlags destinationAccess) {
  if (device_ == VK_NULL_HANDLE || sourceBytes == nullptr || sourceSizeBytes == 0 ||
      !allocator.isReady() || allocator.device() != device_ || destination.owner_ != &allocator ||
      !destination.isReady() || destination.sizeBytes() != sourceSizeBytes ||
      destinationStage == 0 || destinationAccess == 0) return false;

  u64 stagingOffset = 0;
  u8 *mapped = reserveStaging(allocator, sourceSizeBytes, stagingOffset);
  if (mapped == nullptr) return false;
  std::memcpy(mapped, sourceBytes, static_cast<usize>(sourceSizeBytes));
  if (!allocator.flushBuffer(staging_) || !ensureRecording()) return false;
  VkBufferCopy copy{stagingOffset, 0, sourceSizeBytes};
  vkCmdCopyBuffer(commandBuffer_, staging_.handle(), destination.handle(), 1, &copy);
  VkBufferMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = destinationAccess;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.buffer = destination.handle();
  barrier.size = sourceSizeBytes;
  vkCmdPipelineBarrier(commandBuffer_, VK_PIPELINE_STAGE_TRANSFER_BIT, destinationStage,
                       0, 0, nullptr, 1, &barrier, 0, nullptr);
  return finishOperation();
}

bool VulkanUploadContext::initializeImage(VulkanImage &image, VkImageLayout finalLayout,
                                          VkPipelineStageFlags destinationStage,
                                          VkAccessFlags destinationAccess) {
  if (device_ == VK_NULL_HANDLE || !image.isReady() || finalLayout == VK_IMAGE_LAYOUT_UNDEFINED ||
      destinationStage == 0) return false;
  const ImageDesc desc = image.description();
  if (!ensureRecording()) return false;
  const bool canClear = (desc.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0 && !desc.transient;
  VkImageSubresourceRange range{};
  range.aspectMask = desc.aspectMask;
  range.levelCount = desc.mipLevels;
  range.layerCount = desc.arrayLayers;
  VkImageMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image.handle();
  barrier.subresourceRange = range;
  VkPipelineStageFlags sourceStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
  barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (canClear) {
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(commandBuffer_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &barrier);
    if ((desc.aspectMask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0) {
      const VkClearDepthStencilValue clear{1.0f, 0};
      vkCmdClearDepthStencilImage(commandBuffer_, image.handle(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
    } else {
      const VkClearColorValue clear{{0.0f, 0.0f, 0.0f, 0.0f}};
      vkCmdClearColorImage(commandBuffer_, image.handle(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
    }
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    sourceStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
  }
  barrier.newLayout = finalLayout;
  barrier.dstAccessMask = destinationAccess;
  vkCmdPipelineBarrier(commandBuffer_, sourceStage, destinationStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
  return finishOperation();
}

} // namespace ae::rhi
