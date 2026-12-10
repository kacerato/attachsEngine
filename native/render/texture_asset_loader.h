#pragma once

#include "rhi/device.h"
#include "rhi/resource.h"
#include "rhi/upload_context.h"

#include "platform/asset_source.h"
#include <atomic>
#include <string>
#include <vector>

namespace ae::render {

struct AssetTextureResidency final {
  u32 sourceWidth=0,sourceHeight=0,sourceLevels=0;
  u32 residentWidth=0,residentHeight=0,residentLevels=0,baseMip=0;
  u64 sourceBytes=0,residentBytes=0;
};

// Desktop (Windows): GPUs sem ASTC recebem o RGBA8 de reserva dos pacotes como
// BC7 — um quarto da memória. Ordem: `<nome>-bc7.aetex` cozido no pacote,
// depois `cacheDirectory/<impressão>.aetex`, por último a codificação (que
// grava no cache). Desligado por padrão: o Android não muda.
struct TextureTranscodeOptions final {
  bool bc7 = false;
  std::string cacheDirectory;
};
void setTextureTranscodeOptions(TextureTranscodeOptions options);
const TextureTranscodeOptions &textureTranscodeOptions();

bool loadAssetTexture(rhi::VulkanDevice &device, rhi::VulkanUploadContext &upload,
                        platform::AssetSource *assets, const char *name, u32 maxDimension,
                        u64 budgetBytes, const rhi::SamplerDesc &samplerDescription,
                        bool sampleMipChain,
                        rhi::VulkanImage &image, rhi::VulkanSampler &sampler,
                        const std::atomic<bool> *cancel = nullptr,
                        const char *diagnosticCategory = "Texture",
                        u32 residencyMipBias = 0,
                        AssetTextureResidency *residency = nullptr);

} // namespace ae::render
