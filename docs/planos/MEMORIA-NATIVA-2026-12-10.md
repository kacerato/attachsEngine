# Memória na Astra: Rust ou C++ profissionalizado? — estudo e aplicação, 2026-12-10

Pergunta do proprietário: vale aplicar Rust para usar melhor a memória (inclusive a compartilhada) ou profissionalizar o uso atual? "Uma memória quebrada pode derrubar de 60 FPS para 5." Pedido: estudar, apresentar e aplicar.

Este documento separa três coisas:

- **medido**: números desta sessão, host Linux, Release com LTO;
- **implementado**: código no branch;
- **pendente**: o que precisa de aparelho ou de uma rodada que não coube aqui.

## 1. Resposta curta

**Não migrar para Rust agora.** O problema de FPS por memória na Astra não é de *segurança* de memória, que é o que Rust resolve. É de **padrão de uso**: alocar e liberar em todo quadro. Rust aloca exatamente igual (`Vec`, `Box`, `Arc`). Um sistema Rust que reconstrói uma lista por quadro tem o mesmo custo que o C++ de hoje.

O que resolve é disciplina com ferramenta: medir, ter orçamento, ter padrões prontos e testes que travam regressão. Isso foi aplicado nesta entrega. Na primeira medição, o quadro de Play com um personagem animado caiu de **99 para 5 alocações**, e a extração da cena real de **14 alocações / 788 KiB para 0**.

O valor real de Rust fica para um ponto específico, ver §6.

## 2. Como a memória derruba FPS

