# Renderer portátil Windows + Android, alvo 120 Hz — 2026-12-09

Pedido: um renderizador que rode nativamente no Windows e no Android, com o menor custo por quadro possível para sustentar 120 FPS. Decisão do proprietário: **extrair e portar** o renderer Vulkan que já roda no Android (não reescrever), a partir de `codex/ui-play-performance-apk-export`, e deixar a medição no PC e no POCO F7 para quando a máquina for liberada.

Este documento separa três estados: **implementado** (código compilado e exercitado aqui), **testado em software** (lavapipe, Vulkan por CPU no Linux, sem valor de tempo) e **pendente no aparelho** (Windows com GPU real e POCO F7). Nada abaixo foi medido em GPU real nesta entrega.

## 1. O que mudou

### 1.1 Extração (implementado)

`InstancedRenderer` e os recursos ligados a ele saíram de `native/platform/android/` para `native/render/` (biblioteca `aether_render`, namespace `ae::render`). O histórico foi preservado com `git mv`:

- `instanced_renderer.{h,cpp}`, `instanced_renderer_water.cpp` e todos os `instanced_*.inl`;
- `dirt_road_resources.*`, `material_preview_resources.*`, `material_standalone_preview_resources.h`;
- `android_texture_loader.*`, que virou `render/texture_asset_loader.*` (`loadAssetTexture`, `AssetTextureResidency`).

O renderer não conhece mais nada do Android. As dependências foram trocadas por interfaces de `native/platform/`:

| Antes (Android) | Agora (portátil) | Implementação Android | Implementação desktop |
|---|---|---|---|
| `AAssetManager*` / `AAsset_*` | `platform::AssetSource` / `AssetStream` | `AndroidAssetSource` | `DirectoryAssetSource` |
| `__android_log_print` | `platform::logPrint` | logcat, mesmo tag | stderr + `OutputDebugStringA` |
| `DotNetHost&` | `platform::ManagedFunctions&` | `DotNetHost` (hostfxr) | `NoManagedFunctions` |

Na build, `aether_render` liga só `aether_rhi`, `aether_renderer`, `aether_platform`, `aether_core` e a nova `aether_image` (`image_decode`, `gltf_codecs`, `tiff_decode`). O renderer não arrasta mais os importadores FBX/Unity/glTF de `aether_assets`, que agora liga `aether_image` como dependência pública. O APK (`aether_android`) liga `aether_render`. O caminho de execução no Android ficou o mesmo; mudaram só a origem dos assets e do log.

### 1.2 Camada Windows / headless (implementado)

- `native/platform/desktop/desktop_window.{h,cpp}`:
  - janela Win32 (DPI por monitor, `VK_KHR_win32_surface`, câmera livre com WASD/QE/Shift e botão direito);
  - backend sem tela (`VK_EXT_headless_surface`) para Linux/CI.
- `native/platform/desktop/desktop_main.cpp`, executável `astra_desktop`:
  - cria instância, dispositivo, swapchain e política de renderização (`resolveRenderingPolicy` com `maximumRenderHz = --target-hz`);
  - liga o mesmo `InstancedRenderer` do APK;
  - mede intervalo entre quadros, CPU do `drawFrame`, GPU total e GPU por classe de passe (média, p50, p95, p99);
  - grava relatório JSON e captura PPM.
- `rhi::VulkanSwapchain::setPreferredPresentMode`: MAILBOX ou IMMEDIATE quando a superfície oferece; senão FIFO. O padrão do Android continua FIFO. O desktop usa MAILBOX por padrão: sem tearing e sem prender o CPU ao vsync quando o monitor já está a 120/144 Hz.
- Loader Vulkan no Windows. O CMake procura `vulkan-1` (Vulkan SDK ou `-DAETHER_VULKAN_LIBRARY=`). Com MinGW e sem SDK, gera `libvulkan-1.dll.a` a partir de `native/platform/desktop/vulkan-1.def` usando `llvm-dlltool`. O `vulkan-1.dll` vem com o driver da GPU, então basta o LLVM-MinGW que já compila o editor.
- `tools/assemble-desktop-assets.py` monta as cenas `dirt_road`, `ocean` e `material_preview` com as mesmas regras do Gradle. Confere o SHA-256 do manifesto e recusa ponteiros LFS não baixados.

