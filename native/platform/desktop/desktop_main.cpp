// astra_desktop — o renderer da Astra (render/) rodando nativamente no
// Windows (janela Win32) e, para bancada e testes, no Linux sem tela
// (VK_EXT_headless_surface, inclusive no lavapipe).
//
// É o mesmo InstancedRenderer do APK: nada aqui reimplementa passes. O shell
// cria instância, surface, device e swapchain, resolve a política de
// renderização com os limites do aparelho e mede cada quadro.
//
//   astra_desktop --assets <pasta> [--scene dirt_road|ocean|empty]
//                 [--width 1600 --height 720] [--headless]
//                 [--present fifo|mailbox|immediate] [--target-hz 120]
//                 [--preset auto|c|b|a|s] [--scale 0.75] [--drs on|off]
//                 [--frames 600 --warmup 120] [--report saida.json]
//
// <pasta> tem o layout de android/app/src/main/assets (dirt_road/, ocean/,
// ui/); tools/assemble-desktop-assets.py monta essa pasta a partir de samples/.

#include "platform/asset_source.h"
#include "platform/desktop/desktop_window.h"
#include "platform/heap_counter.h"
#include "platform/log.h"
#include "platform/managed_functions.h"
#include "render/instanced_renderer.h"
#include "render/texture_asset_loader.h"
#include "renderer/rendering_policy.h"
#include "rhi/device.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace {

using namespace ae;
constexpr const char *LogTag = "Astra.Desktop";

// Sem C# nesta bancada: o renderer segue pelos caminhos do mapa cozido e da
// cena vazia, que não chamam pontos de entrada gerenciados.
class NoManagedFunctions final : public platform::ManagedFunctions {
public:
  bool isReady() const override { return false; }
  void *getManagedFunctionPointer(const char *, const char *) override { return nullptr; }
};

struct Options {
  std::string assets = "assets";
  std::string scene = "dirt_road";
  u32 width = 1600, height = 720;
  bool headless = false;
  VkPresentModeKHR present = VK_PRESENT_MODE_MAILBOX_KHR;
  u32 targetHz = 120;
  renderer::QualityPreset preset = renderer::QualityPreset::Auto;
  float scale = 0.0f; // 0 = o do preset
  int drs = -1;       // -1 = o do preset, 0 desligada, 1 ligada
  u32 frames = 0;     // 0 = até fechar a janela
  u32 warmup = 120;
  std::string report;
  std::string screenshot; // PPM do último quadro apresentado
  int shadowD16 = -1;     // -1 = padrão do renderer
  bool gameplayCamera = false; // câmera do jogador no centro do mapa
  bool hasCamera = false;  // --camera x,y,z,yaw,pitch: pose fixa para A/B
  platform::FreeCameraState camera{};
  bool orbit = false; // câmera gira devagar: evita medir só uma pose parada
  // --pipeline-cache arquivo|off. Padrão: pasta de cache do usuário.
  std::string pipelineCache = "auto";
  // --texture-bc7 on|off|sem-cache|pasta: em GPU sem ASTC, usa o `-bc7.aetex` do
  // pacote ou codifica em BC7 o mestre ASTC (ou a reserva RGBA8), com cache em
  // disco (padrão: pasta de cache do usuário/textures; sem-cache: só memória).
  std::string textureBc7 = "on";
  u32 heapTrace = 0;  // --heap-trace N: top N locais que alocam no drawFrame
};

