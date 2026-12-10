// Implementação real de VulkanDevice/VulkanSwapchain. VulkanDevice não é
// exercitada por teste nesta máquina — sem GPU nem loader Vulkan funcional
// (ver nota em device.h) — escrita para compilar e para ser correta contra
// a spec, revisada manualmente. VulkanSwapchain (item 5.2 do plano de
// lacunas) foi validada em execução real no shell Android — ver
// docs/ESTADO.md.
#include "rhi/device.h"
#include "rhi/surface_format.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "rhi/descriptor_indexing_support.h"
#include "rhi/physical_device_choice.h"
#include <vector>

// AETHER_VULKAN_VALIDATION é definida por device.h (controla o layout da
// própria classe VulkanDevice) — aqui só inclui <android/log.h> quando o
// bloco está de fato ativo; o host não tem esse header (ver nota em device.h).
#if AETHER_VULKAN_VALIDATION && defined(__ANDROID__)
#include <android/log.h>
#endif

namespace ae::rhi {

#if AETHER_VULKAN_VALIDATION
namespace {
constexpr const char *kValidationLogTag = "Aether.Vulkan";

// Item 2.1.6 do plano: mensagens de VK_LAYER_KHRONOS_validation/debug_utils
// chegam aqui (build debug apenas — ver initializeInstance) e são roteadas
// para o logcat, para aparecerem junto do resto do log do shell em vez de um
// canal separado que ninguém olha.
enum class ValidationLevel { Verbose, Info, Warn, Error };

void validationLog(ValidationLevel level, const char *format, ...) {
  va_list args;
  va_start(args, format);
#if defined(__ANDROID__)
  const int priority = level == ValidationLevel::Error  ? ANDROID_LOG_ERROR
                       : level == ValidationLevel::Warn ? ANDROID_LOG_WARN
                       : level == ValidationLevel::Info ? ANDROID_LOG_INFO
                                                        : ANDROID_LOG_VERBOSE;
  __android_log_vprint(priority, kValidationLogTag, format, args);
#else
  static const char *const prefixes[] = {"V", "I", "W", "E"};
  std::fprintf(stderr, "%s/%s: ", prefixes[static_cast<int>(level)], kValidationLogTag);
  std::vfprintf(stderr, format, args);
  std::fputc('\n', stderr);
#endif
  va_end(args);
}

// No Android debug a camada sobe sempre que estiver empacotada; no desktop só
// quando pedida, porque o binário de release também é o de medição.
bool validationRequested() {
#if defined(__ANDROID__)
  return true;
#else
  const char *value = std::getenv("AE_VULKAN_VALIDATION");
  return value != nullptr && value[0] != '\0' && value[0] != '0';
#endif
}

VKAPI_ATTR VkBool32 VKAPI_CALL debugUtilsCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT /*type*/,
    const VkDebugUtilsMessengerCallbackDataEXT *callbackData, void * /*userData*/) {
  const ValidationLevel level = (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)     ? ValidationLevel::Error
                                : (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) ? ValidationLevel::Warn
                                : (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT)    ? ValidationLevel::Info
                                                                                               : ValidationLevel::Verbose;
  validationLog(level, "[%s] %s", callbackData->pMessageIdName != nullptr ? callbackData->pMessageIdName : "?",
                callbackData->pMessage != nullptr ? callbackData->pMessage : "");
  // VK_FALSE: nunca abortar a chamada Vulkan que gerou o aviso — a camada de
  // validação já é opt-in; abortar a chamada mudaria o
  // comportamento observável do app entre build debug e release, o oposto
  // do que uma ferramenta de diagnóstico deve fazer.
  return VK_FALSE;
}
}  // namespace
#endif

VulkanSwapchain::~VulkanSwapchain() {
  shutdown();
}

void VulkanSwapchain::destroySwapchainObjects() {
  for (u32 i = 0; i < imageCount_; ++i) {
    if (imageViews_[i] != VK_NULL_HANDLE) {
      vkDestroyImageView(device_, imageViews_[i], nullptr);
      imageViews_[i] = VK_NULL_HANDLE;
    }
  }
  imageCount_ = 0;
  transferSourceSupported_ = false;
  if (swapchain_ != VK_NULL_HANDLE) {
    if (presentationScheduler_ != nullptr)
      presentationScheduler_->onSwapchainDestroyed(device_, swapchain_);
    vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
  }
  format_ = VK_FORMAT_UNDEFINED;
  extent_ = {0, 0};
}

void VulkanSwapchain::shutdown() {
  if (device_ != VK_NULL_HANDLE) {
    // O caller (AndroidVulkanSurface/shell) é responsável por já ter
    // esperado o device ficar ocioso antes de chamar shutdown — mesma
    // invariante documentada em ISwapchain::recreate. Repetir aqui a espera
    // seria mascarar um shutdown fora de ordem em vez de expor o bug.
    destroySwapchainObjects();
    if (inFlightFence_ != VK_NULL_HANDLE) {
      vkDestroyFence(device_, inFlightFence_, nullptr);
      inFlightFence_ = VK_NULL_HANDLE;
    }
    for (u32 i = 0; i < kMaxSwapchainImages; ++i) {
      if (renderFinishedSemaphores_[i] != VK_NULL_HANDLE) {
        vkDestroySemaphore(device_, renderFinishedSemaphores_[i], nullptr);
        renderFinishedSemaphores_[i] = VK_NULL_HANDLE;
      }
    }
    if (imageAvailableSemaphore_ != VK_NULL_HANDLE) {
      vkDestroySemaphore(device_, imageAvailableSemaphore_, nullptr);
      imageAvailableSemaphore_ = VK_NULL_HANDLE;
    }
  }
  device_ = VK_NULL_HANDLE;
  physicalDevice_ = VK_NULL_HANDLE;
  surface_ = VK_NULL_HANDLE;
  graphicsQueue_ = VK_NULL_HANDLE;
  presentationScheduler_ = nullptr;
  format_ = VK_FORMAT_UNDEFINED;
  extent_ = {0, 0};
}

bool VulkanSwapchain::initialize(VkDevice device, VkPhysicalDevice physicalDevice,
                                 VkSurfaceKHR surface, u32 graphicsQueueFamily,
                                 u32 width, u32 height,
                                 IVulkanPresentationScheduler *presentationScheduler) {
  if (device == VK_NULL_HANDLE || physicalDevice == VK_NULL_HANDLE ||
      surface == VK_NULL_HANDLE) {
    return false;
  }
  device_ = device;
  physicalDevice_ = physicalDevice;
  surface_ = surface;
  graphicsQueueFamily_ = graphicsQueueFamily;
  presentationScheduler_ = presentationScheduler;
  vkGetDeviceQueue(device_, graphicsQueueFamily_, 0, &graphicsQueue_);
  if (presentationScheduler_ != nullptr)
    presentationScheduler_->onQueueReady(device_, graphicsQueue_, graphicsQueueFamily_);

  // renderFinishedSemaphores_ não é criado aqui — depende de imageCount_,
  // só conhecido depois de recreate() (abaixo) consultar a swapchain real.
  VkSemaphoreCreateInfo semInfo{};
  semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
  if (vkCreateSemaphore(device_, &semInfo, nullptr, &imageAvailableSemaphore_) != VK_SUCCESS) {
    shutdown();
    return false;
  }
  VkFenceCreateInfo fenceInfo{};
  fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT; // primeiro wait não deve bloquear
  if (vkCreateFence(device_, &fenceInfo, nullptr, &inFlightFence_) != VK_SUCCESS) {
    shutdown();
    return false;
  }

  if (!recreate(width, height)) {
    shutdown();
    return false;
  }
  return true;
}

