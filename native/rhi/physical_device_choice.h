#pragma once

#include "core/base.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <span>

namespace ae::rhi {

// Candidato a GPU já filtrado por "tem fila gráfica que apresenta na surface".
struct PhysicalDeviceCandidate {
  u32 index = 0;
  VkPhysicalDeviceType type = VK_PHYSICAL_DEVICE_TYPE_OTHER;
  u32 apiVersion = 0;
  u64 deviceLocalBytes = 0;
  const char *name = "";
};

// Pontuação de uma GPU. A primeira que aparecia na enumeração era escolhida:
// num notebook com GPU integrada e dedicada isso costuma ser a integrada, com
// uma fração da banda e da memória. Ordem: dedicada > integrada > virtual >
// CPU (lavapipe/SwiftShader); empate por versão da API e depois por memória
// local. Um celular tem uma GPU só e não muda de comportamento.
inline u64 physicalDeviceScore(const PhysicalDeviceCandidate &candidate) {
  u64 typeRank = 0;
  switch (candidate.type) {
  case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: typeRank = 4; break;
  case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: typeRank = 3; break;
  case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: typeRank = 2; break;
  case VK_PHYSICAL_DEVICE_TYPE_CPU: typeRank = 1; break;
  default: typeRank = 0; break;
  }
  const u64 version = (VK_API_VERSION_MAJOR(candidate.apiVersion) << 4) | VK_API_VERSION_MINOR(candidate.apiVersion);
  const u64 memoryGiB = std::min<u64>(candidate.deviceLocalBytes >> 30, 0xffffu);
  return (typeRank << 40) | (version << 24) | memoryGiB;
}

// `override`: índice da enumeração ("1") ou trecho do nome ("NVIDIA"), vindo
// de AE_VULKAN_DEVICE. Devolve a posição em `candidates`, ou -1 se vazio.
inline int choosePhysicalDevice(std::span<const PhysicalDeviceCandidate> candidates, const char *override) {
  if (candidates.empty()) return -1;
  if (override != nullptr && override[0] != '\0') {
    char *end = nullptr;
    const unsigned long wanted = std::strtoul(override, &end, 10);
    const bool numeric = end != override && *end == '\0';
    for (usize i = 0; i < candidates.size(); ++i) {
      if (numeric ? candidates[i].index == wanted : std::strstr(candidates[i].name, override) != nullptr)
        return static_cast<int>(i);
    }
  }
  int best = 0;
  for (usize i = 1; i < candidates.size(); ++i)
    if (physicalDeviceScore(candidates[i]) > physicalDeviceScore(candidates[static_cast<usize>(best)]))
      best = static_cast<int>(i);
  return best;
}

} // namespace ae::rhi