bool parseOptions(int argc, char **argv, Options &options) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto value = [&](const char *name) -> const char * {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "%s precisa de um valor\n", name);
        std::exit(2);
      }
      return argv[++i];
    };
    if (arg == "--assets") options.assets = value("--assets");
    else if (arg == "--scene") options.scene = value("--scene");
    else if (arg == "--width") options.width = static_cast<u32>(std::atoi(value("--width")));
    else if (arg == "--height") options.height = static_cast<u32>(std::atoi(value("--height")));
    else if (arg == "--headless") options.headless = true;
    else if (arg == "--present") {
      const std::string mode = value("--present");
      if (mode == "fifo") options.present = VK_PRESENT_MODE_FIFO_KHR;
      else if (mode == "mailbox") options.present = VK_PRESENT_MODE_MAILBOX_KHR;
      else if (mode == "immediate") options.present = VK_PRESENT_MODE_IMMEDIATE_KHR;
      else return false;
    } else if (arg == "--target-hz") options.targetHz = static_cast<u32>(std::atoi(value("--target-hz")));
    else if (arg == "--preset") options.preset = renderer::parseQualityPreset(value("--preset"));
    else if (arg == "--scale") options.scale = static_cast<float>(std::atof(value("--scale")));
    else if (arg == "--drs") options.drs = std::strcmp(value("--drs"), "on") == 0 ? 1 : 0;
    else if (arg == "--frames") options.frames = static_cast<u32>(std::atoi(value("--frames")));
    else if (arg == "--warmup") options.warmup = static_cast<u32>(std::atoi(value("--warmup")));
    else if (arg == "--report") options.report = value("--report");
    else if (arg == "--orbit") options.orbit = true;
    else if (arg == "--pipeline-cache") options.pipelineCache = value("--pipeline-cache");
    else if (arg == "--texture-bc7") options.textureBc7 = value("--texture-bc7");
    else if (arg == "--heap-trace") options.heapTrace = static_cast<u32>(std::atoi(value("--heap-trace")));
    else if (arg == "--screenshot") options.screenshot = value("--screenshot");
    else if (arg == "--gameplay-camera") options.gameplayCamera = true;
    else if (arg == "--camera") {
      float v[5]{};
      if (std::sscanf(value("--camera"), "%f,%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3], &v[4]) != 5) return false;
      options.camera.position[0] = v[0];
      options.camera.position[1] = v[1];
      options.camera.position[2] = v[2];
      options.camera.yaw = v[3];
      options.camera.pitch = v[4];
      options.hasCamera = true;
    } else if (arg == "--shadow-d16") options.shadowD16 = std::strcmp(value("--shadow-d16"), "on") == 0 ? 1 : 0;
    else if (arg == "--help" || arg == "-h") return false;
    else {
      std::fprintf(stderr, "opção desconhecida: %s\n", arg.c_str());
      return false;
    }
  }
#if !defined(_WIN32)
  options.headless = true; // no Linux só há o backend sem tela
#endif
  if (options.headless && options.frames == 0) options.frames = 600;
  return options.width > 0 && options.height > 0 && options.targetHz > 0;
}

const char *presentModeName(VkPresentModeKHR mode) {
  switch (mode) {
  case VK_PRESENT_MODE_IMMEDIATE_KHR: return "immediate";
  case VK_PRESENT_MODE_MAILBOX_KHR: return "mailbox";
  case VK_PRESENT_MODE_FIFO_KHR: return "fifo";
  case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "fifo_relaxed";
  default: return "other";
  }
}

struct Series {
  std::vector<double> values;
  void add(double value) { values.push_back(value); }
  double mean() const {
    if (values.empty()) return 0.0;
    double sum = 0.0;
    for (double v : values) sum += v;
    return sum / static_cast<double>(values.size());
  }
  double percentile(double p) const {
    if (values.empty()) return 0.0;
    std::vector<double> sorted = values;
    std::sort(sorted.begin(), sorted.end());
    const double rank = p * static_cast<double>(sorted.size() - 1);
    const auto low = static_cast<usize>(std::floor(rank));
    const auto high = std::min(low + 1, sorted.size() - 1);
    const double t = rank - static_cast<double>(low);
    return sorted[low] * (1.0 - t) + sorted[high] * t;
  }
};


// Pasta de cache por usuário: %LOCALAPPDATA%\\Astra no Windows, $XDG_CACHE_HOME
// ou ~/.cache/astra no Linux. Falhar em criá-la só desliga a persistência.
// Pasta de cache do usuário: %LOCALAPPDATA%\Astra ou $XDG_CACHE_HOME/astra.
std::filesystem::path userCacheDirectory() {
  std::filesystem::path base;
#if defined(_WIN32)
  if (const char *local = std::getenv("LOCALAPPDATA")) base = std::filesystem::path(local) / "Astra";
#else
  if (const char *xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) base = std::filesystem::path(xdg) / "astra";
  else if (const char *home = std::getenv("HOME")) base = std::filesystem::path(home) / ".cache" / "astra";
#endif
  if (base.empty()) return {};
  std::error_code error;
  std::filesystem::create_directories(base, error);
  if (error) return {};
  return base;
}

