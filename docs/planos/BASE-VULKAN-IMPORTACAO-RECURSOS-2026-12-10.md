# Base Vulkan, importação e porta única dos recursos — 10/12/2026

Pedido: estudar a fundo Vulkan, alocação de memória e render; deixar uma base
universal e sólida para os testes no Windows e no POCO; consolidar a importação
de recursos para abrir e renderizar mais rápido; e ligar as interfaces de manejo
de recursos, hoje separadas, de preferência num lugar só.

Este documento separa **conceito**, **implementado**, **testado no host
(Linux + lavapipe)** e **pendente de aparelho**. Nada aqui foi medido em GPU real
ou no POCO.

---

## 1. Estudo — o que a auditoria encontrou

### Vulkan e render
| Achado | Gravidade | Situação |
|---|---|---|
| Binding 26 (`sampler2DArray` do atlas de lightmaps) recebia vista 2D (`VUID-…-viewType-07752`) | erro de especificação; driver pode ler lixo | **corrigido** |
| Atlas de sombra (D16 2048²) e alvo de resolução das nuvens (RGBA16F) amostrados em `UNDEFINED` no 1º quadro (`InvalidImageLayout`) | erro; conteúdo indefinido em GPUs reais | **corrigido** |
| Sets de face das sondas sem binding 27 escrito (`VUID-vkCmdDraw-None-08114`) | erro; acesso a descritor inválido | **corrigido** |
| `apiVersion` fixa; primeira GPU da lista; sem escolha no PC com integrada + dedicada | risco no Windows | **corrigido** |
| Sem `VkPipelineCache` persistente: todo início recompila os pipelines | custo de abertura (centenas de ms a segundos em driver real) | **corrigido** |
| Um `vkQueueSubmit` + `vkQueueWaitIdle` por buffer/imagem enviada | custo de abertura e de troca de mapa | **corrigido (lote)** |
| Validação só no Android debug | sem rede de segurança no PC | **corrigido (opt-in)** |
| 1 quadro em voo; `vkDeviceWaitIdle` dentro de `drawFrame` (troca de HDRI), sondas, água, prévia da câmera | gargalo de CPU/GPU | **pendente** — medir CPU do `drawFrame` no POCO antes |
| Swapchain `Suboptimal/OutOfDate` reconstrói o renderer inteiro | engasgo ao girar a tela | **pendente** |
| Texturas só ASTC (sem BC7/ETC2) | **lacuna no Windows**: desktop sem ASTC cai na reserva RGBA8 de 512 px | **BC7 implementado** — ver `BC7-DESKTOP-2026-12-10.md`; ETC2 pendente |
| Camadas mortas: `rhi/render_graph_vulkan`, caches de pipeline por chave, `TriangleRenderer` | dívida | anotado |

### Importação
* Dois caminhos paralelos: o cozinheiro Python (`.aemap/.aetex`) e o importador
  C++ (`importGlb` → `.astra/cache/imports/<sha256>.aic`).
* Ao reabrir o projeto, **cada fonte era lida inteira e passada pelo SHA-256**
  só para achar a chave do derivado, mesmo quando nada mudou.
* `commitModelImport` calculava `Sha256::hex(bytes)` **cinco vezes** sobre os
  mesmos bytes.
* O laço de reabertura era código do Android (`android_main.cpp`), sequencial e
  sem teste.

### Interface de manejo de recursos
* Abrir um recurso tinha seis portas com regras próprias: linha de Arquivos,
  Busca global, Biblioteca, seletores ("editar céu"), janela focada (toque longo)
  e conversão de material Unity.
* Seis sinalizadores de importação independentes (`model/folder/environment/
  texture/wave/libraryImportRequested`) levantados por botões espalhados.
* Cada Inspector de recurso (material, HDRI, perfil, material físico, textura)
  tinha cabeçalho próprio, sem caminho de volta nem ligação com Arquivos ou
  Biblioteca.

---

## 2. Referências (AGENTS.md: origem de cada capacidade)