### 1.3 120 Hz no POCO F7 (implementado, pendente no aparelho)

Diagnóstico das medições de 10/2026: `ANativeWindow_setFrameRate(120)` retornava 0, mas o VSYNC observado era 60,06 Hz. O pedido de taxa da superfície sozinho não troca o modo do display quando o sistema prefere economizar.

- `DisplayRefresh.java` (editor e legado) escolhe o `Display.Mode` de maior taxa com a mesma resolução física, até `aether.target_fps` (padrão 120). Grava `preferredDisplayModeId` e `preferredRefreshRate` na janela e registra `[FramePolicy] modo da janela=...` no logcat.
- `requestRenderFrameRate` chama primeiro `ANativeWindow_setFrameRateWithChangeStrategy(..., ALWAYS)` (API 31+) e cai para `ANativeWindow_setFrameRate` quando ela não existe.

### 1.4 Cortes de custo por quadro (implementado)

| Corte | O que faz | Padrão | Estado |
|---|---|---|---|
| F1.3 atlas de sombra D16 | `D16_UNORM` no lugar de `D32_SFLOAT` quando o formato suporta anexo de profundidade. Metade da banda de escrita e leitura das cascatas e sombras locais. A constante do depth bias é escalada por 1/256, pois a unidade mínima do D32F em [0,5;1) é 2⁻²⁴ e a do D16 é 2⁻¹⁶. | **ligado** (`aether.shadow_d16=false` / `--shadow-d16 off` volta ao D32) | Comparação de pixels no lavapipe (abaixo). A/B de tempo pendente. |
| F2 lote de poses sem teto | `pendingMapPoses_` deixou de ser `std::array<…,128>`. O 129º objeto que se movia no quadro fazia `queueAuthoredPoses` recusar o lote e a cena inteira era republicada. | sempre | Compilado; sem cena com mais de 128 corpos móveis para medir aqui. |
| F8 skinning parado não redespacha | Um corpo com pose e pesos de blend shape iguais aos do quadro anterior, cujo último despacho já gravou pose anterior igual à atual (vetor de movimento zero), reutiliza a saída de `skinVertices_`. Novos buffers, nova publicação ou influências diferentes forçam o despacho. | sempre | Compilado. As cenas de amostra não têm skin; o relatório do desktop expõe `skin_dispatch_last_frame` e `skin_skipped_last_frame`. |
| Máscara de luz pontual | Já promovida no Android em 23/10. O padrão do renderer agora é o mesmo, então vale também no desktop. | ligado | Herdado. |

Já presentes na base e mantidos: DRS (F7) forçada acima de 60 Hz com piso interpolado até 0,5 a 120 Hz, cadeia de bloom por mips, AO em meia resolução e cache estático/dinâmico de sombra por cascata.

**Não feito:** F9 (dois quadros em voo). Exige duplicar todo o estado mutável por quadro: instâncias, paletas de skin, uniformes e históricos. O risco de corrida é alto e não há medição mostrando que o CPU espera a GPU. Fica para depois da medição no aparelho, se ela mostrar isso.

## 2. Testado aqui (lavapipe, sem tempo real)