std::string resolvePipelineCachePath(const std::string &option) {
  if (option == "off" || option.empty()) return {};
  if (option != "auto") return option;
  const auto base = userCacheDirectory();
  return base.empty() ? std::string() : (base / "pipeline.cache").string();
}

render::TextureTranscodeOptions resolveTextureTranscode(const std::string &option) {
  render::TextureTranscodeOptions transcode;
  transcode.bc7 = option != "off";
  if (!transcode.bc7) return transcode;
  if (option == "sem-cache") return transcode;
  if (option != "on") transcode.cacheDirectory = option;
  else if (const auto base = userCacheDirectory(); !base.empty()) transcode.cacheDirectory = (base / "textures").string();
  return transcode;
}

class DesktopShell final {
public:
  explicit DesktopShell(const Options &options) : options_(options), assets_(options.assets) {}
  ~DesktopShell() { shutdown(); }

  bool initialize() {
    const auto backend = options_.headless ? platform::desktop::WindowBackend::Headless
                                           : platform::desktop::WindowBackend::Win32;
    if (!window_.create(backend, options_.width, options_.height, "Astra")) return false;
    const auto extensions = window_.instanceExtensions();
    if (!device_.initializeInstance("Astra Desktop", extensions.data(),
                                    static_cast<u32>(extensions.size()))) {
      platform::logPrint(platform::LogLevel::Error, LogTag, "Falha ao criar a instância Vulkan.");
      return false;
    }
    surface_ = window_.createSurface(device_.instance());
    device_.setPipelineCachePath(resolvePipelineCachePath(options_.pipelineCache));
    render::setTextureTranscodeOptions(resolveTextureTranscode(options_.textureBc7));
    if (surface_ == VK_NULL_HANDLE || !device_.initializeDevice(surface_, true)) {
      platform::logPrint(platform::LogLevel::Error, LogTag, "Nenhuma GPU apresenta nesta surface.");
      return false;
    }
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(device_.physicalDevice(), &properties);
    gpuName_ = properties.deviceName;
    platform::logPrint(platform::LogLevel::Info, LogTag, "GPU: %s (driver %u, perfil %u)",
                       properties.deviceName, properties.driverVersion,
                       static_cast<unsigned>(device_.deviceProfile()));
    swapchain_.setPreferredPresentMode(options_.present);
    if (!swapchain_.initialize(device_.handle(), device_.physicalDevice(), surface_,
                               device_.graphicsQueueFamily(), window_.width(), window_.height())) {
      platform::logPrint(platform::LogLevel::Error, LogTag, "Falha ao criar a swapchain.");
      return false;
    }
    platform::logPrint(platform::LogLevel::Info, LogTag, "Swapchain %ux%u, %u imagens, present=%s.",
                       swapchain_.width(), swapchain_.height(), swapchain_.imageCount(),
                       presentModeName(swapchain_.presentMode()));
    resolvePolicy();
    return buildRenderer();
  }

  void resolvePolicy() {
    renderer::RenderingCapabilities capabilities{};
    capabilities.profile = device_.deviceProfile();
    capabilities.qualityRecommendation = rhi::recommendDeviceQuality(device_.deviceFeatures());
    capabilities.maximumImage2DSize = device_.maximumImage2DSize();
    capabilities.maximumImageArrayLayers = device_.maximumImageArrayLayers();
    capabilities.supportsDepthSampling = true;
    capabilities.maximumSamplerAnisotropy = device_.maximumSamplerAnisotropy();
    capabilities.displayHz = static_cast<float>(options_.targetHz);
    render::InstancedRenderer::probeTemporalUpscalers(device_, capabilities.armAsr, capabilities.fsr2);
    renderer::ProjectRenderingSettings settings{};
    settings.preset = options_.preset;
    settings.maximumRenderHz = options_.targetHz;
    if (options_.scale > 0.0f) settings.resolutionScale = options_.scale;
    if (options_.drs >= 0)
      settings.dynamicResolution = options_.drs ? renderer::FeatureOverride::Enabled
                                                : renderer::FeatureOverride::Disabled;
    policy_ = renderer::resolveRenderingPolicy(settings, capabilities, renderer::ThermalPressure::None);
    platform::logPrint(platform::LogLevel::Info, LogTag,
                       "Política: perfil=%u escala=%.2f drs=%d alvo=%u Hz.",
                       static_cast<unsigned>(policy_.effectiveProfile),
                       static_cast<double>(policy_.resolutionScale),
                       policy_.dynamicResolution.enabled ? 1 : 0, options_.targetHz);
  }

