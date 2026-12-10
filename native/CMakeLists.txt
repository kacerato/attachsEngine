cmake_minimum_required(VERSION 3.22.1)
project(AetherNative C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(CMAKE_GENERATOR MATCHES "Ninja")
  # Editor integration links can each retain multiple GB of template/debug
  # metadata. Serialize links while retaining parallel source compilation.
  set_property(GLOBAL APPEND PROPERTY JOB_POOLS astra_link=1)
  set(CMAKE_JOB_POOL_LINK astra_link)
  if(ANDROID)
    # AGP invokes Ninja directly, so CMAKE_BUILD_PARALLEL_LEVEL does not cap its
    # compiler processes. Avoid paging/OOM on the 16 GB authoring host.
    set(AETHER_ANDROID_COMPILE_JOBS 3 CACHE STRING "Maximum concurrent Android C++ compiles")
    if(NOT AETHER_ANDROID_COMPILE_JOBS MATCHES "^[1-9][0-9]*$")
      message(FATAL_ERROR "AETHER_ANDROID_COMPILE_JOBS must be a positive integer")
    endif()
    set_property(GLOBAL APPEND PROPERTY JOB_POOLS astra_android_compile=${AETHER_ANDROID_COMPILE_JOBS})
    set(CMAKE_JOB_POOL_COMPILE astra_android_compile)
  endif()
endif()

# Host-side generation only. Generated C++ is checked in and has no Python
# dependency at runtime. Checking as a dependency also protects explicit targets.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_custom_target(aether_component_codegen_check
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../tools/generate-component-contracts.py --check
  COMMENT "Checking generated component contracts"
  VERBATIM)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()

# --- Jolt Physics (vendorizado em third_party/, não um pacote externo baixado no
# build — ver native/third_party/JoltPhysics/VENDORED_COMMIT.txt) ----------------
# Precisa entrar ANTES do add_compile_options(-Werror ...) abaixo: propriedades de
# diretório do CMake (compile options incluídas) são herdadas por um add_subdirectory()
# no estado em que estavam NO MOMENTO da chamada — entrando aqui, o subdiretório do
# Jolt nunca vê nossas flags -Werror/-fno-rtti/-fno-exceptions, então um warning no
# CÓDIGO DE TERCEIROS nunca quebra nosso build (não é responsabilidade nossa arrumar
# warning de upstream, e -Werror em código que não escrevemos é frágil por natureza).
# O Jolt transforma qualquer EPhysicsUpdateError em assert quando USE_ASSERTS
# está ligado. Isso é desejável em Debug/teste (fail-fast), mas impediria o
# contrato de Release de devolver flags, registrar contador e continuar com
# warning rate-limited. A política acompanha o tipo de build explicitamente.
if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "MinSizeRel")
  set(USE_ASSERTS OFF CACHE BOOL "" FORCE)
else()
  set(USE_ASSERTS ON CACHE BOOL "" FORCE)
endif()
set(DOUBLE_PRECISION OFF CACHE BOOL "" FORCE) # engine usa float em toda a matemática (ver CONVENCOES.md)
set(CPP_EXCEPTIONS_ENABLED OFF CACHE BOOL "" FORCE)
set(CPP_RTTI_ENABLED OFF CACHE BOOL "" FORCE)
set(OVERRIDE_CXX_FLAGS OFF CACHE BOOL "" FORCE) # não deixa o Jolt decidir CMAKE_CXX_FLAGS_* do projeto inteiro
set(ENABLE_OBJECT_STREAM OFF CACHE BOOL "" FORCE) # serialização é a nossa (Aether.Core.Serialization), não a do Jolt
set(ENABLE_INSTALL OFF CACHE BOOL "" FORCE) # link estático interno, nunca instalado como pacote do sistema
set(DEBUG_RENDERER_IN_DEBUG_AND_RELEASE OFF CACHE BOOL "" FORCE) # o Jolt tem seu próprio debug renderer via DX12/VK/Metal — não queremos essa dependência; a engine tem o próprio render graph
set(DEBUG_RENDERER_IN_DISTRIBUTION OFF CACHE BOOL "" FORCE)
set(JPH_USE_DX12 OFF CACHE BOOL "" FORCE)
set(JPH_USE_VK OFF CACHE BOOL "" FORCE)
set(JPH_USE_MTL OFF CACHE BOOL "" FORCE)
# O check de IPO/LTO do Jolt reporta explicitamente que o NDK usado pelo alvo
# Android não suporta essa configuração. Mantê-lo ON só repete um warning em
# todo clean build; não desliga uma otimização que estivesse funcionando.
if(ANDROID)
  set(INTERPROCEDURAL_OPTIMIZATION OFF CACHE BOOL "" FORCE)
endif()

# Item 4.1.8 do plano ("determinismo em ponto fixo, modo opcional"): o Jolt não tem um modo
# fixed-point — reescrever seu solver/matemática inteiros para ponto fixo seria uma reescrita
# profunda de código de terceiros vendorizado, não uma configuração (ver docs/ESTADO.md para a
# investigação completa). O que o PRÓPRIO Jolt oferece nativamente, sem tocar em uma linha do
# código dele, é CROSS_PLATFORM_DETERMINISTIC: desliga a fusão multiplicação-adição (FMA) — que
# o próprio comentário do Jolt (Build/CMakeLists.txt) documenta como incompatível com
# determinismo cross-platform — e usa /fp:precise (MSVC) ou -ffp-contract=off (Clang/GCC) em vez
# de fast-math. Também travamos aqui o nível de instrução SIMD em SSE4 (desligando
# AVX/AVX2/FMADD/F16C) quando este modo está ligado: resultados de FMA/AVX podem diferir de
# SSE4 em CPUs diferentes mesmo com fp:precise, e o objetivo do modo é "mesmo resultado em
# qualquer dispositivo Android/iOS", não só "sem FMA". Trade-off aceito: perde parte do ganho de
# performance de AVX2/FMA — mesmo trade-off que o próprio Jolt documenta e aceita para quem liga
# a flag. Modo OPCIONAL de verdade: alterna entre duas configurações de build da MESMA lib
# (como DOUBLE_PRECISION já funciona neste arquivo), não dois binários coexistindo — escolha em
# tempo de configuração do CMake (-DAETHER_PHYSICS_DETERMINISTIC=ON), não em runtime.
option(AETHER_PHYSICS_DETERMINISTIC "Compila o Jolt com CROSS_PLATFORM_DETERMINISTIC + SIMD travado em SSE4 (item 4.1.8) — troca parte do desempenho de AVX2/FMA por reprodutibilidade bit-exata entre plataformas" OFF)
set(CROSS_PLATFORM_DETERMINISTIC ${AETHER_PHYSICS_DETERMINISTIC} CACHE BOOL "" FORCE)
if(AETHER_PHYSICS_DETERMINISTIC)
  set(USE_AVX OFF CACHE BOOL "" FORCE)
  set(USE_AVX2 OFF CACHE BOOL "" FORCE)
  set(USE_FMADD OFF CACHE BOOL "" FORCE)
  set(USE_F16C OFF CACHE BOOL "" FORCE)
  # SSE4.1/SSE4.2/LZCNT/TZCNT permanecem ligados: são baseline em qualquer x86-64 relevante
  # (não introduzem a mesma divergência de resultado que FMA/AVX2 introduzem) e o Jolt não
  # documenta incompatibilidade deles com CROSS_PLATFORM_DETERMINISTIC.
endif()
# Diagnóstico de memória (12/2026): -DAETHER_SANITIZE=address,undefined liga
# ASan/UBSan em toda a árvore, terceiros inclusive, para pegar uso depois de
# liberar, estouro de buffer e vazamento nos testes nativos e no astra_desktop.
# Não é para o APK: custa ~2x de CPU e memória. Vazio = desligado.
set(AETHER_SANITIZE "" CACHE STRING "Sanitizers do clang/gcc (ex.: address,undefined); vazio desliga")
if(AETHER_SANITIZE AND NOT ANDROID)
  add_compile_options(-fsanitize=${AETHER_SANITIZE} -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${AETHER_SANITIZE})
  message(STATUS "Sanitizers ligados: ${AETHER_SANITIZE}")
endif()

add_subdirectory(third_party/JoltPhysics/Build EXCLUDE_FROM_ALL)

