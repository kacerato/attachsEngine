// Contador de heap do processo: substitui operator new/delete globais para
// medir alocações por quadro no código nativo (o equivalente C++ do
// AllocationTracker do lado C#). Só entra nos executáveis que compilam
// platform/heap_counter.cpp; o resto da engine não paga nada.
//
// Regra que mede: regime estável do quadro = zero alocação de heap
// (docs/CONVENCOES.md §3, estendida ao nativo em 12/2026).
#pragma once

#include "core/base.h"

namespace ae::platform::heap {

struct Counters {
  u64 allocations = 0;
  u64 frees = 0;
  u64 bytes = 0; // bytes pedidos em alocações (não líquido)
};

// Totais do processo desde o início (todas as threads).
Counters snapshot();
// Só a thread atual: medição sem ruído de threads de fundo (job system).
Counters threadSnapshot();

// Rastreio por pilha (Linux/glibc): cada alocação feita com o rastreio ligado
// é agrupada pela pilha de chamada. Custa caro; só para diagnóstico.
bool traceSupported();
void setTracing(bool enabled);
// Imprime os `top` locais que mais alocaram enquanto o rastreio estava ligado,
// com endereços relativos ao binário (para addr2line/llvm-symbolizer) e nomes
// quando o símbolo é exportado.
void printTopSites(unsigned top, u64 frames);

} // namespace ae::platform::heap