  bool buildRenderer() {
    renderer_.shutdown();
    renderer_.setRenderingPolicy(policy_);
    renderer_.setFrameProfilingEnabled(true);
    if (options_.shadowD16 >= 0) renderer_.setShadowDepth16Enabled(options_.shadowD16 != 0);
    const bool empty = options_.scene == "empty";
    const bool mapScene = !empty;
    if (!renderer_.initialize(device_, swapchain_, managed_, empty ? 1u : 256u, false, &assets_,
                              false, nullptr, mapScene, mapScene ? options_.scene.c_str() : "dirt_road",
                              empty)) {
      platform::logPrint(platform::LogLevel::Error, LogTag,
                         "O renderer não inicializou (cena=%s, assets=%s).", options_.scene.c_str(),
                         options_.assets.c_str());
      return false;
    }
    if (!cameraReady_) {
      camera_ = options_.hasCamera ? options_.camera
                : options_.gameplayCamera ? renderer_.defaultGameplayCamera() : renderer_.defaultCamera();
      platform::logPrint(platform::LogLevel::Info, LogTag, "Câmera: %.2f,%.2f,%.2f yaw=%.3f pitch=%.3f",
                         static_cast<double>(camera_.position[0]), static_cast<double>(camera_.position[1]),
                         static_cast<double>(camera_.position[2]), static_cast<double>(camera_.yaw),
                         static_cast<double>(camera_.pitch));
      cameraReady_ = true;
    }
    return true;
  }

  bool recreateSwapchain() {
    vkDeviceWaitIdle(device_.handle());
    // Framebuffers morrem antes das image views antigas (mesma ordem do Android).
    renderer_.shutdown();
    if (!swapchain_.recreate(window_.width(), window_.height())) return false;
    return buildRenderer();
  }

  void updateCamera(float dt) {
    const auto input = window_.takeInput();
    if (input.quitRequested) quit_ = true;
    if (options_.orbit) camera_.yaw += 0.25f * dt;
    if (input.lookActive) {
      camera_.yaw -= input.lookDeltaX * 0.004f;
      camera_.pitch = std::clamp(camera_.pitch - input.lookDeltaY * 0.004f, -1.5f, 1.5f);
    }
    const float speed = (input.fast ? 40.0f : 8.0f) * dt;
    const float forward[3] = {-std::sin(camera_.yaw) * std::cos(camera_.pitch), std::sin(camera_.pitch),
                              -std::cos(camera_.yaw) * std::cos(camera_.pitch)};
    const float right[3] = {std::cos(camera_.yaw), 0.0f, -std::sin(camera_.yaw)};
    const float f = (input.forward ? 1.0f : 0.0f) - (input.back ? 1.0f : 0.0f);
    const float r = (input.right ? 1.0f : 0.0f) - (input.left ? 1.0f : 0.0f);
    const float u = (input.up ? 1.0f : 0.0f) - (input.down ? 1.0f : 0.0f);
    for (int i = 0; i < 3; ++i) camera_.position[i] += (forward[i] * f + right[i] * r) * speed;
    camera_.position[1] += u * speed;
  }

