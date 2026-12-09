#include "render/texture_asset_loader.h"

#include "renderer/texture_payload.h"

#include "platform/log.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>

namespace ae::render {

bool loadAssetTexture(rhi::VulkanDevice &device, rhi::VulkanUploadContext &upload,
                      platform::AssetSource *assets, const char *name, u32 maxDimension,
                      u64 budgetBytes, const rhi::SamplerDesc &samplerDescription,
                      bool sampleMipChain,
                      rhi::VulkanImage &image, rhi::VulkanSampler &sampler,
                      const std::atomic<bool> *cancel, const char *diagnosticCategory,
                      u32 residencyMipBias, AssetTextureResidency *residency) {
  auto asset = assets != nullptr && name != nullptr ? assets->open(name) : nullptr;
  if (!asset) {
    platform::logPrint(platform::LogLevel::Error, "Aether.Android", "[%s] Asset ausente: %s",
                       diagnosticCategory, name != nullptr ? name : "(null)");
    return false;
  }
  std::array<u8, 32> header{};
  renderer::TexturePayload payload;
  if (!platform::readExact(*asset, header.data(), header.size(), cancel) ||
      !renderer::decodeTextureHeader(header, asset->size(), payload)) return false;
  const auto sourceDescription = payload.description;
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
  const u64 offset=32+resident.byteOffset,size=resident.byteSize;
  if (!asset->seek(offset)) return false;
  std::vector<u8> payloadBytes(static_cast<usize>(size));
  if (!platform::readExact(*asset, payloadBytes.data(), payloadBytes.size(), cancel) ||
      (cancel != nullptr && cancel->load()) ||
      !device.memoryAllocator().createImage(description, &image) ||
      !upload.uploadSampledMipChain(device.memoryAllocator(), payloadBytes.data(), size, image)) return false;
  rhi::SamplerDesc residentSampler = samplerDescription;
  if (sampleMipChain)
    residentSampler.maxLod = static_cast<float>(description.mipLevels - 1);
  if (!sampler.initialize(device.handle(), residentSampler)) return false;
  if(residency) *residency={sourceDescription.width,sourceDescription.height,sourceDescription.mipLevels,
      description.width,description.height,description.mipLevels,baseMip,payload.payloadBytes,size};
  platform::logPrint(platform::LogLevel::Info, "Aether.Android",
      "[%s] texture=%s resident=%ux%u mips=%u bytes=%llu", diagnosticCategory, name,
      description.width, description.height, description.mipLevels,
      static_cast<unsigned long long>(size));
  return true;
}

} // namespace ae::render