| Capacidade | Referência |
|---|---|
| Validação Khronos e validação de sincronização | Vulkan SDK 1.3.275 — Khronos Validation Layer: https://vulkan.lunarg.com/doc/sdk/1.3.275.0/linux/khronos_validation_layer.html |
| Cache de pipeline persistente | Vulkan 1.3 `VkPipelineCache` / `vkGetPipelineCacheData` (cabeçalho `VkPipelineCacheHeaderVersionOne`): https://registry.khronos.org/vulkan/specs/1.3-extensions/man/html/vkGetPipelineCacheData.html · Godot 4.3 `rendering/rendering_device/pipeline_cache/enable`: https://docs.godotengine.org/en/4.3/classes/class_projectsettings.html#class-projectsettings-property-rendering-rendering-device-pipeline-cache-enable |
| Escolha de GPU por índice/nome | Godot 4.3 linha de comando `--gpu-index`: https://docs.godotengine.org/en/4.3/tutorials/editor/command_line_tutorial.html |
| Carimbo de fonte (tamanho + data) antes do hash | Godot 4.3 Import process (`.import` com `source_md5` e data de modificação): https://docs.godotengine.org/en/4.3/tutorials/assets_pipeline/import_process.html · Unity 6000.0 Asset Database (artefatos por fonte, reimportação só quando a fonte muda): https://docs.unity3d.com/6000.0/Documentation/Manual/AssetDatabase.html |
| Trilha de recursos editados (Voltar) | Godot 4.3 Inspector dock — histórico de objetos editados: https://docs.godotengine.org/en/4.3/tutorials/editor/inspector_dock.html |
| Revelar o recurso no projeto | Unity 6000.0 `EditorGUIUtility.PingObject`: https://docs.unity3d.com/6000.0/Documentation/ScriptReference/EditorGUIUtility.PingObject.html |
| Importação por uma entrada | Unity 6000.0 `Assets > Import New Asset…` / `AssetDatabase.ImportAsset`: https://docs.unity3d.com/6000.0/Documentation/ScriptReference/AssetDatabase.ImportAsset.html |

As referências justificam a capacidade; a classe, a hierarquia e o visual são
da Astra.

---

## 3. Implementado

### 3.1 Vulkan / memória / render (`native/rhi`, `native/render`)
* **Validação portátil**: `AE_VULKAN_VALIDATION=1` liga a camada Khronos no
  desktop (sempre ligada no Android debug). Mensagens via logcat ou stderr.
* **Versão da API**: instância por `vkEnumerateInstanceVersion` (limitada a
  1.1–1.3); versão efetiva = mínimo entre instância e dispositivo;
  `vulkan1_3` só quando suportado.
* **Escolha de GPU** (`rhi/physical_device_choice.h`): dedicada > integrada >
  virtual > CPU, depois versão da API, depois memória local. `AE_VULKAN_DEVICE`
  escolhe por índice ou trecho do nome.
* **Cache de pipeline persistente** (`rhi/pipeline_cache_file.cpp`): envelope
  próprio `AEPC` com versão, tamanho, FNV-1a 64 e identidade da GPU
  (vendor/device/driverVersion/UUID). Também confere o cabeçalho do driver.
  Gravação atômica (tmp + rename) só quando o blob cresce, após o renderer
  ficar pronto e no desligamento. Os **23** `vkCreate*Pipelines` do renderer
  agora usam o cache.
  * Desktop: `--pipeline-cache arquivo|off`; padrão `%LOCALAPPDATA%\Astra\pipeline.cache`
    ou `$XDG_CACHE_HOME/astra/pipeline.cache`.
  * Android: `internalDataPath/pipeline.cache`.
* **Upload em lote** (`rhi/upload_context`): `beginBatch/endBatch/abortBatch`.
  O staging é persistente e cresce (mínimo 4 MiB, mantido até 64 MiB). Há
  **uma submissão por lote** com barreira global final. A inicialização do
  mapa e a reconstrução da biblioteca de autoria usam o lote.
* **Nascimento definido das imagens**: `initializeImage` limpa e leva ao layout
  final. É aplicado ao atlas de sombra, ao atlas dinâmico e aos três alvos das
  nuvens volumétricas.
* **Vista de array**: `ImageDesc::arrayView` para `sampler2DArray` com uma
  camada.
* Sondas copiam os bindings 1..27 nos sets de face.