Ambiente: Linux, Vulkan 1.3 por llvmpipe (lavapipe) com `VK_EXT_headless_surface`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.x86_64.json`. Os tempos do lavapipe **não** dizem nada sobre GPU real e não aparecem aqui como resultado.

- `astra_desktop --headless --scene dirt_road` roda de ponta a ponta: terreno, árvores, céu e nuvens corretos na captura.
- D16 × D32 na câmera de gameplay `72.32,160.75,-74.14`, 1280×720:
  - diferença máxima de 13/255;
  - 4 pixels acima de 8/255 (0,001 %);
  - diferença média 0,000.

  Sem acne nem peter-panning visível.
- Resultados das rodadas desta revisão: seção 5.

O build cruzado para Windows (clang `--target=x86_64-w64-mingw32`) compila e liga `astra_desktop.exe` (7,1 MB, estático), que importa só `vulkan-1.dll`, `KERNEL32`, `msvcrt` e `USER32`. Ele não foi executado: não há Windows nem GPU aqui. Também foi testada a geração da biblioteca de importação pelo `.def` (CMake → `llvm-dlltool`).

**Android:** o NDK não pôde ser baixado neste ambiente (rede bloqueada), então o APK **não foi compilado** nesta revisão. As mudanças em `android_main.cpp`, `android_window.cpp`, `ocean_validation.h` e no Java precisam do build no PC antes de qualquer medição.

## 3. Como compilar e medir (quando o PC estiver liberado)

### Windows (LLVM-MinGW do build host existente)

```powershell
git lfs pull
cmake build/editor-host            # reconfigura: acha o Vulkan SDK ou gera a importação pelo .def
cmake --build build/editor-host --target astra_desktop
python tools/assemble-desktop-assets.py --out build/desktop-assets --scenes dirt_road,ocean
build/editor-host/astra_desktop.exe --assets build/desktop-assets --scene dirt_road --target-hz 120 --report build/desktop-run.json
```

A/B intercalado com controle, mesmo método de `measure-feature-ab.ps1`:

```powershell
tools/measure-desktop-renderer.ps1 -OutputDirectory build/desktop-ab-20261209 `
  -Configurations 'd32=--shadow-d16 off','fifo=--present fifo','drs-off=--drs off' -GameplayCamera
```

Critério para dizer "roda a 120": intervalo médio ≤ 8,33 ms com p99 ≤ 9 ms, e GPU p95 ≤ 8,33 ms na resolução final da DRS. Registrar GPU, driver, monitor e Hz.

### POCO F7