# Exception-enabled boundary for offline authoring. Pinned upstream header is
# compiled once; its exceptions are caught before returning to engine code.
find_package(Threads REQUIRED)
add_library(aether_convex_bake STATIC resources/convex_bake.cpp)
target_include_directories(aether_convex_bake PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(aether_convex_bake PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(aether_convex_bake PUBLIC Threads::Threads)

# --- Box2D v3.1.1 (somente benchmark comparativo do item 4.1.6) -----------
# Entra antes das flags estritas da engine pelo mesmo motivo do Jolt: warnings
# de código de terceiros não podem quebrar nossos alvos. A biblioteca NÃO é
# ligada a aether_physics nem ao runtime; existe apenas nos três executáveis de
# benchmark abaixo para tornar a decisão Jolt-restrito x Box2D mensurável.
set(BOX2D_DISABLE_SIMD OFF CACHE BOOL "" FORCE)
set(BOX2D_COMPILE_WARNING_AS_ERROR OFF CACHE BOOL "" FORCE)
set(BOX2D_PROFILE OFF CACHE BOOL "" FORCE)
set(BOX2D_VALIDATE OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/Box2D EXCLUDE_FROM_ALL)

# P10: device output and offline DSP share the same pinned implementation.
add_library(aether_audio_backend STATIC third_party/miniaudio/miniaudio.c)
target_include_directories(aether_audio_backend SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniaudio)
target_compile_definitions(aether_audio_backend PUBLIC MA_NO_MP3 MA_NO_FLAC MA_NO_RESOURCE_MANAGER)
set_target_properties(aether_audio_backend PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(WIN32)
  target_link_libraries(aether_audio_backend PUBLIC ole32 winmm)
else()
  target_link_libraries(aether_audio_backend PUBLIC ${CMAKE_DL_LIBS} m)
endif()

# --- Recast/Detour 1.6.0 (bloco J, navegação) ------------------------------
# Bake de navmesh (Recast), consulta (Detour), multidão (DetourCrowd) e obstáculos
# com recorte por tile (DetourTileCache). Vendorizado sem alterações; origem e licença em
# third_party/recastnavigation/VERSION.txt. Entra antes das flags estritas como o Jolt,
# mas sem RTTI e sem exceções como o resto do binário. O adaptador é navigation/.
set(AETHER_RECAST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/recastnavigation)
file(GLOB AETHER_RECAST_SOURCES CONFIGURE_DEPENDS
  ${AETHER_RECAST_DIR}/Recast/Source/*.cpp
  ${AETHER_RECAST_DIR}/Detour/Source/*.cpp
  ${AETHER_RECAST_DIR}/DetourCrowd/Source/*.cpp
  ${AETHER_RECAST_DIR}/DetourTileCache/Source/*.cpp)
add_library(aether_recast STATIC ${AETHER_RECAST_SOURCES})
target_include_directories(aether_recast SYSTEM PUBLIC
  ${AETHER_RECAST_DIR}/Recast/Include ${AETHER_RECAST_DIR}/Detour/Include
  ${AETHER_RECAST_DIR}/DetourCrowd/Include ${AETHER_RECAST_DIR}/DetourTileCache/Include)
target_compile_options(aether_recast PRIVATE -w $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti> $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>)
set_target_properties(aether_recast PROPERTIES POSITION_INDEPENDENT_CODE ON)

# --- SQLite 3.53.4 (item 1.4.5: índice de dependências) --------------------
# Mesmo motivo de entrar antes das flags estritas da engine: warnings de código de terceiros
# (aqui, C puro dentro de um build majoritariamente C++) não podem quebrar nossos alvos.
# EXCLUDE_FROM_ALL: só compilada quando algo depende dela (aether_resources abaixo), não em
# todo `cmake --build .` genérico.
add_subdirectory(third_party/sqlite EXCLUDE_FROM_ALL)

# --- Codecs de importação (M08/M09 Entrega 4) --------------------------------
# Draco 1.5.7 (KHR_draco_mesh_compression), meshoptimizer v1.2 (EXT_meshopt_compression)
# e Basis Universal v2_50 (KHR_texture_basisu/KTX2). Só decodificadores, vendorizados com
# origem, commit e licença em third_party/*/VERSION.txt. Entram antes das flags estritas pelo
# mesmo motivo do Jolt, mas continuam sem RTTI e sem exceções como o resto do binário. O
# adaptador que conversa com eles (resources/gltf_codecs.cpp) é código nosso, com -Werror.
set(AETHER_DRACO_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/draco/src/draco)
add_library(aether_codecs STATIC
  third_party/meshoptimizer/vertexcodec.cpp
  third_party/meshoptimizer/indexcodec.cpp
  third_party/meshoptimizer/vertexfilter.cpp
  third_party/meshoptimizer/simplifier.cpp
  third_party/meshoptimizer/vcacheoptimizer.cpp
  third_party/meshoptimizer/indexanalyzer.cpp
  third_party/basis_universal/transcoder/basisu_transcoder.cpp
  third_party/basis_universal/zstd/zstddeclib.c
  ${AETHER_DRACO_SOURCE}/attributes/attribute_octahedron_transform.cc
  ${AETHER_DRACO_SOURCE}/attributes/attribute_quantization_transform.cc
  ${AETHER_DRACO_SOURCE}/attributes/attribute_transform.cc
  ${AETHER_DRACO_SOURCE}/attributes/geometry_attribute.cc
  ${AETHER_DRACO_SOURCE}/attributes/point_attribute.cc
  ${AETHER_DRACO_SOURCE}/compression/attributes/attributes_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/attributes/kd_tree_attributes_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/attributes/sequential_attribute_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/attributes/sequential_attribute_decoders_controller.cc
  ${AETHER_DRACO_SOURCE}/compression/attributes/sequential_integer_attribute_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/attributes/sequential_normal_attribute_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/attributes/sequential_quantization_attribute_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/bit_coders/adaptive_rans_bit_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/bit_coders/direct_bit_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/bit_coders/rans_bit_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/bit_coders/symbol_bit_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/decode.cc
  ${AETHER_DRACO_SOURCE}/compression/mesh/mesh_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/mesh/mesh_edgebreaker_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/mesh/mesh_edgebreaker_decoder_impl.cc
  ${AETHER_DRACO_SOURCE}/compression/mesh/mesh_sequential_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/point_cloud/point_cloud_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/point_cloud/point_cloud_kd_tree_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/point_cloud/point_cloud_sequential_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/point_cloud/algorithms/dynamic_integer_points_kd_tree_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/point_cloud/algorithms/float_points_tree_decoder.cc
  ${AETHER_DRACO_SOURCE}/compression/entropy/symbol_decoding.cc
  ${AETHER_DRACO_SOURCE}/core/bit_utils.cc
  ${AETHER_DRACO_SOURCE}/core/bounding_box.cc
  ${AETHER_DRACO_SOURCE}/core/data_buffer.cc
  ${AETHER_DRACO_SOURCE}/core/decoder_buffer.cc
  ${AETHER_DRACO_SOURCE}/core/divide.cc
  ${AETHER_DRACO_SOURCE}/core/draco_types.cc
  ${AETHER_DRACO_SOURCE}/core/hash_utils.cc
  ${AETHER_DRACO_SOURCE}/core/options.cc
  ${AETHER_DRACO_SOURCE}/core/quantization_utils.cc
  ${AETHER_DRACO_SOURCE}/mesh/corner_table.cc
  ${AETHER_DRACO_SOURCE}/mesh/mesh.cc
  ${AETHER_DRACO_SOURCE}/mesh/mesh_attribute_corner_table.cc
  ${AETHER_DRACO_SOURCE}/mesh/mesh_misc_functions.cc
  ${AETHER_DRACO_SOURCE}/point_cloud/point_cloud.cc
  ${AETHER_DRACO_SOURCE}/metadata/geometry_metadata.cc
  ${AETHER_DRACO_SOURCE}/metadata/metadata.cc
  ${AETHER_DRACO_SOURCE}/metadata/metadata_decoder.cc
)
target_include_directories(aether_codecs SYSTEM PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/draco/src
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/meshoptimizer
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/basis_universal/transcoder
)
# Saídas do transcodificador que o importador não pede (ele decodifica para RGBA8) ficam
# desligadas; PUBLIC porque o cabeçalho do transcodificador lê as mesmas definições.
target_compile_definitions(aether_codecs PUBLIC
  BASISD_SUPPORT_KTX2=1 BASISD_SUPPORT_KTX2_ZSTD=1
  BASISD_SUPPORT_DXT1=0 BASISD_SUPPORT_DXT5A=0 BASISD_SUPPORT_BC7_MODE5=0
  BASISD_SUPPORT_PVRTC1=0 BASISD_SUPPORT_PVRTC2=0 BASISD_SUPPORT_ATC=0 BASISD_SUPPORT_FXT1=0
)
target_compile_options(aether_codecs PRIVATE -w
  $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
  $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
)

# Arm ASTC Encoder 5.7.0 (S1 do plano Sponza): codificação ASTC LDR na importação.
# Vendorizado com origem e licença em third_party/astc-encoder/VERSION.txt; como os
# codecs, compila sem as flags estritas e sem RTTI/exceções. SIMD pelas macros do
# compilador (SSE no host, NEON no arm64).
add_library(aether_astcenc STATIC
  third_party/astc-encoder/astcenc_averages_and_directions.cpp
  third_party/astc-encoder/astcenc_block_sizes.cpp
  third_party/astc-encoder/astcenc_color_quantize.cpp
  third_party/astc-encoder/astcenc_color_unquantize.cpp
  third_party/astc-encoder/astcenc_compress_symbolic.cpp
  third_party/astc-encoder/astcenc_compute_variance.cpp
  third_party/astc-encoder/astcenc_decompress_symbolic.cpp
  third_party/astc-encoder/astcenc_diagnostic_trace.cpp
  third_party/astc-encoder/astcenc_entry.cpp
  third_party/astc-encoder/astcenc_find_best_partitioning.cpp
  third_party/astc-encoder/astcenc_ideal_endpoints_and_weights.cpp
  third_party/astc-encoder/astcenc_image.cpp
  third_party/astc-encoder/astcenc_integer_sequence.cpp
  third_party/astc-encoder/astcenc_mathlib.cpp
  third_party/astc-encoder/astcenc_mathlib_softfloat.cpp
  third_party/astc-encoder/astcenc_partition_tables.cpp
  third_party/astc-encoder/astcenc_percentile_tables.cpp
  third_party/astc-encoder/astcenc_pick_best_endpoint_format.cpp
  third_party/astc-encoder/astcenc_quantization.cpp
  third_party/astc-encoder/astcenc_symbolic_physical.cpp
  third_party/astc-encoder/astcenc_weight_align.cpp
  third_party/astc-encoder/astcenc_weight_quant_xfer_tables.cpp
)
target_include_directories(aether_astcenc SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/astc-encoder)
# Otimizado em qualquer tipo de build: em -O0 o encoder é dezenas de vezes mais
# lento (72 texturas do Sponza levaram 65 min no host Debug). Não há depuração
# útil dentro dele; o nosso adaptador continua com as flags do build.
target_compile_options(aether_astcenc PRIVATE -w -fno-rtti -fno-exceptions -O2)

# bc7enc (bc7enc_rdo, MIT): codificador e decodificador BC7 para GPUs de desktop
# sem ASTC (Windows). Origem e commit em third_party/bc7enc/VERSION.txt; como o
# astcenc, sem as flags estritas e otimizado em qualquer tipo de build (em -O0
# o cozimento de um mapa leva minutos). O adaptador renderer/bc7_codec.cpp é
# nosso, com -Werror.
add_library(aether_bc7 STATIC third_party/bc7enc/bc7enc.cpp third_party/bc7enc/bc7decomp.cpp)
target_include_directories(aether_bc7 SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/bc7enc)
target_compile_options(aether_bc7 PRIVATE -w -fno-rtti -fno-exceptions -O2)
set_target_properties(aether_bc7 PROPERTIES POSITION_INDEPENDENT_CODE ON)

# xatlas (G3c, Generate Lightmap UVs): parametrização de malha, MIT, vendorizado
# com origem e hash em third_party/xatlas/VERSION.txt. Como os codecs, entra
# antes das flags estritas, sem RTTI nem exceções, e otimizado mesmo no Debug
# (o desembrulho do Sponza inteiro em -O0 leva minutos).
add_library(aether_xatlas STATIC third_party/xatlas/xatlas.cpp)
target_include_directories(aether_xatlas SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xatlas)
target_compile_options(aether_xatlas PRIVATE -w -fno-rtti -fno-exceptions -O2)
set_target_properties(aether_xatlas PROPERTIES POSITION_INDEPENDENT_CODE ON)

# --- Ampliadores temporais (G6-B) --------------------------------------------
# Arm ASR 25.06 e AMD FSR 2.2.1, vendorizados com origem, commit e licença em
# third_party/*/VERSION.txt. Só entram no binário Android: o host não tem um
# device Vulkan para eles, e rhi/temporal_upscaler.cpp compila ali sem as
# bibliotecas (a política recusa com NotBuilt). Como Jolt e codecs, entram
# antes das flags estritas; o nosso wrapper os inclui como SYSTEM.
if(ANDROID)
  set(AETHER_ARM_ASR_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/arm_asr)
  add_library(aether_arm_asr STATIC
    ${AETHER_ARM_ASR_DIR}/src/shared/ffxm_assert.cpp
    ${AETHER_ARM_ASR_DIR}/src/shared/ffxm_object_management.cpp
    ${AETHER_ARM_ASR_DIR}/src/components/fsr2/ffxm_fsr2.cpp
    ${AETHER_ARM_ASR_DIR}/src/backends/vk/ffxm_vk.cpp
    ${AETHER_ARM_ASR_DIR}/src/backends/vk/ffxm_hash.cpp
    ${AETHER_ARM_ASR_DIR}/src/backends/shared/ffxm_shader_blobs.cpp
    ${AETHER_ARM_ASR_DIR}/src/backends/shared/blob_accessors/ffxm_fsr2_shaderblobs.cpp
  )
  target_include_directories(aether_arm_asr SYSTEM PUBLIC
    ${AETHER_ARM_ASR_DIR}
    ${AETHER_ARM_ASR_DIR}/include
    ${AETHER_ARM_ASR_DIR}/include/host
    ${AETHER_ARM_ASR_DIR}/include/host/backends/vk
    ${AETHER_ARM_ASR_DIR}/include/gpu
  )
  target_include_directories(aether_arm_asr PRIVATE
    ${AETHER_ARM_ASR_DIR}/src/backends/shared
    ${AETHER_ARM_ASR_DIR}/src/backends/shared/blob_accessors
    ${AETHER_ARM_ASR_DIR}/src/backends/shared/blob_accessors/prebuilt_shaders
    ${AETHER_ARM_ASR_DIR}/src/backends/vk
    ${AETHER_ARM_ASR_DIR}/src/components
  )
  target_compile_features(aether_arm_asr PRIVATE cxx_std_20)
  # Consultas Vulkan 1.1 que o stub do NDK (minSdk 26) não exporta: despachadas
  # por rhi/temporal_upscaler.cpp pelo ponteiro da instância.
  # FFXM_FSR liga o acessor dos shaders FSR2 pré-compilados (o CMake oficial
  # do ASR o define); sem ele cada pass recebe blob vazio e o contexto falha.
  target_compile_definitions(aether_arm_asr PRIVATE
    FFXM_FSR
    vkGetPhysicalDeviceProperties2=aetherVkGetPhysicalDeviceProperties2
    vkGetPhysicalDeviceFeatures2=aetherVkGetPhysicalDeviceFeatures2)
  target_compile_options(aether_arm_asr PRIVATE -w)
  target_link_libraries(aether_arm_asr PUBLIC vulkan)

  set(AETHER_FSR2_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fsr2)
  add_library(aether_fsr2 STATIC
    ${AETHER_FSR2_DIR}/src/ffx-fsr2-api/ffx_assert.cpp
    ${AETHER_FSR2_DIR}/src/ffx-fsr2-api/ffx_fsr2.cpp
    ${AETHER_FSR2_DIR}/src/ffx-fsr2-api/vk/ffx_fsr2_vk.cpp
    ${AETHER_FSR2_DIR}/src/ffx-fsr2-api/vk/shaders/ffx_fsr2_shaders_vk.cpp
  )
  target_include_directories(aether_fsr2 SYSTEM PUBLIC ${AETHER_FSR2_DIR}/src/ffx-fsr2-api)
  target_include_directories(aether_fsr2 PRIVATE
    ${AETHER_FSR2_DIR}/src/ffx-fsr2-api/vk
    ${AETHER_FSR2_DIR}/src/ffx-fsr2-api/vk/shaders
    ${AETHER_FSR2_DIR}/src/ffx-fsr2-api/shaders
    ${AETHER_FSR2_DIR}/generated
  )
  # FFX_GCC seleciona a exportação sem __declspec também nos cabeçalhos
  # públicos; o shim fornece _countof/wcscpy_s e os cabeçalhos que o MSVC
  # trazia transitivamente. O libc++ do NDK 27 esconde wstring_convert em C++26;
  # as duas macros o mantêm visível para o fonte da AMD (C++17).
  target_compile_definitions(aether_fsr2 PUBLIC FFX_GCC)
  target_compile_definitions(aether_fsr2 PRIVATE
    _LIBCPP_ENABLE_CXX26_REMOVED_CODECVT _LIBCPP_ENABLE_CXX26_REMOVED_WSTRING_CONVERT
    vkGetPhysicalDeviceProperties2=aetherVkGetPhysicalDeviceProperties2
    vkGetPhysicalDeviceFeatures2=aetherVkGetPhysicalDeviceFeatures2)
  target_compile_options(aether_fsr2 PRIVATE -w -include ${AETHER_FSR2_DIR}/aether_portability.h)
  target_link_libraries(aether_fsr2 PUBLIC vulkan)
endif()

# Engine mobile: sem RTTI, sem exceções, warnings tratados como erro nos alvos de runtime.
# (só para o NOSSO código — ver a nota acima sobre por que o Jolt entra antes desta linha.)
add_compile_options(
  $<$<COMPILE_LANGUAGE:CXX>:-Wall>
  $<$<COMPILE_LANGUAGE:CXX>:-Wextra>
  $<$<COMPILE_LANGUAGE:CXX>:-Wpedantic>
  $<$<COMPILE_LANGUAGE:CXX>:-Werror>
  $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
  $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
)

set(AETHER_VULKAN_HEADERS "" CACHE PATH "Diretório que contém vulkan/vulkan.h")
if(AETHER_VULKAN_HEADERS)
  if(NOT EXISTS "${AETHER_VULKAN_HEADERS}/vulkan/vulkan.h")
    message(FATAL_ERROR "AETHER_VULKAN_HEADERS='${AETHER_VULKAN_HEADERS}' não contém vulkan/vulkan.h")
  endif()
  set(Vulkan_INCLUDE_DIRS ${AETHER_VULKAN_HEADERS})
elseif(NOT ANDROID)
  find_package(Vulkan QUIET)
  if(NOT Vulkan_INCLUDE_DIRS AND EXISTS "/usr/include/vulkan/vulkan.h")
    set(Vulkan_INCLUDE_DIRS /usr/include)
  endif()
  if(NOT Vulkan_INCLUDE_DIRS)
    message(FATAL_ERROR
      "Headers Vulkan não encontrados. Instale o Vulkan SDK ou configure "
      "-DAETHER_VULKAN_HEADERS=<diretório que contém vulkan/vulkan.h>. "
      "No CI Windows usamos os headers do NDK pinado, sem depender de cache global.")
  endif()
endif()

find_package(Threads REQUIRED)

# --- aether_transform: composição topológica em um único lote blittable -----
# O ECS e a compilação da hierarquia permanecem no C#. Esta biblioteca recebe
# somente um plano blittable de endereços estáveis por frame, evitando uma travessia
# P/Invoke/JNI e cópias por entidade, com fallback gerenciado quando o binário não existir.
add_library(aether_transform SHARED
  transform/transform_bridge.cpp
)
target_include_directories(aether_transform PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
if(WIN32)
  set_target_properties(aether_transform PROPERTIES PREFIX "")
endif()
if(ANDROID)
  target_link_options(aether_transform PRIVATE
    "-Wl,-z,max-page-size=16384"
    "-Wl,-z,common-page-size=16384"
  )
endif()

# --- aether_core: tipos base, alocadores, job system -----------------------
add_library(aether_core STATIC
  core/assert.cpp
  core/job_system.cpp
  profiler/frame_pressure.cpp
  profiler/frame_statistics.cpp
  profiler/telemetry_window.cpp
  profiler/telemetry_recorder.cpp
)
target_include_directories(aether_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
add_dependencies(aether_core aether_component_codegen_check)
target_link_libraries(aether_core PUBLIC Threads::Threads)

# --- aether_platform: lifecycle portátil do shell -------------------------
add_library(aether_platform STATIC
  platform/app_lifecycle.cpp
  platform/atomic_asset_file.cpp
  platform/camera_route.cpp
  platform/first_person_controller.cpp
  platform/free_camera_controller.cpp
  platform/process_memory.cpp
  platform/virtual_joystick.cpp
  platform/log.cpp
  platform/asset_source.cpp
)
target_include_directories(aether_platform PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aether_platform PUBLIC aether_core)

# --- aether_rendergraph: compilador de render graph (lógica pura) ----------
add_library(aether_rendergraph STATIC
  rendergraph/render_graph.cpp
)
target_include_directories(aether_rendergraph PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aether_rendergraph PUBLIC aether_core)

# --- aether_renderer: recursos e conversões independentes do backend -------
add_library(aether_renderer STATIC
  renderer/dynamic_resolution.cpp
  renderer/environment_map.cpp
  renderer/scene_environment.cpp
  renderer/volume_parameters.cpp
  renderer/color_grading.cpp
  renderer/time_of_day.cpp
  renderer/light_probes.cpp
  renderer/reflection_probes.cpp
  renderer/lightmap_baker.cpp
  renderer/lightmap_data.cpp
  renderer/procedural_sky.cpp
  renderer/environment_ambient.cpp
  renderer/cloud_layer.cpp
  renderer/cloud_noise.cpp
  renderer/physical_atmosphere.cpp
  renderer/frame_graph.cpp
  renderer/frustum_visibility.cpp
  renderer/gpu_draw_compaction.cpp
  renderer/gpu_draw_culling.cpp
  renderer/rendering_policy.cpp
  renderer/shadow_cascades.cpp
  renderer/shadow_atlas.cpp
  renderer/rendering_settings_file.cpp
  renderer/temporal_upscaler_capability.cpp
  renderer/hzb_visibility.cpp
  renderer/lod_selection.cpp
  renderer/mesh_report.cpp
  renderer/texture_streaming.cpp
  renderer/authoring_texture.cpp
  renderer/bc7_codec.cpp
  renderer/astc_decode.cpp
  renderer/texture_level_reader.cpp
  renderer/spatial_render_chunks.cpp
  renderer/static_collision_mesh.cpp
  renderer/thermal_pressure_controller.cpp
  renderer/water_grid.cpp
  renderer/water_ripples.cpp
  renderer/water_surface.cpp
  renderer/water_field.cpp
  renderer/water_world.cpp
  renderer/water_spectral_mirror.cpp
  renderer/water_fft.cpp
  renderer/water_spectrum.cpp
  renderer/water_cascades.cpp
  renderer/particles/particle_simulation.cpp
  renderer/particles/particle_textures.cpp
)
target_include_directories(aether_renderer PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# O render graph deixa de ser alvo apenas de teste: a politica de anexos do
# frame (load/store e memoryless do depth) e derivada dele, nao escrita a mao.
target_link_libraries(aether_renderer PUBLIC aether_core aether_rendergraph)
target_link_libraries(aether_renderer PRIVATE aether_bc7 aether_astcenc)

# --- aether_assets: registro de recursos do projeto ------------------------
# Identidade (GUID), caminho, hash de conteudo, versao do importador,
# dependencias e derivados. Puro dado: nao conhece editor, renderer nem sistema
# de arquivos -- quem le e escreve o arquivo e quem tem o projeto na mao. Fica
# fora de aether_core porque core e o nucleo que TODO alvo arrasta, incluindo os
# benchmarks, e um registro de projeto nao pertence a esse conjunto.
add_library(aether_ufbx STATIC third_party/ufbx/ufbx.c)
set_target_properties(aether_ufbx PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(aether_ufbx PRIVATE -O2)
endif()

add_library(aether_assets STATIC
  resources/asset_registry.cpp
  resources/json_reader.cpp
  resources/gltf_import.cpp
  resources/gltf_export.cpp
  resources/fbx_import.cpp
  resources/fbx_scene_import.cpp
  resources/rig_asset.cpp
  resources/rig_math.cpp
  resources/rig_evaluation.cpp
  resources/fbx_deformation.cpp
  resources/fbx_morph.cpp
  resources/model_import.cpp
  resources/texture_compression.cpp
  resources/skeletal_animation.cpp
  resources/animation_curve.cpp
  resources/animation_property.cpp
  resources/animation_driver.cpp
  resources/animation_driver_bindings.cpp
  resources/animation_clip_property.cpp
  resources/animation_property_curve_edit.cpp
  resources/animation_clip_asset.cpp
  resources/animation_clip_edit.cpp
  resources/animation_clip_selection.cpp
  resources/animation_clip_clipboard.cpp
  resources/animation_clip_timeline.cpp
  resources/animation_clip_arrange.cpp
  resources/animation_clip_bake.cpp
  resources/import_node_map.cpp
  resources/material_asset.cpp
  resources/unity_material_import.cpp
  resources/unity_yaml.cpp
  resources/unity_subassets.cpp
  resources/unity_animation_import.cpp
  resources/unity_humanoid.cpp
  resources/umotion_project.cpp
  resources/unity_animation_merge.cpp
  resources/unity_controller_import.cpp
  resources/unity_prefab_import.cpp
  resources/unity_particle_import.cpp
  resources/unistorm_import.cpp
  resources/unity_import_recipe.cpp
  resources/library_index.cpp
  resources/environment_profile.cpp
  resources/environment_looks.cpp
  resources/physics_material.cpp
  resources/environment_map_asset.cpp
  resources/gltf_package.cpp
  resources/gltf_folder_source.cpp
  resources/import_cache.cpp
  resources/source_stamp.cpp
  resources/import_report.cpp
  resources/texture_budget.cpp
  resources/import_profile.cpp
  resources/mesh_derived.cpp
  resources/mesh_lod_build.cpp
  resources/lightmap_uv_generate.cpp
  resources/texture_profile.cpp
  resources/texture_asset.cpp
  resources/audio_clip.cpp
  resources/glb_images.cpp
)
target_include_directories(aether_assets PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aether_assets PRIVATE aether_codecs aether_astcenc aether_ufbx aether_xatlas PUBLIC aether_audio_backend)
# Decodificação de imagem e codecs glTF separados dos importadores: o renderer
# portátil (aether_render) precisa só disto (buildMipChain), não de FBX/Unity.
add_library(aether_image STATIC
  resources/image_decode.cpp
  resources/gltf_codecs.cpp
  resources/tiff_decode.cpp
)
target_include_directories(aether_image PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aether_image PRIVATE aether_codecs PUBLIC aether_core)
target_link_libraries(aether_assets PUBLIC aether_image)
# aether_renderer pelo formato do pacote de mapa: a importacao produz
# exatamente os mesmos registros de desenho e material que o cozinhador offline,
# para que geometria importada no aparelho e geometria cozida no computador
# percorram o MESMO caminho depois daqui.
target_link_libraries(aether_assets PUBLIC aether_core aether_renderer)
# G3c: desembrulho UV2 e baker de lightmap otimizados também no Debug do host:
# em -O0 o Sponza leva dezenas de minutos e o teste do baker não cabe na rodada.
set_source_files_properties(resources/lightmap_uv_generate.cpp renderer/lightmap_baker.cpp PROPERTIES COMPILE_OPTIONS "-O2")
target_link_libraries(aether_assets PUBLIC aether_convex_bake)

if(NOT ANDROID)
  # Only descriptors and GUID/archive primitives: regenerating the scripting API
  # must not rebuild/link the renderer, editor, physics or the full test runner.
  add_executable(aether_component_contract_probe ../tools/component_contract_probe.cpp resources/asset_registry.cpp scene/collision_recipe.cpp
    renderer/volume_parameters.cpp renderer/scene_environment.cpp)
  target_include_directories(aether_component_contract_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  add_dependencies(aether_component_contract_probe aether_component_codegen_check)
  if(MINGW)
    target_compile_options(aether_component_contract_probe PRIVATE -Wa,-mbig-obj -g0)
  endif()
endif()

# --- aether_runtime: o mundo de execucao, independente do editor -----------
# Grafo de cena, identidade/geracao de handles, fila de comandos e relogio. Nao
# conhece editor, UI, historico nem selecao: e o que um consumidor sem editor
# (o futuro player) liga a fisica e aos scripts. O editor usa o MESMO grafo como
# armazenamento do documento autoral, entao nao existe uma segunda definicao de
# "objeto de cena" para manter em sincronia.
add_library(aether_runtime STATIC
  scene/collision_recipe.cpp
  runtime/scene_graph.cpp
  runtime/prefab.cpp
  runtime/unity_prefab.cpp
  runtime/input_actions.cpp
  runtime/transform_math.cpp
  runtime/rig_instance.cpp
  runtime/ik_solvers.cpp
  runtime/scene_ik.cpp
  runtime/scene_root_motion.cpp
  runtime/game_world.cpp
  runtime/game_world_paths.cpp
  runtime/scene_lights.cpp
  runtime/scene_probes.cpp
  runtime/scene_time_of_day.cpp
  runtime/scene_player_input.cpp
  runtime/scene_particles.cpp
  runtime/scene_lines.cpp
  runtime/scene_vfx.cpp
  runtime/scene_weather.cpp
  runtime/scene_environment.cpp
  runtime/environment_migration.cpp
  runtime/scene_physics.cpp
  runtime/scene_dynamic_motor.cpp
  runtime/scene_physics_diagnostic.cpp
  runtime/scene_physics2d.cpp
  runtime/scene_audio.cpp
  runtime/scene_paths.cpp
  runtime/script_bridge.cpp
  runtime/component_operations.cpp
  runtime/scene_event_connections.cpp
  runtime/runtime_rendering_state.cpp
  runtime/scene_animation.cpp
  runtime/animation_property_binding.cpp
  runtime/animation_driver_binding.cpp
  runtime/scene_animator_graph.cpp
  runtime/scene_gui.cpp
  runtime/scene_gui_input.cpp
  navigation/navigation_mesh.cpp
  runtime/scene_navigation.cpp
)
target_include_directories(aether_runtime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aether_runtime PUBLIC aether_core aether_assets aether_physics box2d aether_audio_backend aether_ui aether_recast)
# A ponte de scripts instancia o esquema tipado inteiro; no build de depuração do
# MinGW ela passa do limite de seções do COFF. Só o formato do objeto muda.
if(MINGW)
  target_compile_options(aether_runtime PRIVATE -Wa,-mbig-obj)
endif()

# --- aether_editor: documento de cena, historico, projecao e gizmo ---------
# O modelo do EDITOR, nao o do runtime: descreve o que o usuario autorou. Ele
# depende do renderer apenas pela convencao de camera (frustum e projecao), que
# precisa ser literalmente a mesma do vertex shader -- selecionar um objeto e
# contornar outro seria o defeito de reimplementa-la aqui.
add_library(aether_editor STATIC
  editor/editor_code_workspace.cpp
  editor/editor_filesystem.cpp
  editor/editor_archive.cpp
  editor/editor_map_scene.cpp
  editor/editor_camera.cpp
  editor/editor_document.cpp
  editor/editor_gizmo.cpp
  editor/editor_screen.cpp
  editor/editor_screen_input.cpp
  editor/editor_widgets.cpp
  editor/editor_gui_tree.cpp
  editor/editor_session.cpp
  editor/project_source_reopen.cpp
  editor/editor_session_actions.cpp
  editor/editor_session_internal.cpp
  editor/editor_session_code.cpp
  editor/editor_session_render.cpp
  editor/editor_session_import_settings.cpp
  editor/editor_session_input.cpp
  editor/editor_character_authoring.cpp
  editor/editor_dynamic_motor_authoring.cpp
  editor/editor_collision_regeneration.cpp
  editor/editor_collider_authoring.cpp
  editor/editor_prefab.cpp
  editor/editor_rig_screen.cpp
  editor/editor_rig_authoring_candidate.cpp
  editor/editor_rig_tool.cpp
  editor/editor_animation_ik_tool.cpp
  editor/editor_ik_authoring.cpp
  editor/editor_studio_tools.cpp
  editor/editor_studio_bake.cpp
  editor/editor_studio_export.cpp
  editor/editor_scene_template_components.cpp
  editor/editor_carry_setup.cpp
  editor/editor_umotion_import.cpp
  editor/editor_prefab_overrides.cpp
  editor/editor_play_edit.cpp
  editor/editor_environment_assets.cpp
  editor/editor_volume_profile.cpp
  editor/editor_physics_materials.cpp
  editor/editor_texture_assets.cpp
  editor/editor_texture_publication.cpp
  editor/editor_model_publication.cpp
  editor/editor_fbx_rig_binding.cpp
  editor/editor_model_takes.cpp
  editor/editor_texture_import_screen.cpp
  editor/editor_unity_materials.cpp
  editor/editor_material_shading.cpp
  editor/editor_library.cpp
  editor/editor_bundled_packages.cpp
  editor/editor_unity_import.cpp
  editor/editor_unistorm_import.cpp
  editor/editor_audio_assets.cpp
  editor/editor_animator.cpp
  editor/editor_animator_resources.cpp
  editor/editor_navigation.cpp
  editor/editor_probes.cpp
  editor/editor_lightmaps.cpp
  editor/editor_animation_clip_resources.cpp
  editor/editor_animation_clip_preview.cpp
  editor/editor_animation_clip.cpp
  editor/editor_animation_pose_tools.cpp
  editor/editor_animation_pose_selection.cpp
  editor/editor_animation_pose_multi.cpp
  editor/editor_animation_authoring.cpp
  editor/editor_animation_clip_screen.cpp
  editor/editor_animation_properties.cpp
  editor/editor_animation_property_commands.cpp
  editor/editor_animation_property_search.cpp
  editor/editor_animation_property_curves.cpp
  editor/editor_animation_property_curve_screen.cpp
  editor/editor_animation_drivers.cpp
  editor/editor_animation_driver_screen.cpp
  editor/editor_path.cpp
  editor/editor_texture_preview.cpp
  editor/editor_import_reconcile.cpp
  editor/editor_history.cpp
  editor/editor_view.cpp
)
target_include_directories(aether_editor PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aether_editor PUBLIC aether_core aether_assets aether_runtime aether_renderer aether_ui aether_platform)
option(AETHER_EDITOR_PCH "Precompile stable standard-library headers for the editor" ON)
if(AETHER_EDITOR_PCH)
  # No engine headers here: editing a screen, schema or session must not
  # invalidate the PCH and force every editor source to be rebuilt.
  target_precompile_headers(aether_editor PRIVATE
    <algorithm> <array> <cmath> <cstdint> <functional> <memory>
    <optional> <span> <string> <string_view> <utility> <vector>)
endif()
# A sessao do editor passa do limite de secoes do COFF no build de depuracao do
# MinGW ("file too big"); o formato estendido so muda o objeto, nao o codigo.
if(MINGW)
  target_compile_options(aether_editor PRIVATE -Wa,-mbig-obj -g1)
  # The bridge instantiates the same component schemas as the editor. Their
  # typed accessors can exceed COFF's 32767-section limit in host Debug builds.
  set_source_files_properties(runtime/script_bridge.cpp PROPERTIES COMPILE_OPTIONS "-Wa,-mbig-obj")
  # The session integration fixture instantiates the full typed component schema.
  # COFF's default section limit is too small for its debug translation unit.
  set_source_files_properties(${CMAKE_SOURCE_DIR}/../tests/native/test_editor_session.cpp
    PROPERTIES COMPILE_OPTIONS "-Wa,-mbig-obj")
endif()

# --- aether_ui: layout, desenho e roteamento de toque da interface ---------
# Separada de aether_renderer de proposito: a UI do editor nao conhece Vulkan,
# nao conhece a cena e e desenhada por quem consome a lista de comandos. Quem
# depende dela nao deveria arrastar junto o renderer inteiro.
add_library(aether_imgui STATIC
  third_party/imgui/imgui.cpp
  third_party/imgui/imgui_draw.cpp
  third_party/imgui/imgui_tables.cpp
  third_party/imgui/imgui_widgets.cpp
)
target_include_directories(aether_imgui SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui)

add_library(aether_ui STATIC
  ui/gui_document.cpp
  ui/gui_controls.cpp
  ui/gui_images.cpp
  ui/gui_world.cpp
  ui/gui_workbench.cpp
  ui/immediate_gui.cpp
  ui/ui_draw_list.cpp
  ui/ui_font.cpp
  ui/ui_icon_atlas.cpp
  ui/ui_icon_id.cpp
  ui/ui_instance_builder.cpp
  ui/ui_input.cpp
  ui/ui_layout.cpp
  ui/ui_text.cpp
)
target_include_directories(aether_ui PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aether_ui PUBLIC aether_core aether_imgui)

# --- aether_rhi: descritores/cache/perfis de dispositivo + wrappers Vulkan -
add_library(aether_rhi STATIC
  rhi/bindless_index_allocator.cpp
  rhi/bindless_registry.cpp
  rhi/compute.cpp
  rhi/water_spectral_compute.cpp
  rhi/compute_validation.cpp
  rhi/descriptor_cache.cpp
  rhi/device_profile.cpp
  rhi/device.cpp
  rhi/gpu_frame_timer.cpp
  rhi/memory_allocator.cpp
  rhi/memory_budget.cpp
  rhi/pipeline_cache.cpp
  rhi/pipeline_cache_file.cpp
  rhi/resource.cpp
  rhi/resource_desc.cpp
  rhi/render_graph_vulkan.cpp
  rhi/render_graph_vulkan_mapping.cpp
  rhi/temporal_upscaler.cpp
  rhi/ui_renderer.cpp
  rhi/upload_context.cpp
)
target_include_directories(aether_rhi PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/VulkanMemoryAllocator/include
  ${Vulkan_INCLUDE_DIRS}
)
# aether_ui entra porque o consumidor Vulkan da interface (rhi/ui_renderer)
# recebe as instancias ja prontas da camada pura. O contrario nao vale: a UI
# nao conhece Vulkan.
target_link_libraries(aether_rhi PUBLIC aether_core aether_rendergraph aether_ui)

# --- aether_render: renderer de cena portátil (Android, Windows, Linux) -----
# Saiu de platform/android em 12/2026. Não conhece AAssetManager, logcat nem
# hostfxr: recebe platform::AssetSource e platform::ManagedFunctions de cada
# shell (android_main no Android, astra_desktop no Windows/Linux).
add_library(aether_render STATIC
  render/instanced_renderer.cpp
  render/instanced_renderer_water.cpp
  render/dirt_road_resources.cpp
  render/material_preview_resources.cpp
  render/texture_asset_loader.cpp
)
target_include_directories(aether_render PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aether_render PUBLIC aether_rhi aether_renderer aether_image aether_platform aether_core)

# --- astra_desktop: o mesmo renderer em janela Win32 (Windows) ou sem tela --
# (Linux/CI, VK_EXT_headless_surface). Precisa do loader Vulkan para linkar:
# no Windows, o vulkan-1.lib do Vulkan SDK (ou -DAETHER_VULKAN_LIBRARY=...);
# no Linux, libvulkan. Sem loader o alvo não é criado e o resto do host segue.
if(NOT ANDROID)
  # Cozimento BC7 dos pacotes para GPUs de desktop (Windows). Não chama Vulkan:
  # usa só o codec e as tabelas de tamanho do RHI.
  add_executable(astra_texture_cook platform/desktop/texture_cook_main.cpp)
  target_link_libraries(astra_texture_cook PRIVATE aether_renderer aether_rhi)
  set(AETHER_VULKAN_LIBRARY "" CACHE FILEPATH "Biblioteca do loader Vulkan para astra_desktop")
  if(NOT AETHER_VULKAN_LIBRARY)
    find_library(AETHER_VULKAN_LIBRARY_FOUND NAMES vulkan-1 vulkan
      HINTS "$ENV{VULKAN_SDK}/Lib" "$ENV{VULKAN_SDK}/lib")
    if(AETHER_VULKAN_LIBRARY_FOUND)
      set(AETHER_VULKAN_LIBRARY ${AETHER_VULKAN_LIBRARY_FOUND})
    endif()
  endif()
  # MinGW sem Vulkan SDK (headers vindos do NDK): o vulkan-1.dll chega com o
  # driver da GPU; a biblioteca de importação sai do .def versionado.
  if(NOT AETHER_VULKAN_LIBRARY AND MINGW)
    get_filename_component(AETHER_COMPILER_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
    find_program(AETHER_DLLTOOL NAMES llvm-dlltool x86_64-w64-mingw32-dlltool dlltool HINTS "${AETHER_COMPILER_DIR}")
    if(AETHER_DLLTOOL)
      set(AETHER_VULKAN_IMPORT "${CMAKE_CURRENT_BINARY_DIR}/libvulkan-1.dll.a")
      execute_process(COMMAND "${AETHER_DLLTOOL}" -m i386:x86-64 -d "${CMAKE_CURRENT_SOURCE_DIR}/platform/desktop/vulkan-1.def"
                              -l "${AETHER_VULKAN_IMPORT}" -D vulkan-1.dll RESULT_VARIABLE AETHER_DLLTOOL_RESULT)
      if(AETHER_DLLTOOL_RESULT EQUAL 0 AND EXISTS "${AETHER_VULKAN_IMPORT}")
        set(AETHER_VULKAN_LIBRARY "${AETHER_VULKAN_IMPORT}")
      endif()
    endif()
  endif()
  if(AETHER_VULKAN_LIBRARY)
    add_executable(astra_desktop
      platform/desktop/desktop_main.cpp
      platform/desktop/desktop_window.cpp
      # Substitui new/delete globais: mede alocações por quadro (--heap-trace).
      platform/heap_counter.cpp
      # ParticleSystem::read/write são virtuais inline (scene/particle_system.h):
      # a unidade que emite a vtable referencia AssetGuid::parse/text. O clang
      # com LTO descartava a vtable sem uso; o ld do GNU (MinGW/GCC) não, e o
      # link falhava. Compilado aqui, como no aether_component_contract_probe,
      # para não arrastar os importadores de aether_assets.
      resources/asset_registry.cpp
    )
    # aether_rhi repetido antes do loader: o ld do GNU (MinGW) resolve arquivos
    # em uma passada e só aether_render/aether_rhi chamam vk*.
    target_link_libraries(astra_desktop PRIVATE aether_render aether_rhi ${AETHER_VULKAN_LIBRARY})
    # Testes que precisam de um VkDevice real (upload em lote, cache de
    # pipeline): lavapipe no Linux, a GPU no Windows. Fora do aether_tests para
    # que ele continue rodando em máquinas sem Vulkan.
    add_executable(aether_gpu_tests
      ../tests/native/gpu_main.cpp
      ../tests/native/test_vulkan_device.cpp
    )
    target_include_directories(aether_gpu_tests PRIVATE ../tests/native)
    target_link_libraries(aether_gpu_tests PRIVATE aether_rhi ${AETHER_VULKAN_LIBRARY})
    if(WIN32)
      # Windows 10 1607+: SetProcessDpiAwarenessContext. O MinGW-w64 do GCC
      # (WinLibs) declara _WIN32_WINNT antigo por padrão e esconde a função.
      target_compile_definitions(astra_desktop PRIVATE VK_USE_PLATFORM_WIN32_KHR UNICODE _UNICODE
                                 _WIN32_WINNT=0x0A00 WINVER=0x0A00)
      target_link_libraries(astra_desktop PRIVATE user32)
    else()
      target_link_libraries(astra_desktop PRIVATE ${CMAKE_DL_LIBS})
    endif()
    message(STATUS "astra_desktop: loader Vulkan ${AETHER_VULKAN_LIBRARY}")
  else()
    message(STATUS "astra_desktop: loader Vulkan não encontrado; alvo omitido")
  endif()
endif()

if(ANDROID)
  find_package(games-frame-pacing REQUIRED CONFIG)
  target_link_libraries(aether_rhi PUBLIC vulkan)
  target_link_libraries(aether_rhi PRIVATE aether_arm_asr aether_fsr2)
  target_compile_definitions(aether_rhi PRIVATE AETHER_ARM_ASR=1 AETHER_FSR2=1)

  set(NATIVE_APP_GLUE_DIR ${ANDROID_NDK}/sources/android/native_app_glue)
  add_library(aether_native_app_glue STATIC
    ${NATIVE_APP_GLUE_DIR}/android_native_app_glue.c
  )
  target_include_directories(aether_native_app_glue PUBLIC ${NATIVE_APP_GLUE_DIR})

  add_library(aether_android SHARED
    platform/android/android_main.cpp
    platform/android/android_runtime_controls.cpp
    platform/android/android_editor_text_input.cpp
    platform/android/android_model_picker.cpp
    platform/android/android_external_links.cpp
    platform/android/android_launch_options.cpp
    platform/android/android_haptics.cpp
    platform/android/android_performance.cpp
    platform/android/android_thermal_monitor.cpp
    platform/android/android_frame_profiler.cpp
    platform/android/android_telemetry.cpp
    platform/android/android_frame_pacer.cpp
    platform/android/android_swappy_scheduler.cpp
    platform/android/android_window.cpp
    platform/android/android_paths.cpp
    platform/android/android_vulkan_surface.cpp
    platform/android/android_triangle_renderer.cpp
    platform/android/android_asset_source.cpp
    platform/android/dotnet_host.cpp
    platform/android/dotnet_assets.cpp
    platform/android/bundled_packages.cpp
    platform/android/astc_encode_probe.cpp
    platform/android/water_spectral_probe.cpp
  )
  target_include_directories(aether_android PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/dotnet-runtime/include
  )
  target_link_libraries(aether_android PRIVATE
    aether_core
    aether_editor
    aether_platform
    aether_render
    aether_renderer
    aether_rhi
    aether_native_app_glue
    android
    log
    vulkan
    dl
    games-frame-pacing::swappy_static
  )
  # NativeActivity localiza esta função por dlsym; sem a referência explícita
  # o linker pode removê-la por parecer não utilizada.
  target_link_options(aether_android PRIVATE
    "-uANativeActivity_onCreate"
    "-Wl,-z,max-page-size=16384"
    "-Wl,-z,common-page-size=16384"
  )
endif()

# --- aether_physics: fronteira C ABI blittable sobre o Jolt Physics (item 4.1.1) --
# Só transporta tipos blittable pela fronteira (mesma regra de C#<->C++ do CONVENCOES.md,
# aplicada aqui entre nosso C++ e a API C++ do Jolt): todo tipo cruzando jolt_bridge.h é
# POD simples (float, uint32_t, ponteiro opaco), nunca um tipo do Jolt exposto diretamente —
# isso mantém o C# livre de conhecer qualquer detalhe interno do Jolt.
add_library(aether_physics STATIC
  physics/collision_cooking.cpp
  physics/jolt_init.cpp
  physics/character_motor.cpp
  physics/jolt_bridge.cpp
  physics/water_buoyancy.cpp
)
target_include_directories(aether_physics PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aether_physics PUBLIC aether_core PRIVATE Jolt)
target_link_libraries(aether_editor PUBLIC aether_physics)
add_library(aether_water_runtime STATIC physics/water_runtime.cpp physics/water_simulation.cpp)
target_include_directories(aether_water_runtime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aether_water_runtime PUBLIC aether_physics aether_renderer)
if(ANDROID)
  target_link_libraries(aether_android PRIVATE aether_physics aether_water_runtime)
endif()
# O Jolt foi compilado com CPP_RTTI_ENABLED/CPP_EXCEPTIONS_ENABLED=OFF (ver acima), então o
# link é consistente com -fno-rtti -fno-exceptions do resto do nosso código nativo.

# --- aether_physics_shared: mesmo código de aether_physics, mas como biblioteca dinâmica —
# item 4.1.2 do plano (fachada C# via P/Invoke) precisa de um .dll/.so carregável em runtime;
# uma lib estática não pode ser carregada por [LibraryImport]/[DllImport]. Alvo SEPARADO de
# aether_physics (não SHARED_LIBS global) porque aether_tests (abaixo) já linka a versão
# estática direto no executável nativo — mantendo os dois evita compilar jolt_bridge.cpp
# duas vezes com flags divergentes por engano.
if(NOT ANDROID)
  add_library(aether_physics_shared SHARED
    physics/collision_cooking.cpp
    physics/jolt_init.cpp
    physics/jolt_bridge.cpp
    physics/water_buoyancy.cpp
  )
  # .NET resolve [LibraryImport("aether_physics")] para "aether_physics.dll" no Windows
  # (sem prefixo) e "libaether_physics.so" no Linux (com prefixo) — são convenções de
  # plataforma DIFERENTES, então PREFIX precisa ser desligado só no Windows/MinGW; no
  # Linux o prefixo "lib" default do CMake já é o que o runtime espera.
  set_target_properties(aether_physics_shared PROPERTIES OUTPUT_NAME "aether_physics")
  if(WIN32)
    set_target_properties(aether_physics_shared PROPERTIES PREFIX "")
  endif()
  target_include_directories(aether_physics_shared PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(aether_physics_shared PUBLIC aether_core PRIVATE Jolt)
endif()

# --- aether_resources: fronteira C ABI blittable sobre o SQLite vendorizado (item 1.4.5) --
# Só o binding (abrir/fechar, preparar/step, bind/coluna) — o schema do índice de dependências em
# si é trabalho futuro da Fase 7, quando existir consumidor real (ver sqlite_bridge.h).
add_library(aether_resources STATIC
  resources/sqlite_bridge.cpp
)
target_include_directories(aether_resources PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aether_resources PUBLIC aether_core PRIVATE sqlite3)

# --- aether_resources_shared: mesma lógica de aether_physics_shared — P/Invoke precisa de
# biblioteca dinâmica carregável em runtime, não estática linkada no processo de teste nativo.
if(NOT ANDROID)
  add_library(aether_resources_shared SHARED
    resources/sqlite_bridge.cpp
  )
  set_target_properties(aether_resources_shared PROPERTIES OUTPUT_NAME "aether_resources")
  if(WIN32)
    set_target_properties(aether_resources_shared PROPERTIES PREFIX "")
  endif()
  target_include_directories(aether_resources_shared PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(aether_resources_shared PUBLIC aether_core PRIVATE sqlite3)
endif()

# --- aether_tests: runner próprio, sem dependência externa ------------------
if(NOT ANDROID)
  add_executable(aether_tests
    ../tests/native/test_atomic_asset_file.cpp
    ../tests/native/test_editor_bundled_packages.cpp
    ../tests/native/test_camera_route.cpp
    ../tests/native/test_free_camera_controller.cpp
    ../tests/native/test_first_person_controller.cpp
    ../tests/native/test_foliage_impostors.cpp
    ../tests/native/test_frustum_visibility.cpp
    ../tests/native/test_gpu_draw_compaction.cpp
    ../tests/native/test_runtime_world.cpp
    ../tests/native/test_particle_system.cpp
    ../tests/native/test_g6_import.cpp
    ../tests/native/test_primitives.cpp
    ../tests/native/test_prefab.cpp
    ../tests/native/test_runtime_physics_access.cpp
    ../tests/native/test_runtime_constraints.cpp
    ../tests/native/test_bulk50.cpp
    ../tests/native/test_runtime_tweens.cpp
    ../tests/native/test_tween_sequences.cpp
    ../tests/native/test_physics_material.cpp
    ../tests/native/test_joint_break.cpp
    ../tests/native/test_physics_queries.cpp
    ../tests/native/test_virtual_cameras.cpp
    ../tests/native/test_camera_pk7.cpp
    ../tests/native/test_navigation_mesh.cpp
    ../tests/native/test_navigation_scene.cpp
    ../tests/native/test_audio_mixer.cpp
    ../tests/native/test_animator.cpp
    ../tests/native/test_body_mass.cpp
    ../tests/native/test_runtime_number_tweens.cpp
    ../tests/native/test_runtime_physics2d.cpp
    ../tests/native/test_runtime_audio.cpp
    ../tests/native/test_script_physics2d.cpp
    ../tests/native/test_mesh_collider.cpp
    ../tests/native/test_lod_group.cpp
    ../tests/native/test_scene_views.cpp
    ../tests/native/test_mesh_report.cpp
    ../tests/native/test_texture_streaming.cpp
    ../tests/native/test_mesh_lod.cpp
    ../tests/native/test_texture_disk_levels.cpp
    ../tests/native/test_shadow_atlas.cpp
    ../tests/native/test_rendering_settings_file.cpp
    ../tests/native/test_runtime_input.cpp
    ../tests/native/test_runtime_lights.cpp
    ../tests/native/test_lighting_specialization.cpp
    ../tests/native/test_light_renderer_unity.cpp
    ../tests/native/test_probes_unity.cpp
    ../tests/native/test_lightmaps_g3c.cpp
    ../tests/native/test_runtime_environment.cpp ../tests/native/test_volume_profile.cpp
    ../tests/native/test_environment_lighting_window.cpp
    ../tests/native/test_color_grading.cpp
    ../tests/native/test_cloud_layer.cpp
    ../tests/native/test_night_sky.cpp
    ../tests/native/test_weather.cpp
    ../tests/native/test_runtime_rendering_state.cpp
    ../tests/native/test_asset_registry.cpp
    ../tests/native/test_gltf_import.cpp
    ../tests/native/test_skeletal_animation.cpp
    ../tests/native/test_animation_clip_asset.cpp
    ../tests/native/test_animation_clip_events.cpp
    ../tests/native/test_animation_clip_selection.cpp
    ../tests/native/test_animation_clip_arrange.cpp
    ../tests/native/test_animation_clip_clipboard.cpp
    ../tests/native/test_animation_clip_editor.cpp
    ../tests/native/test_skinned_scene.cpp
    ../tests/native/test_editor_model_import.cpp
    ../tests/native/test_import_reconcile.cpp
    ../tests/native/test_image_decode.cpp
    ../tests/native/test_project_textures.cpp
    ../tests/native/test_texture_preview.cpp
    ../tests/native/test_texture_profile.cpp
    ../tests/native/test_gltf_codecs.cpp
    ../tests/native/test_gltf_package.cpp
    ../tests/native/test_editor_script_templates.cpp
    ../tests/native/test_editor_code_catalog.cpp
    ../tests/native/test_editor_play_scripts.cpp
    ../tests/native/test_component_operations.cpp
    ../tests/native/test_g7_graphics_api.cpp
    ../tests/native/test_game_services.cpp
    ../tests/native/test_play_scenes.cpp
    ../tests/native/test_editor_map_scene.cpp
    ../tests/native/test_frame_memory.cpp
    ../tests/native/test_vulkan_base.cpp
    ../tests/native/test_bc7.cpp
    ../tests/native/test_project_source_reopen.cpp
    # Conta new/delete por thread: orçamento de heap por quadro nos testes.
    platform/heap_counter.cpp
    ../tests/native/test_highlevel_example_games.cpp
    ../tests/native/test_scene_components.cpp
    ../tests/native/test_curve3d.cpp
    ../tests/native/test_scene_paths.cpp
    ../tests/native/test_script_paths.cpp
    ../tests/native/test_script_audio.cpp
    ../tests/native/test_component_contracts.cpp
    ../tests/native/test_component_preset.cpp
    ../tests/native/test_component_recipes.cpp
    ../tests/native/test_import_geometry_profile.cpp
    ../tests/native/test_import_scene_impact.cpp
    ../tests/native/test_import_format_compat.cpp
    ../tests/native/test_import_node_exclusion.cpp
    ../tests/native/test_editor_document.cpp
    ../tests/native/test_editor_gizmo.cpp
    ../tests/native/test_editor_screen.cpp
    ../tests/native/test_editor_session.cpp
    ../tests/native/test_numeric_expression.cpp
    ../tests/native/test_editor_environment_assets.cpp
    ../tests/native/test_editor_composition.cpp
    ../tests/native/test_editor_history.cpp
    ../tests/native/test_camera_ray_contract.cpp
    ../tests/native/test_editor_console.cpp
    ../tests/native/test_editor_view.cpp
    ../tests/native/test_ui_assets.cpp
    ../tests/native/test_ui_draw_list.cpp
    ../tests/native/test_ui_instance_builder.cpp
    ../tests/native/test_ui_input.cpp
    ../tests/native/test_ui_layout.cpp
    ../tests/native/test_gpu_draw_culling.cpp
    ../tests/native/test_hzb_visibility.cpp
    ../tests/native/test_lod_selection.cpp
    ../tests/native/test_spatial_render_chunks.cpp
    ../tests/native/test_character_motor.cpp
    ../tests/native/test_map_package.cpp
    ../tests/native/test_material_preview.cpp
    ../tests/native/test_normal_matrix.cpp
    ../tests/native/test_process_memory.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/main.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_allocators.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_job_system.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_descriptor_cache.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_bindless_registry.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_device_profile.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_compute.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_render_graph_vulkan.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_descriptor_indexing_support.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_astc_probe_validation.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_memory_budget.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_rhi_resources.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_frame_graph.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_dynamic_resolution.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_environment_map.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_rendering_policy.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_shadow_cascades.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_surface_format.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_thermal_pressure_controller.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_water_grid.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_water_ripples.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_water_surface.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_water_field.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_water_spectral_mirror.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_water_buoyancy.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_water_fft.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_render_graph.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_app_lifecycle.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_frame_pressure.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_frame_statistics.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_frame_policy.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_jolt_bridge.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_sqlite_bridge.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_trigger_bridge.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_body_batch_bridge.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_joint_bridge.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_query_bridge.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_character_bridge.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_physics2d_bridge.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_physics_capacity.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_determinism.cpp
    ${CMAKE_SOURCE_DIR}/../tests/native/test_transform_bridge.cpp
  )
  target_include_directories(aether_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  # Os fixtures de Play instanciam o schema tipado inteiro; vários objetos de
  # depuração passam do limite de seções do COFF. Só o formato do objeto muda.
  if(MINGW)
    target_compile_options(aether_tests PRIVATE -Wa,-mbig-obj)
  endif()
  # Os assets de interface sao gerados por ferramenta e lidos por codigo nativo;
  # o unico teste que prova que os dois lados concordam e o que abre o arquivo de
  # verdade. Passar a raiz do repositorio evita que ele dependa do diretorio de
  # onde o binario foi invocado.
  target_compile_definitions(aether_tests PRIVATE
    AETHER_REPOSITORY_ROOT="${CMAKE_SOURCE_DIR}/..")
  target_link_libraries(aether_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources)
  # Os testes de meshopt codificam com o codificador real da mesma versão vendorizada.
  target_link_libraries(aether_tests PRIVATE aether_codecs aether_astcenc)

  # Probe separado porque induzir overflow em Debug dispara corretamente o
  # assert fail-fast do próprio Jolt. Em Release este binário valida a outra
  # metade do contrato: warning + flags + contadores, sem encerramento silencioso.
  # Pre-visualizacao da interface: renderiza a tela do editor em arquivo, sem GPU
  # e sem aparelho, usando o espelho de astra_ui.frag. Nao faz parte do produto.
  # Focused package acceptance: build/run four integrated scenarios independently.
  add_executable(aether_bulk50_tests ../tests/native/bulk50_main.cpp ../tests/native/test_bulk50.cpp)
  target_include_directories(aether_bulk50_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_compile_definitions(aether_bulk50_tests PRIVATE AETHER_REPOSITORY_ROOT="${CMAKE_SOURCE_DIR}/..")
  target_link_libraries(aether_bulk50_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  if(MINGW)
    target_compile_options(aether_bulk50_tests PRIVATE -Wa,-mbig-obj)
    set_source_files_properties(../tests/native/test_editor_map_scene.cpp PROPERTIES COMPILE_OPTIONS "-Wa,-mbig-obj")
  endif()
  add_executable(aether_fields50_tests ../tests/native/fields50_main.cpp ../tests/native/test_fields50.cpp)
  target_include_directories(aether_fields50_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_compile_definitions(aether_fields50_tests PRIVATE AETHER_REPOSITORY_ROOT="${CMAKE_SOURCE_DIR}/..")
  target_link_libraries(aether_fields50_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  if(MINGW)
    target_compile_options(aether_fields50_tests PRIVATE -Wa,-mbig-obj)
  endif()
  add_executable(aether_ui_preview ../tests/native/ui_preview_main.cpp)
  add_executable(aether_gui_tests ../tests/native/family_base_main.cpp ../tests/native/test_gui.cpp ../tests/native/test_gui_expansion.cpp
    ../tests/native/test_scene_gui.cpp
    ../tests/native/test_character_authoring.cpp
    ../tests/native/test_dynamic_body_motor.cpp
    ../tests/native/test_motor_control.cpp
    ../tests/native/test_convex_bake.cpp
    ../tests/native/test_collision_regeneration.cpp
    ../tests/native/test_collider_occlusion.cpp
    ../tests/native/test_collider_handles.cpp
    ../tests/native/test_u11_integral.cpp
    ../tests/native/test_query_contracts.cpp
    ../tests/native/test_script_physics2d.cpp
    ../tests/native/test_ui_draw_list.cpp ../tests/native/test_ui_instance_builder.cpp)
  target_include_directories(aether_gui_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_compile_definitions(aether_gui_tests PRIVATE AETHER_REPOSITORY_ROOT="${CMAKE_SOURCE_DIR}/..")
  target_link_libraries(aether_gui_tests PRIVATE aether_editor aether_ui aether_renderer)
  # Direct UI/Canvas acceptance without compiling unrelated physical-authoring
  # suites bundled in the historical aether_gui_tests target.
  add_executable(aether_gui_core_tests ../tests/native/family_base_main.cpp
    ../tests/native/test_gui.cpp ../tests/native/test_gui_expansion.cpp ../tests/native/test_scene_gui.cpp)
  target_include_directories(aether_gui_core_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_compile_definitions(aether_gui_core_tests PRIVATE AETHER_REPOSITORY_ROOT="${CMAKE_SOURCE_DIR}/..")
  target_link_libraries(aether_gui_core_tests PRIVATE aether_editor aether_ui aether_renderer)
  add_executable(aether_scene_gui_host ../tests/native/scene_gui_host.cpp)
  target_link_libraries(aether_scene_gui_host PRIVATE aether_runtime aether_ui aether_renderer)
  add_executable(aether_gui_preview ../tests/native/gui_preview_main.cpp)
  target_include_directories(aether_gui_preview PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_compile_definitions(aether_gui_preview PRIVATE AETHER_REPOSITORY_ROOT="${CMAKE_SOURCE_DIR}/..")
  target_link_libraries(aether_gui_preview PRIVATE aether_editor aether_ui aether_renderer)
  if(MINGW)
    target_compile_options(aether_gui_tests PRIVATE -Wa,-mbig-obj)
    target_compile_options(aether_gui_core_tests PRIVATE -Wa,-mbig-obj -g1)
    target_compile_options(aether_gui_preview PRIVATE -Wa,-mbig-obj)
  endif()
  add_executable(aether_input_family_tests ../tests/native/input_family_main.cpp ../tests/native/test_runtime_input.cpp ../tests/native/test_input_interactions.cpp ../tests/native/test_editor_session.cpp)
  target_include_directories(aether_input_family_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_compile_definitions(aether_input_family_tests PRIVATE AETHER_REPOSITORY_ROOT="${CMAKE_SOURCE_DIR}/..")
  target_link_libraries(aether_input_family_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  if(MINGW)
    target_compile_options(aether_input_family_tests PRIVATE -Wa,-mbig-obj -g1)
  endif()
  add_executable(aether_spline_frame_family_tests ../tests/native/spline_frame_family_main.cpp ../tests/native/test_curve3d.cpp ../tests/native/test_scene_paths.cpp ../tests/native/test_script_paths.cpp)
  target_include_directories(aether_spline_frame_family_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_compile_definitions(aether_spline_frame_family_tests PRIVATE AETHER_REPOSITORY_ROOT="${CMAKE_SOURCE_DIR}/..")
  target_link_libraries(aether_spline_frame_family_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  if(MINGW)
    target_compile_options(aether_spline_frame_family_tests PRIVATE -Wa,-mbig-obj -g1)
  endif()
  add_executable(aether_family_base_tests ../tests/native/family_base_main.cpp ../tests/native/test_family_base.cpp ../tests/native/test_runtime_world.cpp)
  # Telemetria dos testadores (GT): só o núcleo; compila e roda em segundos.
  add_executable(aether_telemetry_tests ../tests/native/family_base_main.cpp ../tests/native/test_telemetry_window.cpp ../tests/native/test_telemetry_recorder.cpp)
  target_include_directories(aether_telemetry_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_link_libraries(aether_telemetry_tests PRIVATE aether_core)
  # G6a/G6b: cobertura da importação de um pacote Unity extraído (só contagens no JSON).
  add_executable(aether_unity_coverage ../tests/native/unity_coverage_main.cpp)
  target_link_libraries(aether_unity_coverage PRIVATE aether_core aether_renderer aether_runtime aether_resources)
  if(MINGW)
    target_compile_options(aether_unity_coverage PRIVATE -Wa,-mbig-obj -g1)
  endif()
  # G5 partículas: componente, simulação, mundo da cena e texturas, sem editor nem Vulkan.
  add_executable(aether_particle_tests ../tests/native/family_base_main.cpp ../tests/native/test_particle_system.cpp ../tests/native/test_g6_import.cpp)
  target_include_directories(aether_particle_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_link_libraries(aether_particle_tests PRIVATE aether_core aether_renderer aether_runtime aether_resources)
  if(MINGW)
    target_compile_options(aether_particle_tests PRIVATE -Wa,-mbig-obj -g1)
  endif()
  # Curve/resource invariants do not need Vulkan, physics or a full editor link.
  # The same cases are also part of aether_tests for integration builds.
  add_executable(aether_animation_clip_resource_tests ../tests/native/family_base_main.cpp
    ../tests/native/test_animation_clip_asset.cpp resources/animation_curve.cpp resources/animation_property.cpp resources/animation_clip_property.cpp resources/animation_property_curve_edit.cpp resources/animation_driver.cpp resources/animation_driver_bindings.cpp
    resources/animation_clip_asset.cpp resources/animation_clip_edit.cpp resources/animation_clip_selection.cpp resources/animation_clip_clipboard.cpp resources/animation_clip_timeline.cpp resources/animation_clip_arrange.cpp resources/animation_clip_bake.cpp
    ../tests/native/test_animation_clip_selection.cpp ../tests/native/test_animation_clip_arrange.cpp ../tests/native/test_animation_clip_clipboard.cpp resources/skeletal_animation.cpp resources/asset_registry.cpp)
  target_include_directories(aether_animation_clip_resource_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/../tests/native)
  add_executable(aether_animation_clip_editor_tests ../tests/native/family_base_main.cpp
    ../tests/native/test_animation_clip_events.cpp ../tests/native/test_animation_clip_editor.cpp ../tests/native/test_animation_clip_asset.cpp ../tests/native/test_animation_clip_selection.cpp ../tests/native/test_animation_clip_arrange.cpp ../tests/native/test_animation_clip_clipboard.cpp)
  target_include_directories(aether_animation_clip_editor_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_link_libraries(aether_animation_clip_editor_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi
    aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  # Existing runtime regressions for the evaluators changed by clip cues.
  # Reuse real cases rather than copying tests or requiring unrelated families.
  add_executable(aether_animation_runtime_tests ../tests/native/family_base_main.cpp
    ../tests/native/test_animator.cpp ../tests/native/test_skeletal_animation.cpp
    ../tests/native/test_atomic_asset_file.cpp ../tests/native/test_physics2d_bridge.cpp
    ../tests/native/test_ik_constraints.cpp ../tests/native/test_root_motion.cpp ../tests/native/test_character_locomotion.cpp)
  target_include_directories(aether_animation_runtime_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_link_libraries(aether_animation_runtime_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi
    aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  # Reuse the environment integration scenarios without rebuilding/running the
  # entire native test catalogue for a sky authoring change.
  add_executable(aether_environment_authoring_tests ../tests/native/family_base_main.cpp
    ../tests/native/test_runtime_environment.cpp ../tests/native/test_color_grading.cpp
    ../tests/native/test_environment_lighting_window.cpp ../tests/native/test_sky_celestial.cpp
    ../tests/native/test_time_of_day.cpp ../tests/native/test_cloud_layer.cpp
    ../tests/native/test_night_sky.cpp ../tests/native/test_lightmaps_g3c.cpp ../tests/native/test_volume_profile.cpp ../tests/native/test_weather.cpp)
  target_include_directories(aether_environment_authoring_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_link_libraries(aether_environment_authoring_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi
    aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  # PK-3/PK-8: Luz e Mesh Renderer como na Unity, sem a suíte inteira.
  add_executable(aether_lighting_family_tests ../tests/native/family_base_main.cpp
    ../tests/native/test_runtime_lights.cpp ../tests/native/test_lighting_specialization.cpp
    ../tests/native/test_light_renderer_unity.cpp ../tests/native/test_editor_map_scene.cpp)
  target_include_directories(aether_lighting_family_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_compile_definitions(aether_lighting_family_tests PRIVATE AETHER_REPOSITORY_ROOT="${CMAKE_SOURCE_DIR}/..")
  target_link_libraries(aether_lighting_family_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi
    aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  if(MINGW)
    target_compile_options(aether_lighting_family_tests PRIVATE -Wa,-mbig-obj)
  endif()
  # PK-6: Reflection Probe e Light Probe Group, sem a suíte inteira.
  add_executable(aether_probe_family_tests ../tests/native/family_base_main.cpp ../tests/native/test_probes_unity.cpp)
  # G3c: lightmap assado e UV2 automática, sem o catálogo inteiro.
  add_executable(aether_lightmap_tests ../tests/native/family_base_main.cpp ../tests/native/test_lightmaps_g3c.cpp)
  target_include_directories(aether_lightmap_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_link_libraries(aether_lightmap_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi
    aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  target_include_directories(aether_probe_family_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_compile_definitions(aether_probe_family_tests PRIVATE AETHER_REPOSITORY_ROOT="${CMAKE_SOURCE_DIR}/..")
  target_link_libraries(aether_probe_family_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi
    aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  if(MINGW)
    target_compile_options(aether_probe_family_tests PRIVATE -Wa,-mbig-obj)
  endif()
  add_executable(aether_unity_material_tests ../tests/native/family_base_main.cpp ../tests/native/test_unity_material_import.cpp ../tests/native/test_material_shading_pk9.cpp ../tests/native/test_library_index.cpp ../tests/native/test_editor_library.cpp ../tests/native/test_editor_bundled_packages.cpp ../tests/native/test_tga_validation.cpp ../tests/native/test_tiff_decode.cpp ../tests/native/test_editor_library_texture.cpp ../tests/native/test_fbx_import.cpp ../tests/native/test_editor_import_metadata.cpp ../tests/native/test_editor_library_fbx.cpp ../tests/native/test_editor_library_unity.cpp ../tests/native/test_unity_humanoid.cpp)
  # PK-7 Câmera: modelo v4, lente física, máscara, pilha por prioridade e os
  # cenários existentes de câmera virtual, sem o catálogo inteiro.
  add_executable(aether_camera_tests ../tests/native/family_base_main.cpp
    ../tests/native/test_camera_pk7.cpp ../tests/native/test_virtual_cameras.cpp ../tests/native/test_camera_ray_contract.cpp)
  target_include_directories(aether_camera_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  if(MINGW)
    target_compile_options(aether_camera_tests PRIVATE -Wa,-mbig-obj)
  endif()
  target_link_libraries(aether_camera_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi
    aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  add_executable(aether_rig_authoring_tests ../tests/native/family_base_main.cpp ../tests/native/test_rig_authoring.cpp)
  target_include_directories(aether_rig_authoring_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_link_libraries(aether_rig_authoring_tests PRIVATE aether_core aether_assets aether_runtime)
  if(MINGW)
    target_compile_options(aether_rig_authoring_tests PRIVATE -Wa,-mbig-obj -g1)
  endif()
  target_include_directories(aether_unity_material_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_compile_definitions(aether_unity_material_tests PRIVATE AETHER_REPOSITORY_ROOT="${CMAKE_SOURCE_DIR}/..")
  target_link_libraries(aether_unity_material_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi
    aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  if(MINGW)
    target_compile_options(aether_animation_clip_editor_tests PRIVATE -Wa,-mbig-obj -g1)
    # This integration TU instantiates the complete editor. Keep assertions and
    # source-line diagnostics while avoiding enormous MinGW debug sections.
    set_source_files_properties(../tests/native/test_animation_clip_editor.cpp
      PROPERTIES COMPILE_OPTIONS "-g0")
    target_compile_options(aether_unity_material_tests PRIVATE -Wa,-mbig-obj -g1)
    target_compile_options(aether_animation_runtime_tests PRIVATE -Wa,-mbig-obj -g1)
    target_compile_options(aether_environment_authoring_tests PRIVATE -Wa,-mbig-obj -g1)
  endif()
  if(WIN32)
    add_library(aether_animation_authoring_sdk_bridge SHARED ../tests/native/animation_authoring_sdk_bridge.cpp)
    target_link_libraries(aether_animation_authoring_sdk_bridge PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi
      aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
    if(MINGW)
      target_compile_options(aether_animation_authoring_sdk_bridge PRIVATE -Wa,-mbig-obj -g1)
    endif()
  endif()
  add_executable(aether_prefab_family_tests ../tests/native/family_base_main.cpp ../tests/native/test_prefab.cpp ../tests/native/test_prefab_structure.cpp)
  add_executable(aether_curve_gradient_family_tests ../tests/native/curve_gradient_family_main.cpp ../tests/native/test_numeric_expression.cpp ../tests/native/test_editor_session.cpp)
  add_executable(aether_audio_listener_family_tests ../tests/native/family_base_main.cpp ../tests/native/test_runtime_audio.cpp ../tests/native/test_script_audio.cpp)
  target_include_directories(aether_audio_listener_family_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_link_libraries(aether_audio_listener_family_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  if(MINGW)
    target_compile_options(aether_audio_listener_family_tests PRIVATE -Wa,-mbig-obj -g1)
  endif()
  target_include_directories(aether_curve_gradient_family_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_compile_definitions(aether_curve_gradient_family_tests PRIVATE AETHER_REPOSITORY_ROOT="${CMAKE_SOURCE_DIR}/..")
  target_link_libraries(aether_curve_gradient_family_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  if(MINGW)
    target_compile_options(aether_curve_gradient_family_tests PRIVATE -Wa,-mbig-obj)
  endif()
  add_executable(aether_recipe_family_tests ../tests/native/family_base_main.cpp ../tests/native/test_component_recipes.cpp ../tests/native/test_component_preset.cpp ../tests/native/test_recipe_bindings.cpp)
  target_include_directories(aether_recipe_family_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_compile_definitions(aether_recipe_family_tests PRIVATE AETHER_REPOSITORY_ROOT="${CMAKE_SOURCE_DIR}/..")
  target_link_libraries(aether_recipe_family_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  if(MINGW)
    target_compile_options(aether_recipe_family_tests PRIVATE -Wa,-mbig-obj)
  endif()
  target_include_directories(aether_prefab_family_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_link_libraries(aether_prefab_family_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  if(MINGW)
    target_compile_options(aether_prefab_family_tests PRIVATE -Wa,-mbig-obj)
  endif()
  target_include_directories(aether_family_base_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_link_libraries(aether_family_base_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  if(MINGW)
    target_compile_options(aether_family_base_tests PRIVATE -Wa,-mbig-obj)
  endif()
  add_executable(aether_fields2d50_tests ../tests/native/fields2d50_main.cpp ../tests/native/test_fields2d50.cpp)
  target_include_directories(aether_fields2d50_tests PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_compile_definitions(aether_fields2d50_tests PRIVATE AETHER_REPOSITORY_ROOT="${CMAKE_SOURCE_DIR}/..")
  target_link_libraries(aether_fields2d50_tests PRIVATE aether_core aether_platform aether_rendergraph aether_renderer aether_rhi aether_ui aether_editor aether_physics aether_water_runtime aether_transform aether_resources aether_codecs aether_astcenc)
  if(MINGW)
    target_compile_options(aether_fields2d50_tests PRIVATE -Wa,-mbig-obj)
  endif()
  if(MINGW)
    # The preview instantiates the same full schema as the session integration fixture.
    target_compile_options(aether_ui_preview PRIVATE -Wa,-mbig-obj)
  endif()
  add_executable(component_scene_fixture EXCLUDE_FROM_ALL ../tests/native/component_scene_fixture.cpp)
  target_link_libraries(component_scene_fixture PRIVATE aether_editor aether_renderer aether_physics aether_ui)
  # PK-6: variante de validação do Sponza (sondas, esferas e câmera).
  add_executable(pk6_probe_scene_author EXCLUDE_FROM_ALL ../tools/pk6_probe_scene_author.cpp)
  target_link_libraries(pk6_probe_scene_author PRIVATE aether_editor aether_renderer aether_physics aether_ui)
  if(MINGW)
    target_compile_options(pk6_probe_scene_author PRIVATE -Wa,-mbig-obj)
  endif()
  # V-2: variante noturna da Vila (Hora do dia + Lua) para a prancha da noite.
  add_executable(pk5_post_scene_author EXCLUDE_FROM_ALL ../tools/pk5_post_scene_author.cpp)
  target_link_libraries(pk5_post_scene_author PRIVATE aether_editor aether_renderer aether_physics aether_ui)
  if(MINGW)
    target_compile_options(pk5_post_scene_author PRIVATE -Wa,-mbig-obj)
  endif()
  add_executable(g7_api_scene_author EXCLUDE_FROM_ALL ../tools/g7_api_scene_author.cpp)
  target_link_libraries(g7_api_scene_author PRIVATE aether_editor aether_renderer aether_physics aether_ui)
  if(MINGW)
    target_compile_options(g7_api_scene_author PRIVATE -Wa,-mbig-obj)
  endif()
  add_executable(v2_night_scene_author EXCLUDE_FROM_ALL ../tools/v2_night_scene_author.cpp)
  target_link_libraries(v2_night_scene_author PRIVATE aether_editor aether_renderer aether_physics aether_ui)
  if(MINGW)
    target_compile_options(v2_night_scene_author PRIVATE -Wa,-mbig-obj)
  endif()
  add_executable(g3c_lightmap_host_bake EXCLUDE_FROM_ALL ../tools/g3c_lightmap_host_bake.cpp)
  target_link_libraries(g3c_lightmap_host_bake PRIVATE aether_editor aether_renderer aether_physics aether_ui)
  if(MINGW)
    target_compile_options(g3c_lightmap_host_bake PRIVATE -Wa,-mbig-obj)
  endif()
  add_executable(g3c_lightmap_scene_author EXCLUDE_FROM_ALL ../tools/g3c_lightmap_scene_author.cpp)
  target_link_libraries(g3c_lightmap_scene_author PRIVATE aether_editor aether_renderer aether_physics aether_ui)
  if(MINGW)
    target_compile_options(g3c_lightmap_scene_author PRIVATE -Wa,-mbig-obj)
  endif()
  add_executable(sponza_scene_author EXCLUDE_FROM_ALL ../tools/sponza_scene_author.cpp)
  target_link_libraries(sponza_scene_author PRIVATE aether_editor aether_renderer aether_physics aether_ui)
  if(MINGW)
    target_compile_options(sponza_scene_author PRIVATE -Wa,-mbig-obj)
  endif()
  target_include_directories(aether_ui_preview PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_compile_definitions(aether_ui_preview PRIVATE
    AETHER_REPOSITORY_ROOT="${CMAKE_SOURCE_DIR}/..")
  target_link_libraries(aether_ui_preview PRIVATE aether_core aether_ui aether_editor
                        aether_renderer)

  add_executable(physics_overflow_probe
    ${CMAKE_SOURCE_DIR}/../tests/native/physics_overflow_probe.cpp
  )
  target_include_directories(physics_overflow_probe PRIVATE ${CMAKE_SOURCE_DIR}/../tests/native)
  target_link_libraries(physics_overflow_probe PRIVATE aether_core aether_physics)
endif()

# --- benchmark_physics2d*: harness A/B reproduzível do item 4.1.6 ---------
# Estes alvos ficam fora de NOT ANDROID para que os dois runners isolados
# também possam ser cross-compilados pelo NDK, enviados por ADB e medidos nos
# perfis móveis B/C. Não fazem parte da suíte de correção `aether_tests`.
set(AETHER_PHYSICS2D_BENCHMARK_SOURCE
  ${CMAKE_SOURCE_DIR}/../tests/native/benchmark_physics2d.cpp
)

add_executable(benchmark_physics2d ${AETHER_PHYSICS2D_BENCHMARK_SOURCE})
target_link_libraries(benchmark_physics2d PRIVATE aether_core aether_physics box2d::box2d)

add_executable(benchmark_physics2d_jolt ${AETHER_PHYSICS2D_BENCHMARK_SOURCE})
target_compile_definitions(benchmark_physics2d_jolt PRIVATE AETHER_BENCHMARK_JOLT_ONLY=1)
target_link_libraries(benchmark_physics2d_jolt PRIVATE aether_core aether_physics)

add_executable(benchmark_physics2d_box2d ${AETHER_PHYSICS2D_BENCHMARK_SOURCE})
target_compile_definitions(benchmark_physics2d_box2d PRIVATE AETHER_BENCHMARK_BOX2D_ONLY=1)
target_link_libraries(benchmark_physics2d_box2d PRIVATE box2d::box2d)

foreach(benchmark_target IN ITEMS
    benchmark_physics2d
    benchmark_physics2d_jolt
    benchmark_physics2d_box2d)
  target_compile_options(${benchmark_target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-O2>)
endforeach()

if(WIN32)
  target_link_libraries(benchmark_physics2d PRIVATE psapi)
  target_link_libraries(benchmark_physics2d_jolt PRIVATE psapi)
  target_link_libraries(benchmark_physics2d_box2d PRIVATE psapi)
endif()

if(NOT ANDROID)
  include(cmake/host_iteration.cmake)
endif()