### 3.2 Importação (`native/resources`, `native/editor`)
* **Carimbo de fonte** (`resources/source_stamp`): tamanho + mtime (e o do
  manifesto `.deps`) → hash, em `.astra/cache/source-stamps.txt`, gravado de
  forma atômica. Fonte inalterada **não é lida** para achar o derivado.
* **Reabertura portátil** (`editor/project_source_reopen`): carimbo → derivado
  `.aic` → senão lê, importa e grava. Usa um conjunto de trabalhadores que
  preserva a ordem. O Android passou a usar este módulo com 2 trabalhadores.
* `commitModelImport`: o SHA-256 dos bytes é calculado uma vez (memoizado).
* Decisão: **sem** cache em memória para `importProfileFor`. O arquivo é pequeno
  e há risco de dado velho.

### 3.3 Porta única dos recursos (`native/editor`)
* **Roteador**: `openAsset(guid, origem)` / `openAssetPath(caminho, origem)`.
  `openProjectFile` é a mesma porta vista pela linha de Arquivos. Origens:
  Arquivos, Busca, Biblioteca, Seletor, Janela, Trilha e Cena.
  * O tipo registrado escolhe a vista.
  * Quem não vem de Arquivos revela o caminho na árvore.
* **Portas religadas**:
  * Busca global;
  * Biblioteca (item já registrado);
  * conversão de material Unity;
  * "editar céu" no seletor do Ambiente;
  * toque longo em Arquivos (janela focada);
  * linha do gerenciador de texturas.
* **Trilha**: até 16 recursos, sem repetição. Voltar desempilha e pula
  recursos apagados.
* **Barra do recurso**, a mesma no topo dos Inspectors de material, HDRI,
  perfil/material do céu, material físico e textura do projeto:
  * **Voltar** (nome do anterior), presente só se houver anterior;
  * **Pasta** no projeto;
  * **Arquivos** (revela e seleciona);
  * **Biblioteca** (abre o pacote de origem com o detalhe do item), presente
    só se o recurso veio de um pacote.

  Em painel de telefone, Voltar ocupa a linha e os botões ficam só com o
  ícone. Com a barra visível, o cartão de usos do material não repete o
  caminho.
* **Pedido de importação único**: `requestImport(tipo)` /
  `consumeImportRequest()`.
  * Os seis sinalizadores viraram um campo `EditorImportKind` com um lugar só.
  * Os consumidores por tipo (`consumeModelImportRequest` …) continuam como
    visão da mesma fila, então o shell Android não mudou de contrato.
* O detalhe de item da Biblioteca virou uma função
  (`showLibraryItemDetails`), usada pelo "i" da linha e pela barra.

Comparação antes/depois (capturas headless do `aether_ui_preview`, modos
`material-asset` e `asset-door`, 1200×560 e 900×412):
`docs/planos/porta-unica-recursos-antes-depois.png`.

**Conceito x implementação**: não foi gerada imagem conceitual por IA nesta
rodada. A barra reutiliza ícones existentes do atlas (`assets/folder-open`,
`assets/library`) e não cria conceito visual novo que peça ícone novo. Todo
controle da barra tem comportamento real e teste.

---

## 4. Testado no host (Linux, lavapipe)

| Verificação | Resultado |
|---|---|
| Validação Khronos (núcleo) — `dirt_road` | 0 mensagens |
| Validação + sincronização — `dirt_road`, cena vazia, preset S, preset C | 0 mensagens |
| `aether_gpu_tests` sob validação — lote de 24 buffers | 1 submissão; staging 217,7 KiB; leitura de volta igual |
| `vulkan_*` (envelope do cache, escolha de GPU) | 3/3 |
| `reopen_*` | 19/19 (ex.: Avocado 8 MB — importação ≈390–490 ms; **com carimbo ≈86–113 ms, fonte não lida**; sem carimbo ≈154–320 ms) |
| `asset_door_routes_every_entry_through_one_trail_and_one_import_request` | ok |
| Suíte completa `aether_tests` | 1765/1768; as 3 falhas são anteriores a esta rodada (painel de importação por malha, comando de clipe no Inspector, perfil comum de texturas em multisseleção) |
| Build cruzado Windows (MinGW, `astra_desktop.exe` e `aether_gpu_tests.exe`) | compila e liga; **não executado em Windows** |
| Cache de pipeline no lavapipe | ida e volta ok ("semente=32 bytes"); **sem ganho** porque o lavapipe só guarda o cabeçalho (início ≈8,6 s com ou sem cache) |