bool VulkanSwapchain::recreate(u32 newWidth, u32 newHeight) {
  if (device_ == VK_NULL_HANDLE) return false;

  // Nenhum comando pendente pode referenciar a swapchain antiga neste ponto
  // — mesma invariante documentada em ISwapchain::recreate (device.h):
  // destruir cedo demais é a causa mais comum de crash em resize/rotação em
  // apps Vulkan mobile. Um único frame em voo (item 5.2) simplifica isso: a
  // fence já garante que o frame anterior terminou antes do caller chamar
  // recreate (via acquireNextImage/present retornando OutOfDate).
  vkDeviceWaitIdle(device_);

  VkSurfaceCapabilitiesKHR caps{};
  if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice_, surface_, &caps) != VK_SUCCESS) {
    return false;
  }

  u32 formatCount = 0;
  if (vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice_, surface_, &formatCount, nullptr) !=
      VK_SUCCESS) {
    return false;
  }
  if (formatCount == 0) return false;
  VkSurfaceFormatKHR formats[32];
  formatCount = std::min(formatCount, 32u);
  const VkResult formatsResult =
      vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice_, surface_, &formatCount, formats);
  if (formatsResult != VK_SUCCESS && formatsResult != VK_INCOMPLETE) return false;
  VkSurfaceFormatKHR chosen{};
  if (!chooseSurfaceFormat({formats, formatCount}, chosen)) return false;

  // currentExtent == 0xFFFFFFFF é o sinal (spec Vulkan) de que a surface
  // permite ao app escolher o extent dentro de min/max — acontece em vários
  // drivers Android. Fora isso, currentExtent é a fonte de verdade, não o
  // width/height que o SO reportou (podem divergir por 1px em alguns
  // compositores; a spec é clara que currentExtent manda quando definido).
  VkExtent2D extent = caps.currentExtent;
  if (extent.width == 0xFFFFFFFFu) {
    extent.width = std::clamp(newWidth, caps.minImageExtent.width, caps.maxImageExtent.width);
    extent.height = std::clamp(newHeight, caps.minImageExtent.height, caps.maxImageExtent.height);
  }
  if (extent.width == 0 || extent.height == 0) {
    // Janela minimizada/surface sem área — recriar não faz sentido agora;
    // o caller deve tentar de novo quando a janela voltar a ter tamanho.
    return false;
  }

  SurfaceTransform transform{};
  VkSurfaceTransformFlagBitsKHR preTransform = caps.currentTransform;
  if (!describeSurfaceTransform(preTransform, transform)) {
    if ((caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) == 0) return false;
    preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
  }
  // preTransform=currentTransform promises pre-rotated pixels. The image must
  // use the natural extent, while projection uses the visible display extent.
  // Using landscape dimensions for both made the cube appear flattened.
  extent = transformSurfaceExtent(extent, transform);

  if ((caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) == 0 ||
      caps.minImageCount > kMaxSwapchainImages) {
    return false;
  }

  u32 desiredImageCount = caps.minImageCount + 1;
  if (caps.maxImageCount > 0) {
    desiredImageCount = std::min(desiredImageCount, caps.maxImageCount);
  }
  desiredImageCount = std::min(desiredImageCount, kMaxSwapchainImages);

  constexpr VkCompositeAlphaFlagBitsKHR compositeAlphaCandidates[] = {
      VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
      VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
      VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
      VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
  };
  VkCompositeAlphaFlagBitsKHR compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
  bool foundCompositeAlpha = false;
  for (VkCompositeAlphaFlagBitsKHR candidate : compositeAlphaCandidates) {
    if ((caps.supportedCompositeAlpha & candidate) != 0) {
      compositeAlpha = candidate;
      foundCompositeAlpha = true;
      break;
    }
  }
  if (!foundCompositeAlpha) return false;

  VkSwapchainKHR oldSwapchain = swapchain_;

  VkSwapchainCreateInfoKHR swapchainInfo{};
  swapchainInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
  swapchainInfo.surface = surface_;
  swapchainInfo.minImageCount = desiredImageCount;
  swapchainInfo.imageFormat = chosen.format;
  swapchainInfo.imageColorSpace = chosen.colorSpace;
  swapchainInfo.imageExtent = extent;
  swapchainInfo.imageArrayLayers = 1;
  const bool transferSourceSupported =
      (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
  swapchainInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
      (transferSourceSupported
           ? static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
           : VkImageUsageFlags{0});
  swapchainInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
  swapchainInfo.preTransform = preTransform;
  swapchainInfo.compositeAlpha = compositeAlpha;
  // FIFO é sempre suportado (vsync). Outro modo só entra se a surface o anunciar.
  VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
  if (preferredPresentMode_ != VK_PRESENT_MODE_FIFO_KHR) {
    u32 modeCount = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice_, surface_, &modeCount, nullptr);
    VkPresentModeKHR modes[16]{};
    modeCount = modeCount > 16 ? 16 : modeCount;
    if (vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice_, surface_, &modeCount, modes) >= 0) {
      for (u32 i = 0; i < modeCount; ++i)
        if (modes[i] == preferredPresentMode_) presentMode = preferredPresentMode_;
    }
  }
  swapchainInfo.presentMode = presentMode;
  swapchainInfo.clipped = VK_TRUE;
  swapchainInfo.oldSwapchain = oldSwapchain;

  VkSwapchainKHR newSwapchain = VK_NULL_HANDLE;
  const VkResult createResult = vkCreateSwapchainKHR(device_, &swapchainInfo, nullptr, &newSwapchain);

  if (createResult != VK_SUCCESS) {
    // A swapchain antiga NÃO é aposentada quando a criação falha e continua
    // sendo a única opção válida. Destruí-la aqui transformaria uma falha
    // recuperável de resize em perda total do renderer.
    return false;
  }

  u32 actualImageCount = 0;
  if (vkGetSwapchainImagesKHR(device_, newSwapchain, &actualImageCount, nullptr) != VK_SUCCESS ||
      actualImageCount == 0 || actualImageCount > kMaxSwapchainImages) {
    vkDestroySwapchainKHR(device_, newSwapchain, nullptr);
    // vkCreateSwapchainKHR teve sucesso: oldSwapchain foi aposentada e não
    // pode voltar a apresentar. Limpa os objetos antigos para que isReady()
    // exponha a perda em vez de permitir uso de handles inválidos.
    destroySwapchainObjects();
    return false;
  }

  VkImage newImages[kMaxSwapchainImages]{};
  VkImageView newImageViews[kMaxSwapchainImages]{};
  u32 queriedImageCount = actualImageCount;
  if (vkGetSwapchainImagesKHR(device_, newSwapchain, &queriedImageCount, newImages) != VK_SUCCESS ||
      queriedImageCount != actualImageCount) {
    vkDestroySwapchainKHR(device_, newSwapchain, nullptr);
    destroySwapchainObjects();
    return false;
  }

  for (u32 i = 0; i < actualImageCount; ++i) {
    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = newImages[i];
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = chosen.format;
    viewInfo.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                           VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.layerCount = 1;
    if (vkCreateImageView(device_, &viewInfo, nullptr, &newImageViews[i]) != VK_SUCCESS) {
      for (u32 created = 0; created < i; ++created) {
        vkDestroyImageView(device_, newImageViews[created], nullptr);
      }
      vkDestroySwapchainKHR(device_, newSwapchain, nullptr);
      destroySwapchainObjects();
      return false;
    }
  }

  // O caller precisa ter destruído framebuffers que referenciem as views
  // antigas antes de entrar em recreate(). Depois dessa troca, os objetos
  // antigos podem ser liberados e os novos publicados de forma atômica.
  destroySwapchainObjects();
  swapchain_ = newSwapchain;
  presentMode_ = presentMode;
  format_ = chosen.format;
  extent_ = extent;
  surfaceTransform_ = transform;
  imageCount_ = actualImageCount;
  transferSourceSupported_ = transferSourceSupported;
  for (u32 i = 0; i < imageCount_; ++i) {
    images_[i] = newImages[i];
    imageViews_[i] = newImageViews[i];
  }

  // Item 2.1.6 (achado via validation layer): um renderFinishedSemaphore_
  // por imagem, criado/recriado aqui porque imageCount_ só é conhecido
  // depois da troca acima — destrói e recria todos mesmo que a contagem não
  // tenha mudado (recreate() já passou por vkDeviceWaitIdle no topo desta
  // função, então nenhum comando pendente pode estar referenciando os
  // semáforos antigos neste ponto).
  for (u32 i = 0; i < kMaxSwapchainImages; ++i) {
    if (renderFinishedSemaphores_[i] != VK_NULL_HANDLE) {
      vkDestroySemaphore(device_, renderFinishedSemaphores_[i], nullptr);
      renderFinishedSemaphores_[i] = VK_NULL_HANDLE;
    }
  }
  VkSemaphoreCreateInfo renderFinishedSemInfo{};
  renderFinishedSemInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
  for (u32 i = 0; i < imageCount_; ++i) {
    if (vkCreateSemaphore(device_, &renderFinishedSemInfo, nullptr, &renderFinishedSemaphores_[i]) !=
        VK_SUCCESS) {
      return false;
    }
  }

  if (presentationScheduler_ != nullptr)
    presentationScheduler_->onSwapchainCreated(physicalDevice_, device_, swapchain_);

  return true;
}