1. Build Release do APK no PC, como de costume, com o NDK do projeto. Conferir que compila com `aether_render`.
2. Verificar o modo de 120 Hz. No logcat, procurar `[FramePolicy] modo da janela=… 120` e a linha nativa com `estratégia=sempre`. No `dumpsys SurfaceFlinger --latency`, o período de VSYNC precisa ficar perto de 8,33 ms e não de 16,6.
3. A/B do D16 no G0 (o coletor ganhou `-NoShadowD16`):

   ```powershell
   tools/measure-feature-ab.ps1 -OutputDirectory build/d16-ab-20261209 -Project <projeto> `
     -Configurations 'd32=-NoShadowD16' -TargetFps 120
   ```

4. Repetir a base com `-TargetFps 120` e comparar com a última série de 60 Hz.

## 4. Referências (AGENTS.md)

| Capacidade | Referência |
|---|---|
| Player desktop nativo em Vulkan no Windows | Godot 4.5, [Overview of renderers](https://docs.godotengine.org/en/4.5/tutorials/rendering/renderers.html); Unity 6000.0, [Player settings Windows / Graphics APIs](https://docs.unity3d.com/6000.0/Documentation/Manual/class-PlayerSettingsStandalone.html) |
| Modo de apresentação (Mailbox / FIFO / Immediate) | Godot 4.5, [DisplayServer.VSyncMode](https://docs.godotengine.org/en/4.5/classes/class_displayserver.html#enum-displayserver-vsyncmode); Unity 6000.0, [QualitySettings.vSyncCount](https://docs.unity3d.com/6000.0/Documentation/ScriptReference/QualitySettings-vSyncCount.html) |
| Taxa alvo de 120 Hz | Unity 6000.0, [Application.targetFrameRate](https://docs.unity3d.com/6000.0/Documentation/ScriptReference/Application-targetFrameRate.html); Godot 4.5, [Engine.max_fps](https://docs.godotengine.org/en/4.5/classes/class_engine.html#class-engine-property-max-fps); Android, [Frame rate guidance](https://developer.android.com/media/optimize/performance/frame-rate) |
| Sombra em 16 bits | Godot 4.5, [ProjectSettings `rendering/lights_and_shadows/directional_shadow/16_bits`](https://docs.godotengine.org/en/4.5/classes/class_projectsettings.html#class-projectsettings-property-rendering-lights-and-shadows-directional-shadow-16-bits) |
| Não atualizar skin sem mudança | Unity 6000.0, [SkinnedMeshRenderer.updateWhenOffscreen](https://docs.unity3d.com/6000.0/Documentation/ScriptReference/SkinnedMeshRenderer-updateWhenOffscreen.html) (princípio de não deformar o que não precisa); a Astra pula pela igualdade da pose, não pela visibilidade |
| Resolução dinâmica | Unity 6000.0, [Dynamic resolution](https://docs.unity3d.com/6000.0/Documentation/Manual/DynamicResolution.html); Godot 4.5, [Resolution scaling](https://docs.godotengine.org/en/4.5/tutorials/3d/resolution_scaling.html) |

Os links seguem o padrão de versão das referências anteriores do projeto. Não foram reabertos nesta sessão; conferir na publicação.

## 5. Rodadas desta revisão

Linux, lavapipe, `astra_desktop --headless --scene dirt_road --gameplay-camera --drs off --scale 1`, 1280×720, 30 quadros após 10 de aquecimento:

- Sem `--shadow-d16`, o relatório registra `"shadow_depth": "D16"` e o log `[Shadow] … formato=D16`: o novo padrão está ativo.
- D16 × D32 depois do bias escalado:
  - diferença máxima de 12/255;
  - 5 pixels acima de 8/255 (0,0005 %);
  - diferença média de 0,0003.

  Confirma a comparação anterior; a imagem continua equivalente.
- `skin_dispatch_last_frame = 0`, `skin_skipped_last_frame = 0`: a cena não tem skin, então o F8 não foi exercitado em execução.
- Testes nativos (`aether_tests`, Linux, clang + libc++, lld): **1757/1760**. As três falhas são de toque em widgets do editor e falham de forma determinística isoladas:
  - `the_import_panel_measures_each_mesh_of_the_source_and_opens_its_card` (`test_editor_session.cpp:5555`);
  - `inspector_clip_resource_command_accepts_loaded_clips_refuses_unknown_and_undoes` (`test_skinned_scene.cpp:708`);
  - `files_multi_selection_edits_the_common_texture_profile_in_one_step` (`test_project_textures.cpp:393`).

  `aether_tests` não liga `aether_render`, e esta entrega não altera `native/editor`, `native/ui`, `native/resources` nem esses testes. **Não foi conferido se já falhavam na base**: rodar no build host do PC antes de mesclar.
- Com DRS ligada, o lavapipe derruba a resolução interna (664×368). É esperado num rasterizador por CPU e não é medida de desempenho.

## 6. Pendências

- Compilar o APK e medir no POCO: 120 Hz efetivo, A/B do D16, base a 120.
- Executar `astra_desktop.exe` no PC: primeira execução real no Windows.
- Interface: não há função de editor nova nesta entrega. `astra_desktop` é um executável de medição sem UI de autoria, então não houve captura de editor nem proposta visual.
- **Nota da aba Atualizações (AstraDocs):** o repositório AstraDocs não está acessível nesta sessão. Rascunho para `data/updates.json`, a publicar só depois do build e da medição no aparelho:
  - origem: App;
  - versão: próxima;
  - disponibilidade: código no branch, APK não distribuído;
  - uso: `astra_desktop` no Windows; `aether.target_fps=120` no Android;
  - validação: lavapipe; Windows e POCO pendentes;
  - migração: nenhuma para projetos. O atlas de sombra passa a D16 e `aether.shadow_d16=false` volta ao anterior.