| Mecanismo | Sintoma | Na Astra hoje |
|---|---|---|
| **Churn de heap por quadro**: aloca/libera N objetos todo quadro | CPU gasta no alocador, contenção entre threads (job system), latência variável | **Existia no nativo.** Medido: §3 |
| **Blocos grandes por quadro** (>128 KiB) | glibc e Scudo (Android) usam `mmap`/`munmap`: page fault em cada página, zerada pelo kernel, todo quadro; aparece como **engasgo**, não como média | **Existia.** 788 KiB por quadro só na extração da cena do Play |
| **Fragmentação** | A memória "livre" não serve para pedidos grandes; o processo cresce; no Android o LMK mata o app ou o sistema apara caches | Consequência dos dois acima; some quando o regime não aloca |
| **Pausa do GC (C#)** | Picos de vários ms | Já tratado: regra "zero GC no quadro", `AllocationTracker` e 18 testes `Assert.NoAlloc` |
| **Memória de GPU acima do orçamento** | Driver expulsa e recarrega recursos; quedas para poucos FPS | Já tratado: VMA, orçamento por classe (`MemoryBudgetTracker`), `VK_EXT_memory_budget`, profundidade *memoryless* em GPU de tile |
| **Recriar recursos de GPU em evento** (troca de resolução, swapchain) | Um quadro de 50–200 ms | DRS **não** recria: medido 0 alocações por quadro com a resolução variando 1088→640 (os anexos são reservados no máximo) |
| **Layout de dados** (ponteiros espalhados, cache miss) | Custo constante alto | Fora do escopo desta rodada |

Conclusão da varredura: a parte de GPU e a de C# já eram profissionais. **O buraco estava no nativo**, que tinha:

- um alocador de arena (`core/allocators.h`) que **nenhum arquivo incluía**;
- nenhuma medição de heap por quadro;
- nenhum teste equivalente ao `Assert.NoAlloc`.

Nesse meio tempo, o nativo virou a maior parte da engine: ~247 mil linhas em `native/` contra ~39 mil em `managed/`. O "~85% C#" do `CONVENCOES.md` estava desatualizado.

## 3. Diagnóstico medido

Instrumento novo: `platform/heap_counter.cpp` substitui `operator new`/`delete` globais. Conta por processo e por thread e agrupa por pilha de chamada (Linux). Ligado ao `astra_desktop` (`--heap-trace N`) e ao runner de testes nativos (`AE_HEAP_TRACE=1`).

| Caminho por quadro | Antes | Depois |
|---|---|---|
| `drawFrame` do renderer (dirt_road, 1029 desenhos, câmera orbitando, DRS ligada) | **0** alocações | 0 (já limpo) |
| `EditorMapScene::extract`: publicação da cena no Play, mapa real dirt_road | **14 alocações, 788 KiB** | **0** |
| Quadro de Play completo, Fox andando (24 ossos) + luzes, volumes e sondas: a sequência do `android_main` | **99 alocações, 8,3 KiB** | **3 alocações, 0,2 KiB** |

De onde vinham as 99 alocações do quadro de Play:

| Origem | Aloc./quadro | Causa | Correção |
|---|---|---|---|
| 12 sistemas (partículas, luzes, sondas, GUI, hora do dia, clima, VFX, root motion, input, volumes…) | 72 | Cada um lista a cena num `std::vector` local novo, crescendo por dobra | `ScratchVector<ObjectId>` |
| `extractPlayMap` | ~15 | Um `SceneGraph` vazio construído **todo quadro** só para perguntar se havia troca de cena | `hasSceneRequest()` + `std::optional`: constrói só quando há pedido |
| Paleta do skin por corpo | ~5 | `make_shared` novo + buffers de trabalho + `computeSkinPalette` movendo um vetor novo | Pool reciclado por `use_count()==1` e cópia na capacidade existente |
| `lodObjectStates` | 6 + 1 nó por objeto de LOD | Lista + `unordered_map` + `unordered_set` refeitos todo quadro | Vetor ordenado por (objeto, ordem) com a mesma regra de mescla |
| Animator | 3 (restam ~2) | `unordered_set` de camadas ativas; `LayerPose` novo por camada; `std::function` com captura de 32 B (o buffer interno da libc++ é 24 B) | Vetor ordenado; `LayerPose` reciclado; captura de 1 ponteiro |
| `ScenePaths` | 1–2 | `std::function` recursiva + `std::map` de estados | Lambda recursiva com `self` + lista ordenada emprestada |

O custo por alocação é pequeno no desktop, onde a extração levou 0,36 ms antes e 0,38 ms depois (ruído). **O ganho não aparece em média de CPU no host.** Aparece em três coisas:

- ausência de page faults e fragmentação;
- contenção zero no alocador entre threads;
- escala: as 72 alocações da listagem crescem com o tamanho da cena, as do LOD com o número de objetos de LOD, e as da paleta com o número de personagens.

A redução no POCO ainda precisa de medição (§7).

## 4. Rust × C++ profissionalizado

| Critério | Rust | C++ com a disciplina aplicada |
|---|---|---|
| Elimina alocação por quadro | Não: `Vec`/`Box`/`Arc` alocam igual; precisaria das mesmas arenas (`bumpalo`) e pools | Sim, com `ScratchVector`, saída reaproveitada, pools e testes |
| Uso depois de liberar, corrida de dados | **Sim, em tempo de compilação**: é o ponto forte | Detectado em teste com ASan/UBSan (`-DAETHER_SANITIZE=address,undefined`, novo) e TSan; não é garantia estática |
| Custo de migração | 247 mil linhas nativas; renderer de 16,8 mil linhas; FFI com C#, VMA, Jolt, imgui, basisu, draco, ufbx (C/C++); integrar cargo ao CMake/NDK/LLVM-MinGW | Incremental, arquivo por arquivo, já entregue em parte |
| Risco | Reescrever o que funciona e foi validado no aparelho; dois idiomas na fronteira | Baixo: mudanças locais, com teste antes/depois |
| Memória compartilhada entre threads | `Arc`/`Send`/`Sync` impedem a corrida, mas não o custo de contagem atômica nem a alocação | `shared_ptr<const>` + pool por `use_count()`, como as paletas desta entrega |

A "memória compartilhada" que existe hoje na engine são os buffers de pose (`shared_ptr<const std::vector<float>>`) entre a publicação da cena e o renderer. O custo dela era a **alocação por quadro**, não a falta de segurança. Isso foi resolvido com reciclagem sem mudar o contrato (o consumidor continua recebendo dado imutável).

## 5. O que foi aplicado (implementado)

1. **Instrumento**: `native/platform/heap_counter.{h,cpp}` com contadores por processo e por thread e rastreio por pilha.
   - No `astra_desktop`: `--heap-trace N` e os campos `heap_allocations_per_frame` e `heap_bytes_per_frame` no JSON.
   - Nos testes nativos: `AE_HEAP_TRACE=1`.
2. **Padrões prontos**:
   - `core/scratch_vector.h` (`ScratchVector<T>`): vetor emprestado de um pool por thread; seguro com aninhamento; equivalente ao `ArrayPool` do C#.
   - Saída por parâmetro reaproveitado.
   - Pool de buffers compartilhados por `use_count()==1`.
3. **Correções no caminho do quadro**, todas na tabela do §3.
4. **Testes de regressão** (o `Assert.NoAlloc` do nativo):
   - `frame_memory_play_extract_of_the_real_map_does_not_allocate_in_steady_state`: exige 0;
   - `frame_memory_play_frame_with_a_walking_skinned_character`: orçamento no valor medido; só pode baixar.
5. **Segurança de memória**: opção `-DAETHER_SANITIZE=address,undefined` no CMake, para testes nativos e `astra_desktop`.
6. **Regra escrita**: `docs/CONVENCOES.md` §2–3 com a proporção real de linguagens e a regra "zero alocação de heap no caminho de quadro (nativo)", com os padrões e as ferramentas.

## 6. Onde Rust faria sentido depois

Num módulo **novo e isolado**, que lê **dados não confiáveis** e roda fora do quadro: os importadores (FBX via ufbx, YAML/prefab da Unity, glTF). Lá o risco real é corrupção de memória com um arquivo malformado, que é exatamente o que Rust elimina, e a fronteira é estreita (bytes de entrada → pacote `.aemap`).

Antes de qualquer decisão, rodar os importadores com `AETHER_SANITIZE=address,undefined` e fuzzing. Se aparecerem defeitos recorrentes, esse é o candidato, com custo e ganho medidos.

## 7. Pendente

- **POCO F7**: ligar `heap_counter.cpp` ao `libaether_android` e registrar alocações por quadro no logcat. Depois comparar o p99 do tempo de quadro em Play antes e depois, na mesma cena e com o mesmo coletor G0. Sem isso não há promessa de FPS.
- **Rodada ASan/UBSan completa** dos testes nativos. Leva um build inteiro (~1,5 h nesta máquina); a opção está pronta.
- Ampliar os testes de orçamento para o quadro do editor (UI) e para cenas com muitos personagens, LOD e caminhos.
- Considerar um alocador global (mimalloc) **só** se, depois do regime zero, a medição no aparelho mostrar custo nas alocações restantes de eventos (carga, instanciação).

## Referências

- Unity 6000.0, [Garbage collection best practices](https://docs.unity3d.com/6000.0/Documentation/Manual/performance-garbage-collection-best-practices.html): reutilizar coleções em vez de alocar por quadro.
- Unity 6000.0, Collections [`Allocator.Temp`](https://docs.unity3d.com/Packages/com.unity.collections@2.5/manual/allocation.html): alocador de vida de um quadro, o conceito por trás do `ScratchVector`.
- Godot 4.5, [`core/templates/paged_allocator.h`](https://github.com/godotengine/godot/blob/4.5-stable/core/templates/paged_allocator.h) e [`local_vector.h`](https://github.com/godotengine/godot/blob/4.5-stable/core/templates/local_vector.h): pools e vetores com capacidade retida no núcleo da engine.
- Godot 4.5, [Optimization: CPU](https://docs.godotengine.org/en/4.5/tutorials/performance/cpu_optimization.html).
- LLVM, [AddressSanitizer](https://clang.llvm.org/docs/AddressSanitizer.html).

Os links não foram reabertos nesta sessão; conferir na publicação.