  int run() {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    auto previous = start;
    u32 frame = 0;
    double titleClock = 0.0;
    while (!quit_ && window_.pump()) {
      if (window_.minimized()) continue;
      if (window_.takeResized() && !recreateSwapchain()) return 1;
      const auto now = Clock::now();
      const double intervalMs = std::chrono::duration<double, std::milli>(now - previous).count();
      previous = now;
      const float time = std::chrono::duration<float>(now - start).count();
      updateCamera(static_cast<float>(intervalMs / 1000.0));
      const bool measured = frame + 1 > options_.warmup;
      if (options_.heapTrace != 0) platform::heap::setTracing(measured);
      const auto heapBefore = platform::heap::snapshot();
      const auto cpuStart = Clock::now();
      const rhi::SwapchainStatus status = renderer_.drawFrame(time, camera_);
      const double cpuMs = std::chrono::duration<double, std::milli>(Clock::now() - cpuStart).count();
      const auto heapAfter = platform::heap::snapshot();
      if (options_.heapTrace != 0) platform::heap::setTracing(false);
      if (status == rhi::SwapchainStatus::OutOfDateMustRecreate ||
          status == rhi::SwapchainStatus::SurfaceLost) {
        if (!recreateSwapchain()) return 1;
        continue;
      }
      ++frame;
      if (frame > options_.warmup) {
        const auto &timings = renderer_.lastFrameTimings();
        interval_.add(intervalMs);
        cpu_.add(cpuMs);
        heapAllocs_.add(static_cast<double>(heapAfter.allocations - heapBefore.allocations));
        heapBytes_.add(static_cast<double>(heapAfter.bytes - heapBefore.bytes));
        if (timings.gpuFrameMs > 0.0) gpu_.add(timings.gpuFrameMs);
        for (u32 pass = 0; pass < GpuPassClassCount; ++pass) passSum_[pass] += timings.gpuPassMs[pass];
        ++passSamples_;
      }
      titleClock += intervalMs;
      if (titleClock > 500.0 && !options_.headless) {
        titleClock = 0.0;
        char title[160];
        std::snprintf(title, sizeof(title), "Astra — %.2f ms (%.0f FPS) | GPU %.2f ms | %ux%u %s",
                      intervalMs, 1000.0 / std::max(intervalMs, 0.001),
                      renderer_.lastFrameTimings().gpuFrameMs, swapchain_.width(), swapchain_.height(),
                      presentModeName(swapchain_.presentMode()));
        window_.setTitle(title);
      }
      if (options_.frames != 0 && frame >= options_.frames + options_.warmup) break;
    }
    vkDeviceWaitIdle(device_.handle());
    printSummary();
    if (options_.heapTrace != 0) platform::heap::printTopSites(options_.heapTrace, heapAllocs_.values.size());
    if (!options_.screenshot.empty() && !captureLastImage(options_.screenshot)) return 1;
    return writeReport() ? 0 : 1;
  }

