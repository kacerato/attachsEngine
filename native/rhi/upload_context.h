#pragma once

#include "rhi/memory_allocator.h"

namespace ae::rhi {

// Contexto de upload usado na criação/importação de recursos, nunca
// no caminho de frame. O contrato já centraliza staging e transições; a versão
// assíncrona futura poderá conservar a mesma API de recursos e trocar apenas a
// política de submissão/fences.
// Single-thread: o caller serializa acesso à fila gráfica e mantém device/
// allocator vivos. Somente imagens novas, ainda não usadas por outro comando;
// termina em SHADER_READ_ONLY_OPTIMAL para leitura no fragment shader.
class VulkanUploadContext final {
public:
  VulkanUploadContext() = default;
  ~VulkanUploadContext();

  VulkanUploadContext(const VulkanUploadContext &) = delete;
  VulkanUploadContext &operator=(const VulkanUploadContext &) = delete;

  bool initialize(VkDevice device, u32 queueFamilyIndex);
  void shutdown();

  // Lote: entre beginBatch() e endBatch() as operações abaixo só gravam
  // comandos num command buffer aberto e escrevem num staging persistente; a
  // submissão e a única espera acontecem em endBatch(). Publicar N malhas e
  // texturas custa uma ida à fila em vez de N (cada uma com cerca e espera).
  // A ordem de submissão na mesma fila + as barreiras gravadas garantem que
  // um quadro submetido depois enxerga os dados. Fora de lote, cada chamada
  // continua síncrona como antes. Se o staging encher no meio do lote, o lote
  // é descarregado (submit + espera) e continua num staging maior.
  bool beginBatch();
  bool endBatch();
  // Falha no meio do lote: o dono vai destruir recursos que os comandos
  // gravados citam. Descarta sem submeter.
  void abortBatch();
  bool batching() const noexcept { return batchOpen_; }
  // Estatísticas do contexto desde initialize(): quantas submissões e quantos
  // bytes passaram pelo staging (o teste de lote compara as duas formas).
  u32 submissions() const noexcept { return submissions_; }
  u64 stagedBytes() const noexcept { return stagedBytes_; }

  // Primeira operação tipada de upload: uma camada/mip, linhas compactas e
  // quatro canais de 8 bits. O nome estreito evita prometer suporte implícito
  // a formatos comprimidos, mips ou depth antes de esses contratos existirem.
  bool uploadRgba8ToSampledImage(VulkanMemoryAllocator &allocator, const void *sourceBytes,
                                 u64 sourceSizeBytes, VulkanImage &destination);
  bool uploadSampledMipChain(VulkanMemoryAllocator &allocator, const void *sourceBytes,
                            u64 sourceSizeBytes, VulkanImage &destination);
  // Static geometry upload. Destination is device-local and already created
  // with TRANSFER_DST plus its final usage.
  bool uploadBuffer(VulkanMemoryAllocator &allocator, const void *sourceBytes,
                    u64 sourceSizeBytes, VulkanBuffer &destination,
                    VkPipelineStageFlags destinationStage,
                    VkAccessFlags destinationAccess);
  // Nascimento definido: um alvo de render que também é amostrado sai de
  // UNDEFINED para `finalLayout` já limpo (cor zero / profundidade 1). Sem
  // isso, o quadro em que a passada que o escreve não roda lê memória
  // indefinida — o Adreno tolera, drivers de desktop devolvem lixo.
  // Exige TRANSFER_DST no uso da imagem; sem ele só faz a transição.
  bool initializeImage(VulkanImage &image, VkImageLayout finalLayout,
                       VkPipelineStageFlags destinationStage, VkAccessFlags destinationAccess);

private:
  bool ensureRecording();
  bool submitAndWait();
  // Reserva `bytes` no staging persistente (alinhado a 16). Pode descarregar
  // o lote atual para reaproveitar o espaço ou crescer o buffer.
  u8 *reserveStaging(VulkanMemoryAllocator &allocator, u64 bytes, u64 &offset);
  bool finishOperation();

  VkDevice device_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;
  VkCommandPool commandPool_ = VK_NULL_HANDLE;
  VkCommandBuffer commandBuffer_ = VK_NULL_HANDLE;
  VkFence fence_ = VK_NULL_HANDLE;
  VulkanBuffer staging_{};
  VulkanMemoryAllocator *stagingOwner_ = nullptr;
  u64 stagingCursor_ = 0;
  bool recording_ = false;
  bool batchOpen_ = false;
  u32 submissions_ = 0;
  u64 stagedBytes_ = 0;
};

} // namespace ae::rhi