---

## 5. Roteiro para Windows e POCO

1. **Validação** (Windows, com Vulkan SDK instalado):
   ```bash
   set AE_VULKAN_VALIDATION=1
   ```
   Abrir o projeto e um mapa. Esperado: nenhuma linha `[Vulkan]` de erro no
   console. Com sincronização:
   ```bash
   set VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
   ```
2. **GPU escolhida** (PC com integrada + dedicada): o log mostra a escolha.
   Para forçar uma GPU:
   ```bash
   set AE_VULKAN_DEVICE=1
   ```
   ou `set AE_VULKAN_DEVICE=NVIDIA`.
3. **Cache de pipeline**: abrir duas vezes e comparar a linha
   `[PipelineCache] semente=… bytes; gravação=…; renderer pronto em … ms`.
   * Esperado: a 2ª abertura com semente grande e "renderer pronto" menor.
   * Para medir sem cache: `--pipeline-cache off`.
   * No POCO: `adb logcat | grep PipelineCache`.
4. **Upload em lote no driver real**: `aether_gpu_tests` (desktop) deve imprimir
   "lote de 24 buffers em 1 submissão".
5. **Reabertura do projeto** (POCO): `adb logcat | grep "\[Open\]"`. A linha
   mostra `fonte_lida`. Na 2ª abertura sem mudanças, esperado `fonte_lida=0`.
6. **Porta única**: abrir um material por Arquivos, depois um perfil, depois
   tocar Voltar na barra; tocar o ícone de pasta (revela em Arquivos) e, num
   material vindo de pacote, o ícone da Biblioteca.

---

## 6. Pendências (ordem sugerida)

1. Medir no POCO o tempo de CPU do `drawFrame`. Se houver folga, passar a
   **2 quadros em voo** com fila de destruição adiada e tirar o
   `vkDeviceWaitIdle` de `drawFrame`, sondas, água e prévia.
2. Recriar só a swapchain em `Suboptimal/OutOfDate`.
3. ETC2 como reserva no Android. (O BC7 para Windows foi feito em seguida:
   `docs/planos/BC7-DESKTOP-2026-12-10.md`.)
4. Mutex de fila se houver inicialização assíncrona.
5. Unificar o cozinheiro Python e o importador C++; `.aic` comprimido; carimbo
   também na decodificação de texturas (`editor_session.cpp`, leitura das
   texturas do projeto).
6. Porta única, próximo passo: renomear e apagar recursos pelo histórico
   (hoje fora do Desfazer); Inspector escolhendo a vista por um "recurso ativo"
   em vez da cadeia de sinalizadores; seletores de malha, material e textura
   com "editar" pela mesma porta.
7. `android_main.cpp` foi alterado (reabertura pelo módulo portátil) e **não
   foi compilado aqui** (sem NDK). A primeira build Android deve confirmar.

---

## 7. Nota para AstraDocs (`data/updates.json`) — rascunho, não publicado

O repositório AstraDocs não está acessível nesta sessão. Nota a registrar:

```json
{
  "id": "2026-12-10-base-vulkan-importacao-porta-unica",
  "origem": "App",
  "versao": "revisão local (branch claude/stoic-fermi-isii6d), sem APK distribuído",
  "disponibilidade": "código no repositório; não distribuído",
  "titulo": "Base Vulkan mais sólida, reabertura sem reler fontes e porta única dos recursos",
  "uso": "Abra recursos por Arquivos, Busca ou Biblioteca: a barra no topo do Inspector mostra Voltar, a pasta, Arquivos e Biblioteca. No PC, AE_VULKAN_VALIDATION=1 liga a validação e AE_VULKAN_DEVICE escolhe a GPU.",
  "validacao": "Host Linux com lavapipe: validação Khronos e de sincronização sem mensagens em quatro cenas; testes de lote de upload, cache de pipeline, reabertura e porta única. Sem medição em GPU real nem no POCO.",
  "migracao": "Nenhuma ação. O cache de pipeline e o arquivo .astra/cache/source-stamps.txt são criados sozinhos e podem ser apagados."
}
```