  // Copia a última imagem apresentada para um PPM. Só para verificação: espera
  // a GPU ociosa e cria recursos temporários, nunca no meio do quadro.
  bool captureLastImage(const std::string &path) {
    if (!swapchain_.supportsTransferSource()) {
      platform::logPrint(platform::LogLevel::Error, LogTag, "A swapchain não aceita cópia (sem TRANSFER_SRC).");
      return false;
    }
    VkDevice device = device_.handle();
    const u32 width = swapchain_.width(), height = swapchain_.height();
    const VkDeviceSize bytes = VkDeviceSize{width} * height * 4;
    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = bytes;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    if (vkCreateBuffer(device, &bufferInfo, nullptr, &buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device, buffer, &requirements);
    VkPhysicalDeviceMemoryProperties memory{};
    vkGetPhysicalDeviceMemoryProperties(device_.physicalDevice(), &memory);
    u32 type = ~0u;
    const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (u32 i = 0; i < memory.memoryTypeCount; ++i)
      if ((requirements.memoryTypeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & wanted) == wanted) {
        type = i;
        break;
      }
    VkMemoryAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = type;
    VkDeviceMemory deviceMemory = VK_NULL_HANDLE;
    if (type == ~0u || vkAllocateMemory(device, &allocation, nullptr, &deviceMemory) != VK_SUCCESS) {
      vkDestroyBuffer(device, buffer, nullptr);
      return false;
    }
    vkBindBufferMemory(device, buffer, deviceMemory, 0);
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = device_.graphicsQueueFamily();
    VkCommandPool pool = VK_NULL_HANDLE;
    vkCreateCommandPool(device, &poolInfo, nullptr, &pool);
    VkCommandBufferAllocateInfo commandInfo{};
    commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    commandInfo.commandPool = pool;
    commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commandInfo.commandBufferCount = 1;
    VkCommandBuffer command = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(device, &commandInfo, &command);
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(command, &begin);
    VkImage image = swapchain_.image(swapchain_.lastPresentedImage());
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &barrier);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {width, height, 1};
    vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &barrier);
    vkEndCommandBuffer(command);
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &command;
    vkQueueSubmit(device_.graphicsQueue(), 1, &submit, VK_NULL_HANDLE);
    vkQueueWaitIdle(device_.graphicsQueue());
    bool written = false;
    void *mapped = nullptr;
    if (vkMapMemory(device, deviceMemory, 0, bytes, 0, &mapped) == VK_SUCCESS) {
      const VkFormat format = swapchain_.imageFormat();
      const bool bgra = format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB;
      if (std::FILE *file = std::fopen(path.c_str(), "wb")) {
        std::fprintf(file, "P6\n%u %u\n255\n", width, height);
        const auto *pixels = static_cast<const u8 *>(mapped);
        std::vector<u8> row(usize{width} * 3);
        for (u32 y = 0; y < height; ++y) {
          for (u32 x = 0; x < width; ++x) {
            const u8 *p = pixels + (usize{y} * width + x) * 4;
            row[x * 3 + 0] = bgra ? p[2] : p[0];
            row[x * 3 + 1] = p[1];
            row[x * 3 + 2] = bgra ? p[0] : p[2];
          }
          std::fwrite(row.data(), 1, row.size(), file);
        }
        std::fclose(file);
        written = true;
      }
      vkUnmapMemory(device, deviceMemory);
    }
    vkDestroyCommandPool(device, pool, nullptr);
    vkFreeMemory(device, deviceMemory, nullptr);
    vkDestroyBuffer(device, buffer, nullptr);
    if (written) platform::logPrint(platform::LogLevel::Info, LogTag, "Captura: %s", path.c_str());
    return written;
  }

  void printSummary() const {
    std::printf("quadros=%zu intervalo media=%.3f p50=%.3f p95=%.3f p99=%.3f ms (%.1f FPS)\n",
                interval_.values.size(), interval_.mean(), interval_.percentile(0.5),
                interval_.percentile(0.95), interval_.percentile(0.99),
                interval_.mean() > 0 ? 1000.0 / interval_.mean() : 0.0);
    std::printf("cpu drawFrame media=%.3f p95=%.3f ms | gpu media=%.3f p95=%.3f ms\n", cpu_.mean(),
                cpu_.percentile(0.95), gpu_.mean(), gpu_.percentile(0.95));
    std::printf("heap no drawFrame: media=%.1f max=%.0f alocacoes/quadro, %.0f B/quadro\n", heapAllocs_.mean(),
                heapAllocs_.percentile(1.0), heapBytes_.mean());
    std::printf("heap do processo: %llu alocacoes no total\n",
                static_cast<unsigned long long>(platform::heap::snapshot().allocations));
    for (u32 pass = 0; pass < GpuPassClassCount; ++pass) {
      const double mean = passSamples_ ? passSum_[pass] / passSamples_ : 0.0;
      if (mean > 0.0005) std::printf("  %-16s %.3f ms\n", GpuPassClassLabels[pass], mean);
    }
  }

  bool writeReport() const {
    if (options_.report.empty()) return true;
    std::FILE *file = std::fopen(options_.report.c_str(), "wb");
    if (file == nullptr) return false;
    std::fprintf(file, "{\n  \"schema\": 1,\n  \"gpu\": \"%s\",\n  \"scene\": \"%s\",\n", gpuName_.c_str(),
                 options_.scene.c_str());
    std::fprintf(file, "  \"swapchain\": [%u, %u],\n  \"present\": \"%s\",\n", swapchain_.width(),
                 swapchain_.height(), presentModeName(swapchain_.presentMode()));
    std::fprintf(file, "  \"render\": [%u, %u],\n", renderer_.currentRenderWidth(), renderer_.currentRenderHeight());
    std::fprintf(file, "  \"target_hz\": %u,\n  \"profile\": %u,\n  \"resolution_scale\": %.4f,\n",
                 options_.targetHz, static_cast<unsigned>(policy_.effectiveProfile),
                 static_cast<double>(policy_.resolutionScale));
    std::fprintf(file, "  \"shadow_depth\": \"%s\",\n",
                 renderer_.shadowDepthFormat() == VK_FORMAT_D16_UNORM ? "D16" : "D32");
    std::fprintf(file, "  \"skin_dispatch_last_frame\": %u,\n  \"skin_skipped_last_frame\": %u,\n",
                 renderer_.profileSkinnedDraws(), renderer_.profileSkinnedDrawsSkipped());
    std::fprintf(file, "  \"frames\": %zu,\n", interval_.values.size());
    const auto series = [&](const char *name, const Series &s, bool comma) {
      std::fprintf(file, "  \"%s\": {\"mean\": %.4f, \"p50\": %.4f, \"p95\": %.4f, \"p99\": %.4f}%s\n", name,
                   s.mean(), s.percentile(0.5), s.percentile(0.95), s.percentile(0.99), comma ? "," : "");
    };
    series("interval_ms", interval_, true);
    series("cpu_draw_frame_ms", cpu_, true);
    series("gpu_frame_ms", gpu_, true);
    series("heap_allocations_per_frame", heapAllocs_, true);
    series("heap_bytes_per_frame", heapBytes_, true);
    std::fprintf(file, "  \"gpu_pass_mean_ms\": {");
    for (u32 pass = 0; pass < GpuPassClassCount; ++pass)
      std::fprintf(file, "%s\"%s\": %.4f", pass ? ", " : "", GpuPassClassMetricNames[pass],
                   passSamples_ ? passSum_[pass] / passSamples_ : 0.0);
    std::fprintf(file, "}\n}\n");
    std::fclose(file);
    return true;
  }

  void shutdown() {
    if (device_.handle() != VK_NULL_HANDLE) vkDeviceWaitIdle(device_.handle());
    renderer_.shutdown();
    swapchain_.shutdown();
    if (surface_ != VK_NULL_HANDLE) {
      vkDestroySurfaceKHR(device_.instance(), surface_, nullptr);
      surface_ = VK_NULL_HANDLE;
    }
    device_.shutdown();
    window_.destroy();
  }