SwapchainStatus VulkanSwapchain::acquireNextImage(u32 *outImageIndex) {
  if (outImageIndex == nullptr || !isReady() ||
      vkWaitForFences(device_, 1, &inFlightFence_, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
    return SwapchainStatus::FatalError;
  }

  u32 imageIndex = 0;
  const VkResult result = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX,
                                                imageAvailableSemaphore_, VK_NULL_HANDLE,
                                                &imageIndex);
  if (result == VK_ERROR_OUT_OF_DATE_KHR) return SwapchainStatus::OutOfDateMustRecreate;
  if (result == VK_ERROR_SURFACE_LOST_KHR) return SwapchainStatus::SurfaceLost;
  if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) return SwapchainStatus::FatalError;

  // Fence só é resetada depois de sabermos que vamos de fato submeter este
  // frame — resetar antes e depois falhar em acquire deixaria a fence
  // sinalizada errado (o próximo acquireNextImage não esperaria nada).
  if (vkResetFences(device_, 1, &inFlightFence_) != VK_SUCCESS) {
    return SwapchainStatus::FatalError;
  }

  *outImageIndex = imageIndex;
  return result == VK_SUBOPTIMAL_KHR ? SwapchainStatus::SuboptimalNeedsRecreate : SwapchainStatus::Ok;
}

SwapchainStatus VulkanSwapchain::present(u32 imageIndex) {
  if (imageIndex >= imageCount_) return SwapchainStatus::FatalError;
  lastPresentedImage_ = imageIndex;
  const VkSemaphore waitSemaphore = renderFinishedSemaphores_[imageIndex];
  VkPresentInfoKHR presentInfo{};
  presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
  presentInfo.waitSemaphoreCount = 1;
  presentInfo.pWaitSemaphores = &waitSemaphore;
  presentInfo.swapchainCount = 1;
  presentInfo.pSwapchains = &swapchain_;
  presentInfo.pImageIndices = &imageIndex;

  const VkResult result = presentationScheduler_ != nullptr
                              ? presentationScheduler_->queuePresent(graphicsQueue_, &presentInfo)
                              : vkQueuePresentKHR(graphicsQueue_, &presentInfo);
  if (result == VK_ERROR_OUT_OF_DATE_KHR) return SwapchainStatus::OutOfDateMustRecreate;
  if (result == VK_ERROR_SURFACE_LOST_KHR) return SwapchainStatus::SurfaceLost;
  if (result == VK_SUBOPTIMAL_KHR) return SwapchainStatus::SuboptimalNeedsRecreate;
  if (result != VK_SUCCESS) return SwapchainStatus::FatalError;
  return SwapchainStatus::Ok;
}

VulkanDevice::~VulkanDevice() {
  shutdown();
}

void VulkanDevice::shutdown() {
  // Ordem de destruição importa: device antes de instance. Nenhum comando
  // pendente deve existir aqui — é responsabilidade do caller ter esperado
  // (vkDeviceWaitIdle) antes de destruir o device.
  if (device_ != VK_NULL_HANDLE) {
    vkDeviceWaitIdle(device_);
    savePipelineCache();
    pipelineCache_.shutdown();
    memoryAllocator_.shutdown();
    if (presentationScheduler_ != nullptr)
      presentationScheduler_->onDeviceDestroyed(device_);
    vkDestroyDevice(device_, nullptr);
    device_ = VK_NULL_HANDLE;
    // O ponteiro pertence ao device destruido: mante-lo faria
    // drawIndirectCountSupported() mentir para quem reinicializa o RHI.
    cmdDrawIndexedIndirectCountFn_ = nullptr;
    cmdSetCullModeFn_ = nullptr;
  }
  if (instance_ != VK_NULL_HANDLE) {
#if AETHER_VULKAN_VALIDATION
    if (debugMessenger_ != VK_NULL_HANDLE && destroyDebugUtilsMessengerFn_ != nullptr) {
      destroyDebugUtilsMessengerFn_(instance_, debugMessenger_, nullptr);
    }
    debugMessenger_ = VK_NULL_HANDLE;
    setDebugUtilsObjectNameFn_ = nullptr;
    cmdBeginDebugUtilsLabelFn_ = nullptr;
    cmdEndDebugUtilsLabelFn_ = nullptr;
    destroyDebugUtilsMessengerFn_ = nullptr;
#endif
    vkDestroyInstance(instance_, nullptr);
    instance_ = VK_NULL_HANDLE;
  }
  physicalDevice_ = VK_NULL_HANDLE;
  graphicsQueueFamily_ = 0;
  graphicsQueue_ = VK_NULL_HANDLE;
  computeQueueFamily_ = UINT32_MAX;
  computeQueue_ = VK_NULL_HANDLE;
  computeLimits_ = {};
  bindlessTextureCapacity_ = 0;
  deviceFeatures_ = {};
  enabledPaths_ = {};
  deviceProfile_ = DeviceProfile::C;
  presentationScheduler_ = nullptr;
}

bool VulkanDevice::savePipelineCache() {
  if (pipelineCachePath_.empty() || device_ == VK_NULL_HANDLE) return false;
  const std::vector<u8> blob = pipelineCache_.driverData();
  if (blob.empty() || blob.size() <= pipelineCacheSavedBytes_) return blob.size() == pipelineCacheSavedBytes_;
  const std::vector<u8> file = wrapPipelineCacheBlob(pipelineCacheIdentity_, blob);
  const std::string temporary = pipelineCachePath_ + ".tmp";
  FILE *output = std::fopen(temporary.c_str(), "wb");
  if (output == nullptr) return false;
  const bool written = std::fwrite(file.data(), 1, file.size(), output) == file.size();
  const bool closed = std::fclose(output) == 0;
  if (!written || !closed) {
    std::remove(temporary.c_str());
    return false;
  }
#if defined(_WIN32)
  std::remove(pipelineCachePath_.c_str()); // rename do MSVCRT não substitui
#endif
  if (std::rename(temporary.c_str(), pipelineCachePath_.c_str()) != 0) {
    std::remove(temporary.c_str());
    return false;
  }
  pipelineCacheSavedBytes_ = blob.size();
  return true;
}

#if AETHER_VULKAN_VALIDATION
void VulkanDevice::setObjectName(VkObjectType type, u64 handle, const char *name) const {
  if (setDebugUtilsObjectNameFn_ == nullptr || handle == 0) return;
  VkDebugUtilsObjectNameInfoEXT info{};
  info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
  info.objectType = type;
  info.objectHandle = handle;
  info.pObjectName = name;
  setDebugUtilsObjectNameFn_(device_, &info);
}

void VulkanDevice::cmdBeginDebugLabel(VkCommandBuffer commandBuffer, const char *label, float r,
                                      float g, float b) const {
  if (cmdBeginDebugUtilsLabelFn_ == nullptr) return;
  VkDebugUtilsLabelEXT info{};
  info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
  info.pLabelName = label;
  info.color[0] = r;
  info.color[1] = g;
  info.color[2] = b;
  info.color[3] = 1.0f;
  cmdBeginDebugUtilsLabelFn_(commandBuffer, &info);
}

void VulkanDevice::cmdEndDebugLabel(VkCommandBuffer commandBuffer) const {
  if (cmdEndDebugUtilsLabelFn_ == nullptr) return;
  cmdEndDebugUtilsLabelFn_(commandBuffer);
}
#else
void VulkanDevice::setObjectName(VkObjectType, u64, const char *) const {}
void VulkanDevice::cmdBeginDebugLabel(VkCommandBuffer, const char *, float, float, float) const {}
void VulkanDevice::cmdEndDebugLabel(VkCommandBuffer) const {}
#endif

void VulkanDevice::cmdDrawIndexedIndirectCount(VkCommandBuffer commandBuffer, VkBuffer buffer,
                                               VkDeviceSize offset, VkBuffer countBuffer,
                                               VkDeviceSize countOffset, u32 maximumDrawCount,
                                               u32 stride) const {
  if (cmdDrawIndexedIndirectCountFn_ == nullptr) return;
  cmdDrawIndexedIndirectCountFn_(commandBuffer, buffer, offset, countBuffer, countOffset,
                                 maximumDrawCount, stride);
}

bool VulkanDevice::initialize(const char *appName) {
  if (!initializeInstance(appName, nullptr, 0)) return false;
  if (!initializeDevice(VK_NULL_HANDLE)) {
    shutdown();
    return false;
  }
  return true;
}

bool VulkanDevice::initializeInstance(const char *appName,
                                      const char *const *requiredExtensions,
                                      u32 requiredExtensionCount) {
  if (instance_ != VK_NULL_HANDLE || appName == nullptr ||
      (requiredExtensionCount > 0 && requiredExtensions == nullptr)) return false;

  u32 availableExtensionCount = 0;
  if (vkEnumerateInstanceExtensionProperties(nullptr, &availableExtensionCount, nullptr) != VK_SUCCESS) {
    return false;
  }
  // Vetor, não array fixo: loaders de desktop com camadas implícitas (overlays,
  // gravadores) passam facilmente de dezenas de extensões de instância.
  std::vector<VkExtensionProperties> available(availableExtensionCount);
  if (vkEnumerateInstanceExtensionProperties(nullptr, &availableExtensionCount, available.data()) != VK_SUCCESS) {
    return false;
  }
  for (u32 required = 0; required < requiredExtensionCount; ++required) {
    bool found = false;
    for (u32 candidate = 0; candidate < availableExtensionCount; ++candidate) {
      if (std::strcmp(requiredExtensions[required], available[candidate].extensionName) == 0) {
        found = true;
        break;
      }
    }
    if (!found) return false;
  }

  std::vector<const char *> enabledExtensions;
  if (requiredExtensionCount > 0) {
    if (requiredExtensions == nullptr) return false;
    enabledExtensions.assign(requiredExtensions, requiredExtensions + requiredExtensionCount);
  }
  std::vector<const char *> enabledLayers;

  // Item 2.1.4 (bindless): VK_KHR_get_physical_device_properties2 foi
  // promovida a core no Vulkan 1.1, mas "core" não significa "habilitada
  // automaticamente" — descoberto em hardware real (Xiaomi via validation
  // layer, item 2.1.6): sem pedir esta extensão de instância explicitamente,
  // vkGetInstanceProcAddr ainda resolve um ponteiro não-nulo para
  // vkGetPhysicalDeviceFeatures2KHR, mas a chamada silenciosamente devolve a
  // struct encadeada zerada em vez das sub-features reais do device — nunca
  // rejeitada pela validation layer (nenhuma VUID dispara), só incorreta.
  // Mesma disciplina de "consultar, nunca presumir" do resto do arquivo:
  // habilita só se realmente enumerada como disponível.
  bool physicalDeviceProperties2Available = false;
  for (u32 candidate = 0; candidate < availableExtensionCount; ++candidate) {
    if (std::strcmp(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
                    available[candidate].extensionName) == 0) {
      physicalDeviceProperties2Available = true;
      break;
    }
  }
  if (physicalDeviceProperties2Available) {
    enabledExtensions.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
  }

#if AETHER_VULKAN_VALIDATION
  // Item 2.1.6 do plano: só em build debug (!NDEBUG — CMAKE_BUILD_TYPE=Debug
  // via AGP, ver android/app/build.gradle.kts buildTypes.debug), e só se a
  // camada/extensão de fato existirem — nunca presumidas, mesma disciplina
  // de ASTC/descriptor_indexing em initializeDevice(). Sem
  // libVkLayer_khronos_validation.so empacotado no APK (ver
  // native/third_party/vulkan-validation-layers/) a camada simplesmente não
  // aparece na enumeração e o shell sobe normalmente sem ela.
  const bool wantValidation = validationRequested();
  bool debugUtilsExtensionAvailable = false;
  for (u32 candidate = 0; wantValidation && candidate < availableExtensionCount; ++candidate) {
    if (std::strcmp(VK_EXT_DEBUG_UTILS_EXTENSION_NAME, available[candidate].extensionName) == 0) {
      debugUtilsExtensionAvailable = true;
      break;
    }
  }

  bool validationLayerAvailable = false;
  if (wantValidation) {
    u32 availableLayerCount = 0;
    vkEnumerateInstanceLayerProperties(&availableLayerCount, nullptr);
    if (availableLayerCount > 0) {
      std::vector<VkLayerProperties> layers(availableLayerCount);
      vkEnumerateInstanceLayerProperties(&availableLayerCount, layers.data());
      for (const auto &layer : layers) {
        if (std::strcmp("VK_LAYER_KHRONOS_validation", layer.layerName) == 0) {
          validationLayerAvailable = true;
          break;
        }
      }
    }
  }

  if (debugUtilsExtensionAvailable) enabledExtensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
  if (validationLayerAvailable) enabledLayers.push_back("VK_LAYER_KHRONOS_validation");

  VkDebugUtilsMessengerCreateInfoEXT messengerInfo{};
  if (debugUtilsExtensionAvailable) {
    messengerInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    messengerInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                                    VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                                    VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT;
    messengerInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                                VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                                VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    messengerInfo.pfnUserCallback = debugUtilsCallback;
  }
#endif

  VkApplicationInfo appInfo{};
  appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  appInfo.pApplicationName = appName;
  appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
  appInfo.pEngineName = "Aether";
  appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
  // Vulkan 1.1 é o piso de hardware definido pelo plano. A instância pede a
  // maior versão que o loader conhece, até 1.3: pedir só 1.1 limitava a
  // versão efetiva do dispositivo a 1.1 mesmo num Adreno/desktop 1.3, e o
  // perfil de capacidade lia o apiVersion do dispositivo como se valesse.
  // Recursos acima de 1.1 continuam habilitados por consulta, nunca presumidos.
  instanceApiVersion_ = VK_API_VERSION_1_1;
  if (auto enumerateVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
          vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"))) {
    u32 loaderVersion = VK_API_VERSION_1_0;
    if (enumerateVersion(&loaderVersion) == VK_SUCCESS)
      instanceApiVersion_ = std::clamp(loaderVersion, VK_API_VERSION_1_1, VK_API_VERSION_1_3);
  }
  appInfo.apiVersion = instanceApiVersion_;

  VkInstanceCreateInfo instInfo{};
  instInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  instInfo.pApplicationInfo = &appInfo;
  instInfo.enabledExtensionCount = static_cast<u32>(enabledExtensions.size());
  instInfo.ppEnabledExtensionNames = enabledExtensions.empty() ? nullptr : enabledExtensions.data();
  instInfo.enabledLayerCount = static_cast<u32>(enabledLayers.size());
  instInfo.ppEnabledLayerNames = enabledLayers.empty() ? nullptr : enabledLayers.data();
#if AETHER_VULKAN_VALIDATION
  // Encadeado no pNext (não só criado depois de vkCreateInstance): captura
  // mensagens de validação emitidas durante a própria criação da instância,
  // que é quando a spec Vulkan é mais fácil de violar por acidente (structs
  // de criação mal preenchidas) — prática recomendada pelo próprio Khronos.
  if (debugUtilsExtensionAvailable) instInfo.pNext = &messengerInfo;
#endif

  if (vkCreateInstance(&instInfo, nullptr, &instance_) != VK_SUCCESS) {
    return false;
  }

#if AETHER_VULKAN_VALIDATION
  if (wantValidation) validationLog(ValidationLevel::Info,
      "[VulkanDiagnostics] validation=%s debug_utils=%s",
      validationLayerAvailable ? "enabled" : "disabled",
      debugUtilsExtensionAvailable ? "enabled" : "disabled");
#endif

#if AETHER_VULKAN_VALIDATION
  if (debugUtilsExtensionAvailable) {
    auto createMessenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance_, "vkCreateDebugUtilsMessengerEXT"));
    destroyDebugUtilsMessengerFn_ = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance_, "vkDestroyDebugUtilsMessengerEXT"));
    if (createMessenger != nullptr) {
      createMessenger(instance_, &messengerInfo, nullptr, &debugMessenger_);
    }
    setDebugUtilsObjectNameFn_ = reinterpret_cast<PFN_vkSetDebugUtilsObjectNameEXT>(
        vkGetInstanceProcAddr(instance_, "vkSetDebugUtilsObjectNameEXT"));
    cmdBeginDebugUtilsLabelFn_ = reinterpret_cast<PFN_vkCmdBeginDebugUtilsLabelEXT>(
        vkGetInstanceProcAddr(instance_, "vkCmdBeginDebugUtilsLabelEXT"));
    cmdEndDebugUtilsLabelFn_ = reinterpret_cast<PFN_vkCmdEndDebugUtilsLabelEXT>(
        vkGetInstanceProcAddr(instance_, "vkCmdEndDebugUtilsLabelEXT"));
  }