private:
  Options options_;
  platform::DirectoryAssetSource assets_;
  NoManagedFunctions managed_;
  platform::desktop::DesktopWindow window_;
  rhi::VulkanDevice device_;
  VkSurfaceKHR surface_ = VK_NULL_HANDLE;
  rhi::VulkanSwapchain swapchain_;
  render::InstancedRenderer renderer_;
  renderer::ResolvedRenderingPolicy policy_{};
  platform::FreeCameraState camera_{};
  bool cameraReady_ = false;
  bool quit_ = false;
  std::string gpuName_;
  Series interval_, cpu_, gpu_, heapAllocs_, heapBytes_;
  double passSum_[GpuPassClassCount]{};
  u32 passSamples_ = 0;
};

} // namespace

int main(int argc, char **argv) {
  Options options;
  if (!parseOptions(argc, argv, options)) {
    std::fprintf(stderr,
                 "uso: astra_desktop --assets <pasta> [--scene dirt_road|ocean|empty] [--width N --height N]\n"
                 "       [--headless] [--present fifo|mailbox|immediate] [--target-hz 120]\n"
                 "       [--preset auto|c|b|a|s] [--scale F] [--drs on|off] [--frames N --warmup N]\n"
                 "       [--orbit] [--report arquivo.json] [--screenshot quadro.ppm] [--shadow-d16 on|off]\n"
                 "       [--heap-trace N] [--pipeline-cache arquivo|off] [--texture-bc7 on|off|sem-cache|pasta]\n"
                 "variáveis: AE_VULKAN_VALIDATION=1 (camada Khronos), AE_VULKAN_DEVICE=índice|nome (GPU)\n");
    return 2;
  }
  DesktopShell shell(options);
  if (!shell.initialize()) return 1;
  return shell.run();
}