#endif

  return true;
}

bool VulkanDevice::initializeDevice(VkSurfaceKHR presentationSurface, bool allowBindless) {
  if (instance_ == VK_NULL_HANDLE || device_ != VK_NULL_HANDLE) return false;

  u32 physCount = 0;
  vkEnumeratePhysicalDevices(instance_, &physCount, nullptr);
  if (physCount == 0) {
    return false;
  }
  std::vector<VkPhysicalDevice> devices(physCount);
  vkEnumeratePhysicalDevices(instance_, &physCount, devices.data());
  devices.resize(physCount);
  struct Usable { VkPhysicalDevice device; u32 queueFamily; VkPhysicalDeviceProperties properties; };
  std::vector<Usable> usable;
  std::vector<PhysicalDeviceCandidate> candidates;
  for (u32 physicalIndex = 0; physicalIndex < physCount; ++physicalIndex) {
    u32 queueFamilyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(devices[physicalIndex], &queueFamilyCount, nullptr);
    std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(devices[physicalIndex], &queueFamilyCount, queueFamilies.data());
    for (u32 queueIndex = 0; queueIndex < queueFamilyCount; ++queueIndex) {
      if ((queueFamilies[queueIndex].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0) continue;
      VkBool32 supportsPresentation = VK_TRUE;
      if (presentationSurface != VK_NULL_HANDLE &&
          vkGetPhysicalDeviceSurfaceSupportKHR(devices[physicalIndex], queueIndex, presentationSurface,
                                               &supportsPresentation) != VK_SUCCESS)
        supportsPresentation = VK_FALSE;
      if (supportsPresentation != VK_TRUE) continue;
      Usable entry{devices[physicalIndex], queueIndex, {}};
      vkGetPhysicalDeviceProperties(entry.device, &entry.properties);
      usable.push_back(entry);
      break;
    }
  }
  for (usize i = 0; i < usable.size(); ++i) {
    VkPhysicalDeviceMemoryProperties memory{};
    vkGetPhysicalDeviceMemoryProperties(usable[i].device, &memory);
    u64 local = 0;
    for (u32 heap = 0; heap < memory.memoryHeapCount; ++heap)
      if (memory.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) local += memory.memoryHeaps[heap].size;
    PhysicalDeviceCandidate candidate{};
    candidate.index = static_cast<u32>(i);
    candidate.type = usable[i].properties.deviceType;
    candidate.apiVersion = usable[i].properties.apiVersion;
    candidate.deviceLocalBytes = local;
    candidate.name = usable[i].properties.deviceName;
    candidates.push_back(candidate);
  }
  const int chosen = choosePhysicalDevice(candidates, std::getenv("AE_VULKAN_DEVICE"));
  const bool found = chosen >= 0;
  if (found) {
    physicalDevice_ = usable[static_cast<usize>(chosen)].device;
    graphicsQueueFamily_ = usable[static_cast<usize>(chosen)].queueFamily;
#if AETHER_VULKAN_VALIDATION
    if (usable.size() > 1 && validationRequested())
      validationLog(ValidationLevel::Info, "[Device] %zu GPUs capazes; escolhida: %s", usable.size(),
                    usable[static_cast<usize>(chosen)].properties.deviceName);
#endif
  }
  if (!found) return false;

  // Prefer a compute-only queue when available, but keep a combined
  // graphics+compute family as the universal mobile fallback. A separate
  // family is a capability, never an assumption: Render Graph may schedule
  // async work only when this selection actually found one.
  u32 selectedQueueCount = 0;
  VkQueueFamilyProperties selectedQueues[16]{};
  vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &selectedQueueCount, nullptr);
  selectedQueueCount = std::min(selectedQueueCount, 16u);
  vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &selectedQueueCount, selectedQueues);
  if ((selectedQueues[graphicsQueueFamily_].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0)
    computeQueueFamily_ = graphicsQueueFamily_;
  for (u32 queueIndex = 0; queueIndex < selectedQueueCount; ++queueIndex) {
    const auto flags = selectedQueues[queueIndex].queueFlags;
    if ((flags & VK_QUEUE_COMPUTE_BIT) != 0 && (flags & VK_QUEUE_GRAPHICS_BIT) == 0) {
      computeQueueFamily_ = queueIndex;
      break;
    }
  }

  float priority = 1.0f;
  VkDeviceQueueCreateInfo queueInfos[2]{};
  queueInfos[0].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
  queueInfos[0].queueFamilyIndex = graphicsQueueFamily_;
  queueInfos[0].queueCount = 1;
  queueInfos[0].pQueuePriorities = &priority;
  u32 queueCreateCount = 1;
  if (computeQueueFamily_ != UINT32_MAX && computeQueueFamily_ != graphicsQueueFamily_) {
    queueInfos[1].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueInfos[1].queueFamilyIndex = computeQueueFamily_;
    queueInfos[1].queueCount = 1;
    queueInfos[1].pQueuePriorities = &priority;
    queueCreateCount = 2;
  }

  // ASTC é o formato de compressão de textura obrigatório no piso de hardware do plano
  // (RNF-11: "Vulkan 1.1 + ASTC + 6 GB RAM"), então habilitá-lo aqui não é uma feature opcional
  // condicional — todo aparelho-alvo já suporta. Consultada via GetPhysicalDeviceFeatures (não
  // presumida) porque uma feature não solicitada continua desligada mesmo se o hardware suportar,
  // e vkCreateDevice falha se pedirmos uma feature que o GetFeatures não confirmou disponível.
  VkPhysicalDeviceFeatures supportedFeatures{};
  vkGetPhysicalDeviceFeatures(physicalDevice_, &supportedFeatures);
  VkPhysicalDeviceFeatures enabledFeatures{};
  enabledFeatures.textureCompressionASTC_LDR = supportedFeatures.textureCompressionASTC_LDR;
  // BC7 (BPTC) é o formato comprimido das GPUs de desktop, que em geral não
  // amostram ASTC: sem a feature ligada o formato fica recusado mesmo com o
  // hardware pronto, e as texturas do Windows subiriam em RGBA8.
  enabledFeatures.textureCompressionBC = supportedFeatures.textureCompressionBC;
  // Core features still need explicit device enablement. Consumers use the
  // enabled capability exposed below instead of re-querying physical support.
  enabledFeatures.multiDrawIndirect = supportedFeatures.multiDrawIndirect;
  enabledFeatures.drawIndirectFirstInstance = supportedFeatures.drawIndirectFirstInstance;
  // R4 (T13): sem pedir a feature, o limite de anisotropia ficava sempre 1 e a
  // política de qualidade era reduzida "por capability" em qualquer aparelho.
  enabledFeatures.samplerAnisotropy = supportedFeatures.samplerAnisotropy;
  // G6-B: as máscaras R8 de reatividade/composição misturam com MAX enquanto a
  // cor usa o blend do material: anexos com blend diferente exigem esta feature.
  enabledFeatures.independentBlend = supportedFeatures.independentBlend;
  // G6-B: Arm ASR e AMD FSR 2 usam shaders com Int16 e imagens de storage em
  // formatos estendidos / escrita sem formato. Pedidas só quando existem; o
  // renderer lê o que ficou habilitado para decidir, nunca o suporte físico.
  enabledFeatures.shaderInt16 = supportedFeatures.shaderInt16;
  enabledFeatures.shaderStorageImageExtendedFormats = supportedFeatures.shaderStorageImageExtendedFormats;
  enabledFeatures.shaderStorageImageWriteWithoutFormat = supportedFeatures.shaderStorageImageWriteWithoutFormat;

  // Item 2.1.4 (bindless via descriptor_indexing): VK_EXT_descriptor_indexing é core no Vulkan
  // 1.2+, mas continua exigindo consulta explícita de suporte — extensão core não significa
  // feature automaticamente habilitada (mesma disciplina de ASTC acima). Checamos a extensão via
  // enumeração (não presumimos "é core, logo existe") porque o piso mínimo do plano é só Vulkan
  // 1.1 (RNF-11) — em 1.1/1.2 sem a extensão explícita, bindless simplesmente fica desligado e o
  // dispositivo cai para DeviceProfile::C (ver device_profile.cpp), não é um erro fatal.
  bool descriptorIndexingExtensionSupported = false;
  bool memoryBudgetExtensionSupported = false;
  bool drawIndirectCountExtensionSupported = false;
  bool extendedDynamicStateSupported = false;
  bool shaderFloat16ExtensionSupported = false;
  {
    u32 extensionCount = 0;
    vkEnumerateDeviceExtensionProperties(physicalDevice_, nullptr, &extensionCount, nullptr);
    if (extensionCount > 0) {
      std::vector<VkExtensionProperties> extensions(extensionCount);
      vkEnumerateDeviceExtensionProperties(physicalDevice_, nullptr, &extensionCount, extensions.data());
      for (const auto &ext : extensions) {
        if (std::strcmp(ext.extensionName, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME) == 0) {
          descriptorIndexingExtensionSupported = true;
        }
        if (std::strcmp(ext.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0)
          memoryBudgetExtensionSupported = true;
        // Mesma disciplina do descriptor_indexing acima: core em 1.2 não é o
        // mesmo que disponível aqui, e o piso do plano continua sendo 1.1.
        if (std::strcmp(ext.extensionName, VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME) == 0)
          drawIndirectCountExtensionSupported = true;
        if (std::strcmp(ext.extensionName, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME) == 0)
          extendedDynamicStateSupported = true;
        if (std::strcmp(ext.extensionName, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME) == 0)
          shaderFloat16ExtensionSupported = true;
      }
    }
  }

  VkPhysicalDeviceDescriptorIndexingFeatures descriptorIndexingFeatures{};
  descriptorIndexingFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES;
  if (descriptorIndexingExtensionSupported) {
    // vkGetPhysicalDeviceFeatures2 (core, sem sufixo) é legal de chamar em
    // tempo de execução — a instância pede apiVersion 1.1 acima — mas o stub
    // libvulkan.so vendorizado pelo NDK para minSdk 26 (RNF-11 admite 1.1)
    // não exporta esse símbolo estaticamente em toda revisão de NDK; a
    // variante KHR tem ABI idêntica e é sempre resolvível via
    // vkGetInstanceProcAddr, que é como o próprio Khronos loader trata
    // "extensão core promovida" — resolver em runtime em vez de linkar
    // estático evita depender de qual símbolo aquele stub específico expõe.
    auto getFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2KHR>(
        vkGetInstanceProcAddr(instance_, "vkGetPhysicalDeviceFeatures2KHR"));
    if (getFeatures2 == nullptr) {
      getFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2KHR>(
          vkGetInstanceProcAddr(instance_, "vkGetPhysicalDeviceFeatures2"));
    }
    if (getFeatures2 != nullptr) {
      VkPhysicalDeviceFeatures2 features2{};
      features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
      features2.pNext = &descriptorIndexingFeatures;
      getFeatures2(physicalDevice_, &features2);
    }
  }

  // As quatro sub-features mínimas que compõem "bindless" de verdade (plano §5.2: "shaders acessam
  // textures[materialIndex], sem descriptor set por objeto"): array runtime-sized no shader,
  // indexação não-uniforme (materialIndex varia por invocação, não é constante de compilação),
  // slots parcialmente vinculados (nem todo índice do array precisa ter uma textura real ainda —
  // ver bindless_registry.h, o padrão "dummy" documentado lá depende exatamente disso), e update
  // de binding de imagem/sampler após o bind (BindlessTextureRegistry usa
  // VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT num binding COMBINED_IMAGE_SAMPLER — sem esta
  // quarta sub-feature especificamente para tipos de imagem amostrada, vkCreateDescriptorSetLayout
  // viola VUID-...-descriptorBindingSampledImageUpdateAfterBind-03006, confirmado em hardware real
  // via validation layer, item 2.1.6 — a lista de "3 mínimas" estava incompleta).
  VkPhysicalDeviceDescriptorIndexingProperties indexingProperties{};
  indexingProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES;
  if (descriptorIndexingExtensionSupported) {
    auto getProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
        vkGetInstanceProcAddr(instance_, "vkGetPhysicalDeviceProperties2"));
    if (getProperties2 != nullptr) {
      VkPhysicalDeviceProperties2 properties{};
      properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
      properties.pNext = &indexingProperties;
      getProperties2(physicalDevice_, &properties);
    }
  }
  bindlessTextureCapacity_ = ae::rhi::bindlessTextureCapacity(
      descriptorIndexingExtensionSupported, descriptorIndexingFeatures, indexingProperties);
  const bool bindlessSupported = allowBindless && bindlessTextureCapacity_ > 0;
  if (!bindlessSupported) bindlessTextureCapacity_ = 0;
  auto enabledDescriptorIndexingFeatures = enabledBindlessTextureFeatures(bindlessSupported);

  // R4: culling por material. A extensão enumerada não basta: a feature
  // `extendedDynamicState` precisa ser confirmada e pedida explicitamente.
  VkPhysicalDeviceExtendedDynamicStateFeaturesEXT enabledDynamicState{};
  enabledDynamicState.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT;
  if (extendedDynamicStateSupported) {
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT supportedDynamicState{};
    supportedDynamicState.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT;
    auto getFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2KHR>(
        vkGetInstanceProcAddr(instance_, "vkGetPhysicalDeviceFeatures2KHR"));
    if (getFeatures2 == nullptr)
      getFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2KHR>(
          vkGetInstanceProcAddr(instance_, "vkGetPhysicalDeviceFeatures2"));
    if (getFeatures2 != nullptr) {
      VkPhysicalDeviceFeatures2 features2{};
      features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
      features2.pNext = &supportedDynamicState;
      getFeatures2(physicalDevice_, &features2);
    }
    extendedDynamicStateSupported = supportedDynamicState.extendedDynamicState == VK_TRUE;
    enabledDynamicState.extendedDynamicState = extendedDynamicStateSupported ? VK_TRUE : VK_FALSE;
  }

  // G6-B: shaderFloat16 só existe via VK_KHR_shader_float16_int8 no piso 1.1.
  // As bibliotecas escolhem permutações de 16 bits pelo suporte que ELAS
  // consultam; habilitar aqui é o que torna essa escolha válida.
  VkPhysicalDeviceShaderFloat16Int8Features enabledFloat16{};
  enabledFloat16.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES;
  if (shaderFloat16ExtensionSupported) {
    VkPhysicalDeviceShaderFloat16Int8Features supported{};
    supported.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES;
    auto getFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2KHR>(
        vkGetInstanceProcAddr(instance_, "vkGetPhysicalDeviceFeatures2KHR"));
    if (getFeatures2 == nullptr)
      getFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2KHR>(
          vkGetInstanceProcAddr(instance_, "vkGetPhysicalDeviceFeatures2"));
    if (getFeatures2 != nullptr) {
      VkPhysicalDeviceFeatures2 features2{};
      features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
      features2.pNext = &supported;
      getFeatures2(physicalDevice_, &features2);
    }
    shaderFloat16ExtensionSupported = supported.shaderFloat16 == VK_TRUE;
    enabledFloat16.shaderFloat16 = shaderFloat16ExtensionSupported ? VK_TRUE : VK_FALSE;
  }
  // Operações de subgrupo no compute: o passe de pirâmide de luminância das
  // duas bibliotecas usa GroupNonUniform e GroupNonUniformQuad.
  VkPhysicalDeviceSubgroupProperties subgroup{};
  subgroup.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
  if (auto getProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
          vkGetInstanceProcAddr(instance_, "vkGetPhysicalDeviceProperties2"))) {
    VkPhysicalDeviceProperties2 properties{};
    properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    properties.pNext = &subgroup;
    getProperties2(physicalDevice_, &properties);
  }

  VkDeviceCreateInfo deviceInfo{};
  deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  if (bindlessSupported && extendedDynamicStateSupported) enabledDescriptorIndexingFeatures.pNext = &enabledDynamicState;
  deviceInfo.pNext = bindlessSupported ? static_cast<const void *>(&enabledDescriptorIndexingFeatures)
                     : extendedDynamicStateSupported ? static_cast<const void *>(&enabledDynamicState)
                                                     : nullptr;
  if (shaderFloat16ExtensionSupported) {
    enabledFloat16.pNext = const_cast<void *>(deviceInfo.pNext);
    deviceInfo.pNext = &enabledFloat16;
  }
  deviceInfo.queueCreateInfoCount = queueCreateCount;
  deviceInfo.pQueueCreateInfos = queueInfos;
  deviceInfo.pEnabledFeatures = &enabledFeatures;

  std::vector<const char *> deviceExtensions;
  std::vector<std::string> schedulerExtensions;
  if (presentationSurface != VK_NULL_HANDLE) {
    deviceExtensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
  }
  if (bindlessSupported) {
    deviceExtensions.push_back(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
  }
  if (memoryBudgetExtensionSupported)
    deviceExtensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
  if (extendedDynamicStateSupported)
    deviceExtensions.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
  if (shaderFloat16ExtensionSupported)
    deviceExtensions.push_back(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME);
  // `multiDrawIndirect` é a feature que permite mais de um comando por chamada;
  // sem ela, um `maxDrawCount` vindo da GPU não teria como ser respeitado e a
  // extensão não serviria para nada. Pedir as duas juntas evita habilitar uma
  // extensão que o consumidor jamais poderia usar.
  if (drawIndirectCountExtensionSupported && enabledFeatures.multiDrawIndirect)
    deviceExtensions.push_back(VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME);
  else
    drawIndirectCountExtensionSupported = false;
  if (presentationScheduler_ != nullptr) {
    presentationScheduler_->requiredDeviceExtensions(physicalDevice_, schedulerExtensions);
    for (const auto &extension : schedulerExtensions) {
      const bool alreadyEnabled = std::any_of(
          deviceExtensions.begin(), deviceExtensions.end(), [&](const char *name) {
            return extension == name;
          });
      if (!alreadyEnabled) deviceExtensions.push_back(extension.c_str());
    }
  }
  if (!deviceExtensions.empty()) {
    deviceInfo.enabledExtensionCount = static_cast<u32>(deviceExtensions.size());
    deviceInfo.ppEnabledExtensionNames = deviceExtensions.data();
  }

  if (vkCreateDevice(physicalDevice_, &deviceInfo, nullptr, &device_) != VK_SUCCESS) {
    return false;
  }
  vkGetDeviceQueue(device_, graphicsQueueFamily_, 0, &graphicsQueue_);

  // O stub libvulkan.so do NDK exporta o símbolo core de 1.2 mesmo em aparelhos
  // 1.1, onde chamá-lo entraria num ponteiro nulo do ICD. Resolver o alias KHR
  // pelo device é o caminho que só devolve algo quando a extensão foi de fato
  // habilitada logo acima — a mesma escolha já feita para debug_utils.
  if (extendedDynamicStateSupported)
    cmdSetCullModeFn_ = reinterpret_cast<CmdSetCullModeFn>(vkGetDeviceProcAddr(device_, "vkCmdSetCullModeEXT"));
  if (drawIndirectCountExtensionSupported) {
    cmdDrawIndexedIndirectCountFn_ = reinterpret_cast<PFN_vkCmdDrawIndexedIndirectCountKHR>(
        vkGetDeviceProcAddr(device_, "vkCmdDrawIndexedIndirectCountKHR"));
  }

  if (!memoryAllocator_.initialize(instance_, physicalDevice_, device_,
                                   deriveMobileMemoryBudget(physicalDevice_),
                                   memoryBudgetExtensionSupported)) {
    vkDestroyDevice(device_, nullptr);
    device_ = VK_NULL_HANDLE;
    return false;
  }
  {
    VkPhysicalDeviceProperties identityProperties{};
    vkGetPhysicalDeviceProperties(physicalDevice_, &identityProperties);
    pipelineCacheIdentity_ = {};
    pipelineCacheIdentity_.vendorId = identityProperties.vendorID;
    pipelineCacheIdentity_.deviceId = identityProperties.deviceID;
    pipelineCacheIdentity_.driverVersion = identityProperties.driverVersion;
    std::memcpy(pipelineCacheIdentity_.cacheUuid, identityProperties.pipelineCacheUUID, VK_UUID_SIZE);
    apiVersion_ = std::min(instanceApiVersion_, identityProperties.apiVersion);
    std::vector<u8> file;
    if (!pipelineCachePath_.empty()) {
      if (FILE *input = std::fopen(pipelineCachePath_.c_str(), "rb")) {
        std::fseek(input, 0, SEEK_END);
        const long size = std::ftell(input);
        std::fseek(input, 0, SEEK_SET);
        if (size > 0 && size < (256l << 20)) {
          file.resize(static_cast<usize>(size));
          if (std::fread(file.data(), 1, file.size(), input) != file.size()) file.clear();
        }
        std::fclose(input);
      }
    }
    const auto seed = unwrapPipelineCacheBlob(pipelineCacheIdentity_, file);
    pipelineCache_.initialize(device_, seed);
    pipelineCacheLoadedBytes_ = static_cast<u32>(seed.size());
    pipelineCacheSavedBytes_ = seed.size();
  }

  // Preenche DeviceFeatures com os dados reais consultados acima e deriva perfil/caminhos
  // habilitados via a lógica pura já testada headless (device_profile.cpp) — não reimplementamos
  // a decisão aqui, só alimentamos com dados reais em vez dos valores à mão que os testes usam.
  VkPhysicalDeviceProperties deviceProperties{};
  vkGetPhysicalDeviceProperties(physicalDevice_, &deviceProperties);
  if (computeQueueFamily_ != UINT32_MAX)
    vkGetDeviceQueue(device_, computeQueueFamily_, 0, &computeQueue_);
  deviceFeatures_ = DeviceFeatures{};
  deviceFeatures_.vendorId = deviceProperties.vendorID;
  deviceFeatures_.deviceId = deviceProperties.deviceID;
  // Cópia limitada com o NUL garantido pelo zero do DeviceFeatures{}: strncpy
  // disparava -Wstringop-truncation no GCC (o nome pode ocupar 255 bytes).
  std::memcpy(deviceFeatures_.deviceName.data(), deviceProperties.deviceName,
              strnlen(deviceProperties.deviceName, deviceFeatures_.deviceName.size() - 1));
  deviceFeatures_.vulkan1_3 = apiVersion_ >= VK_API_VERSION_1_3;
  deviceFeatures_.descriptorIndexing = descriptorIndexingExtensionSupported;
  deviceFeatures_.bindlessNonUniformIndexing = bindlessSupported;
  deviceFeatures_.maxBoundDescriptorSets = deviceProperties.limits.maxBoundDescriptorSets;
  deviceFeatures_.computeShaders = computeQueue_ != VK_NULL_HANDLE;
  deviceFeatures_.dedicatedComputeQueue = computeQueueFamily_ != UINT32_MAX &&
                                          computeQueueFamily_ != graphicsQueueFamily_;
  deviceFeatures_.multiDrawIndirect = enabledFeatures.multiDrawIndirect == VK_TRUE;
  deviceFeatures_.independentBlend = enabledFeatures.independentBlend == VK_TRUE;
  deviceFeatures_.drawIndirectFirstInstance =
      enabledFeatures.drawIndirectFirstInstance == VK_TRUE;
  computeLimits_.supported = deviceFeatures_.computeShaders;
  computeLimits_.dedicatedQueue = deviceFeatures_.dedicatedComputeQueue;
  for (u32 axis = 0; axis < 3; ++axis) {
    computeLimits_.maximumWorkGroupCount[axis] = deviceProperties.limits.maxComputeWorkGroupCount[axis];
    computeLimits_.maximumWorkGroupSize[axis] = deviceProperties.limits.maxComputeWorkGroupSize[axis];
  }
  computeLimits_.maximumWorkGroupInvocations = deviceProperties.limits.maxComputeWorkGroupInvocations;
  computeLimits_.maximumPushConstantBytes = deviceProperties.limits.maxPushConstantsSize;
  maximumImage2DSize_ = deviceProperties.limits.maxImageDimension2D;
  maximumImageArrayLayers_ = deviceProperties.limits.maxImageArrayLayers;
  // samplerAnisotropy é uma feature opcional: sem ela o limite reportado não vale,
  // e pedir anisotropia > 1 seria uso inválido do sampler.
  maximumSamplerAnisotropy_ = enabledFeatures.samplerAnisotropy == VK_TRUE
                                  ? deviceProperties.limits.maxSamplerAnisotropy
                                  : 1.0f;
  deviceProfile_ = classifyDeviceProfile(deviceFeatures_);
  enabledPaths_ = derivePaths(deviceProfile_, deviceFeatures_);
  temporalUpscalerFeatures_ = {};
  temporalUpscalerFeatures_.shaderFloat16 = shaderFloat16ExtensionSupported;
  temporalUpscalerFeatures_.shaderInt16 = enabledFeatures.shaderInt16 == VK_TRUE;
  temporalUpscalerFeatures_.storageImageExtendedFormats =
      enabledFeatures.shaderStorageImageExtendedFormats == VK_TRUE;
  temporalUpscalerFeatures_.storageImageWriteWithoutFormat =
      enabledFeatures.shaderStorageImageWriteWithoutFormat == VK_TRUE;
  temporalUpscalerFeatures_.computeSubgroupBasic =
      (subgroup.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0 &&
      (subgroup.supportedOperations & VK_SUBGROUP_FEATURE_BASIC_BIT) != 0;
  temporalUpscalerFeatures_.computeSubgroupQuad =
      temporalUpscalerFeatures_.computeSubgroupBasic &&
      (subgroup.supportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT) != 0;
#if AETHER_VULKAN_VALIDATION
  if (validationRequested()) validationLog(ValidationLevel::Info,
      "[TemporalUpscaler] float16=%d int16=%d storage_ext=%d storage_write_noformat=%d subgroup_compute=%d quad=%d",
      temporalUpscalerFeatures_.shaderFloat16, temporalUpscalerFeatures_.shaderInt16,
      temporalUpscalerFeatures_.storageImageExtendedFormats,
      temporalUpscalerFeatures_.storageImageWriteWithoutFormat,
      temporalUpscalerFeatures_.computeSubgroupBasic, temporalUpscalerFeatures_.computeSubgroupQuad);
#endif

  return true;
}

} // namespace ae::rhi
