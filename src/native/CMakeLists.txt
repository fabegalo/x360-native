# Share shader semantics and packet/register services, never the Xenos executor.
# The command processor, guest memory, textures and pipeline workers are
# common; D3D12 is built on Windows and Vulkan wherever the SDK enables it, so
# the Vulkan backend can be developed on Linux and macOS too.
# The SDK generates shader headers for both Xenos and Native.
foreach(shader_target IN ITEMS rexgpu-xenos-spirv rexgpu-xenos-dxbc)
  if(TARGET ${shader_target})
    list(APPEND _native_shader_targets ${shader_target})
  endif()
endforeach()
set(_gpu ${X360_REXGLUE_DIR}/src/gpu/xenos)
add_library(rexgpu-native SHARED quality/settings.cpp quality/cadence.cpp commands/plugin.cpp commands/command_processor.cpp commands/packet_guard.cpp textures/texture.cpp textures/texture_load.cpp memory/guest_memory_mirror.cpp memory/lazy_guest_writes.cpp memory/scaled_resolve.cpp
    ${_gpu}/command_processor.cpp
    pipeline/pipeline_workers.cpp
    capture/capture_format.cpp capture/capture_backend.cpp
    # EDRAM format semantics shared by both backends (despite its directory).
    d3d12/edram_format.cpp
)
if(WIN32)
  target_sources(rexgpu-native PRIVATE d3d12/d3d12_scanout.cpp
      pipeline/shader_cache.cpp pipeline/pipeline_store.cpp d3d12/d3d12_render.cpp d3d12/d3d12_draw.cpp d3d12/d3d12_hybrid.cpp shaders/rectangle_shader.cpp shaders/point_shader.cpp d3d12/d3d12_resolve.cpp d3d12/d3d12_textures.cpp d3d12/d3d12_scaled.cpp
      ${_gpu}/pipeline/shader/dxbc.cpp ${_gpu}/pipeline/shader/dxbc_translator.cpp
      ${_gpu}/pipeline/shader/dxbc_translator_alu.cpp ${_gpu}/pipeline/shader/dxbc_translator_fetch.cpp
      ${_gpu}/pipeline/shader/dxbc_translator_memexport.cpp ${_gpu}/pipeline/shader/dxbc_translator_om.cpp
      ${_gpu}/host/d3d12/d3d12_cpu_descriptor_pool.cpp
      ${_gpu}/host/d3d12/d3d12_descriptor_heap_pool.cpp
      ${_gpu}/host/d3d12/d3d12_immediate_drawer.cpp
      ${_gpu}/host/d3d12/d3d12_presenter.cpp
      ${_gpu}/host/d3d12/d3d12_provider.cpp
      ${_gpu}/host/d3d12/d3d12_submission_tracker.cpp
      ${_gpu}/host/d3d12/d3d12_upload_buffer_pool.cpp
      ${_gpu}/host/d3d12/d3d12_objects.cpp
      ${X360_REXGLUE_DIR}/thirdparty/dxbc/DXBCChecksum.cpp)
  target_compile_definitions(rexgpu-native PRIVATE X360N_NATIVE_D3D12=1)
  target_link_libraries(rexgpu-native PRIVATE d3d12 dxgi dxguid d3dcompiler dxc-headers)
  file(READ ${CMAKE_CURRENT_SOURCE_DIR}/shaders/scanout.hlsl NATIVE_SCANOUT_HLSL)
  configure_file(shaders/scanout_source.h.in scanout_source.h @ONLY)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS shaders/scanout.hlsl)
elseif(NOT REXGLUE_USE_VULKAN)
  message(FATAL_ERROR "The Native renderer requires Vulkan outside Windows (REXGLUE_USE_VULKAN)")
endif()
target_link_libraries(rexgpu-native PRIVATE ${_native_shader_targets} ${X360N_SDK_LIBRARIES} rexgpu-xenos-base xxHash::xxhash)
rexglue_link_host_allocator(rexgpu-native)
target_include_directories(rexgpu-native PRIVATE ${X360_REXGLUE_DIR}/src)
target_include_directories(rexgpu-native PRIVATE ${X360_REXGLUE_DIR}/thirdparty/dxc/include)
target_compile_definitions(rexgpu-native PRIVATE REX_GPU_XENOS_STATIC)
target_include_directories(rexgpu-native PRIVATE ${X360_REXGLUE_DIR})
set_target_properties(rexgpu-native PROPERTIES DEBUG_POSTFIX d RELWITHDEBINFO_POSTFIX rd)
target_compile_options(rexgpu-native PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_compile_definitions(rexgpu-native PRIVATE REX_GPU_VALIDATE_PACKET=1)
if(REXGLUE_ENABLE_PERF_COUNTERS)
  # The SDK's directory definition does not reach this sibling plugin, including
  # consumers of the exported SDK. Keep guest-frame CSV collection consistent.
  target_compile_definitions(rexgpu-native PRIVATE REXGLUE_ENABLE_PERF_COUNTERS)
endif()
target_include_directories(rexgpu-native PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_include_directories(rexgpu-native PRIVATE ${X360_REXGLUE_DIR}/thirdparty/renderdoc)
if(REXGLUE_USE_VULKAN)
  target_compile_definitions(rexgpu-native PRIVATE X360N_NATIVE_VULKAN=1)
  # Native owns execution/resources; share only the guest shader translator.
  # Manual backend selection is explicit; launcher availability requires title validation.
  set(_native_vulkan_libraries rexgpu-xenos-spirv rex-vulkan-headers glslang::SPIRV glslang
      glslang-default-resource-limits)
  target_sources(rexgpu-native PRIVATE vulkan/vulkan_core.cpp vulkan/vulkan_scanout.cpp
      vulkan/vulkan_shader_cache.cpp vulkan/vulkan_render.cpp vulkan/vulkan_draw.cpp
      vulkan/vulkan_resolve.cpp vulkan/vulkan_textures.cpp vulkan/vulkan_scaled.cpp vulkan/vulkan_backend.cpp
      ${_gpu}/pipeline/shader/spirv_builder.cpp ${_gpu}/pipeline/shader/spirv.cpp
      ${_gpu}/pipeline/shader/spirv_translator.cpp ${_gpu}/pipeline/shader/spirv_translator_alu.cpp
      ${_gpu}/pipeline/shader/spirv_translator_fetch.cpp ${_gpu}/pipeline/shader/spirv_translator_memexport.cpp
      ${_gpu}/pipeline/shader/spirv_translator_rb.cpp)
  target_sources(rexgpu-native PRIVATE
      ${_gpu}/host/vulkan/linked_type_descriptor_set_allocator.cpp
      ${_gpu}/host/vulkan/vulkan_moltenvk.cpp
      ${_gpu}/host/vulkan/single_layout_descriptor_set_pool.cpp
      ${_gpu}/host/vulkan/ui_sampler.cpp
      ${_gpu}/host/vulkan/vulkan_device.cpp
      ${_gpu}/host/vulkan/vulkan_immediate_drawer.cpp
      ${_gpu}/host/vulkan/vulkan_instance.cpp
      ${_gpu}/host/vulkan/vulkan_mem_alloc.cpp
      ${_gpu}/host/vulkan/vulkan_presenter.cpp
      ${_gpu}/host/vulkan/vulkan_provider.cpp
      ${_gpu}/host/vulkan/vulkan_submission_tracker.cpp
      ${_gpu}/host/vulkan/vulkan_upload_buffer_pool.cpp
      ${_gpu}/host/vulkan/vulkan_objects.cpp)
  target_link_libraries(rexgpu-native PRIVATE ${_native_vulkan_libraries} rex-vma)
endif()
# Cold pipelines: N draws with distinct shaders in one submission; verifies
# every export. Also a benchmark (tests/native/probe_pairs.py --probe pipeline).
function(x360n_native_pipeline_probe api)
  if(NOT TARGET x360n_native_pipeline_probe)
    add_executable(x360n_native_pipeline_probe ../../tests/native/pipeline_probe.cpp)
    target_link_libraries(x360n_native_pipeline_probe PRIVATE ${_native_shader_targets} ${X360N_SDK_LIBRARIES})
    target_include_directories(x360n_native_pipeline_probe PRIVATE ${X360_REXGLUE_DIR}/src)
    x360n_stage_runtime_dlls(x360n_native_pipeline_probe PLUGIN_TARGETS rexgpu-native)
  endif()
  add_test(NAME native.pipeline-cold-${api} COMMAND x360n_native_pipeline_probe
      ${CMAKE_CURRENT_BINARY_DIR}/pipeline-cold-${api} ${api} 48)
  set_tests_properties(native.pipeline-cold-${api} PROPERTIES LABELS project TIMEOUT 180)
endfunction()
if(X360N_NATIVE_PLUGIN_ONLY)
  return()
endif()
# Frame capture replay and profiling without the title (see capture/frame_replay.h),
# linked with the plugin's sources like the perf probes.
get_target_property(_native_replay_sources rexgpu-native SOURCES)
get_target_property(_native_replay_includes rexgpu-native INCLUDE_DIRECTORIES)
get_target_property(_native_replay_defines rexgpu-native COMPILE_DEFINITIONS)
get_target_property(_native_replay_libraries rexgpu-native LINK_LIBRARIES)
add_executable(x360n_native_replay tools/replay_main.cpp capture/frame_replay.cpp ${_native_replay_sources})
target_include_directories(x360n_native_replay PRIVATE ${_native_replay_includes})
target_compile_definitions(x360n_native_replay PRIVATE ${_native_replay_defines})
target_link_libraries(x360n_native_replay PRIVATE ${_native_replay_libraries})
x360n_stage_runtime_dlls(x360n_native_replay)
add_executable(x360n_native_frame_probe ../../tests/native/frame_probe.cpp capture/capture_format.cpp)
target_link_libraries(x360n_native_frame_probe PRIVATE ${_native_shader_targets} ${X360N_SDK_LIBRARIES} rexgpu-xenos-base xxHash::xxhash)
target_include_directories(x360n_native_frame_probe PRIVATE "${X360_REXGLUE_DIR}/src")
target_compile_definitions(x360n_native_frame_probe PRIVATE REX_GPU_XENOS_STATIC)
set(_native_contract_plugins rexgpu-native)
foreach(api d3d12 vulkan)
  if(TARGET rexgpu-xenos-${api})
    list(APPEND _native_contract_plugins rexgpu-xenos-${api})
  endif()
endforeach()
x360n_stage_runtime_dlls(x360n_native_frame_probe PLUGIN_TARGETS ${_native_contract_plugins})
function(x360n_native_capture_replay api)
  add_test(NAME native.capture-replay-${api} COMMAND ${CMAKE_COMMAND}
      -DPROBE=$<TARGET_FILE:x360n_native_frame_probe> -DREPLAY=$<TARGET_FILE:x360n_native_replay>
      -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/capture-replay-${api} -DAPI=${api}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/native/capture_replay.cmake)
  set_tests_properties(native.capture-replay-${api} PROPERTIES LABELS project TIMEOUT 600)
  if(api STREQUAL "d3d12")
    # Software adapters that cannot run the contract (see capture_replay.cmake).
    set_tests_properties(native.capture-replay-${api} PROPERTIES SKIP_REGULAR_EXPRESSION "requires a hardware D3D12 adapter")
  endif()
endfunction()
function(x360n_edram_capacity api)
  add_test(NAME native.edram-capacity-${api} COMMAND ${CMAKE_COMMAND}
      -DPROBE=$<TARGET_FILE:x360n_native_frame_probe>
      -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/edram-capacity
      -DAPI=${api} -DXENOS=$<TARGET_EXISTS:rexgpu-xenos-${api}>
      -P ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/native/edram_capacity.cmake)
  set_tests_properties(native.edram-capacity-${api} PROPERTIES LABELS project TIMEOUT 600 RUN_SERIAL TRUE)
  if(api STREQUAL "d3d12")
    set_tests_properties(native.edram-capacity-${api} PROPERTIES
        SKIP_REGULAR_EXPRESSION "requires a hardware D3D12 adapter")
  endif()
endfunction()
function(x360n_scalar_precision api)
  set(backends native)
  if(TARGET rexgpu-xenos-${api})
    list(APPEND backends xenos)
  endif()
  foreach(backend IN LISTS backends)
    foreach(rounding default rtz)
      set(flags --precision)
      if(backend STREQUAL "xenos")
        list(APPEND flags --xenos)
      endif()
      if(rounding STREQUAL "rtz")
        list(APPEND flags --mulsc-rtz)
      endif()
      set(name native.scalar-precision-${backend}-${api}-${rounding})
      add_test(NAME ${name} COMMAND $<TARGET_FILE:x360n_native_memexport_probe>
          ${CMAKE_CURRENT_BINARY_DIR}/scalar-precision ${api} ${flags})
      set_tests_properties(${name} PROPERTIES LABELS project TIMEOUT 90 RUN_SERIAL TRUE)
    endforeach()
  endforeach()
endfunction()
function(x360n_minmax_blend api)
  set(name native.minmax-blend-${api})
  add_test(NAME ${name} COMMAND ${CMAKE_COMMAND}
      -DPROBE=$<TARGET_FILE:x360n_native_frame_probe>
      -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/minmax-blend-${api}
      -DAPI=${api} -DXENOS=$<TARGET_EXISTS:rexgpu-xenos-${api}> -DMINMAX_BLEND=ON
      -P ${CMAKE_SOURCE_DIR}/tests/native/edram_capacity.cmake)
  set_tests_properties(${name} PROPERTIES LABELS project TIMEOUT 240 RUN_SERIAL TRUE
      SKIP_REGULAR_EXPRESSION "requires a hardware D3D12 adapter")
endfunction()
function(x360n_texture_fetch api)
  if(TARGET rexgpu-xenos-${api})
    set(name native.scaled-3d-texture-${api})
    add_test(NAME ${name} COMMAND x360n_native_memexport_probe
        ${CMAKE_CURRENT_BINARY_DIR}/texture-fetch ${api} --scaled-3d --xenos)
    set_tests_properties(${name} PROPERTIES LABELS project TIMEOUT 90 RUN_SERIAL TRUE)
  endif()
  set(modes epsilon snap)
  if(api STREQUAL "d3d12")
    list(APPEND modes legacy-unorm8)
  endif()
  set(backends native)
  if(TARGET rexgpu-xenos-${api})
    list(APPEND backends xenos)
  endif()
  foreach(backend IN LISTS backends)
    foreach(mode IN LISTS modes)
      set(flags --textures)
      if(backend STREQUAL "xenos")
        list(APPEND flags --xenos)
      endif()
      if(mode STREQUAL "snap")
        list(APPEND flags --point-snap)
      elseif(mode STREQUAL "legacy-unorm8")
        list(APPEND flags --legacy-unorm8)
      endif()
      set(name native.texture-fetch-${backend}-${api}-${mode})
      add_test(NAME ${name} COMMAND x360n_native_memexport_probe
          ${CMAKE_CURRENT_BINARY_DIR}/texture-fetch ${api} ${flags})
      set_tests_properties(${name} PROPERTIES LABELS project TIMEOUT 75 RUN_SERIAL TRUE)
    endforeach()
  endforeach()
endfunction()
function(x360n_vertex_aliases api)
  set(name native.vertex-aliases-${api})
  add_test(NAME ${name} COMMAND ${CMAKE_COMMAND}
      -DPROBE=$<TARGET_FILE:x360n_native_frame_probe>
      -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/vertex-aliases-${api}
      -DAPI=${api} -DXENOS=$<TARGET_EXISTS:rexgpu-xenos-${api}> -DVERTEX_ALIASES=ON
      -P ${CMAKE_SOURCE_DIR}/tests/native/edram_capacity.cmake)
  set_tests_properties(${name} PROPERTIES LABELS project TIMEOUT 240 RUN_SERIAL TRUE
      SKIP_REGULAR_EXPRESSION "requires a hardware D3D12 adapter")
endfunction()
function(x360n_depth_bias api)
  set(name native.depth-bias-${api})
  add_test(NAME ${name} COMMAND ${CMAKE_COMMAND}
      -DPROBE=$<TARGET_FILE:x360n_native_frame_probe>
      -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/depth-bias-${api}
      -DAPI=${api} -DXENOS=$<TARGET_EXISTS:rexgpu-xenos-${api}>
      -P ${CMAKE_SOURCE_DIR}/tests/native/depth_bias.cmake)
  set_tests_properties(${name} PROPERTIES LABELS project TIMEOUT 900 RUN_SERIAL TRUE)
endfunction()
function(x360n_lazy_access api)
  set(name native.lazy-access-${api})
  add_test(NAME ${name} COMMAND ${CMAKE_COMMAND}
      -DPROBE=$<TARGET_FILE:x360n_native_frame_probe>
      -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/lazy-access-${api} -DAPI=${api}
      -P ${CMAKE_SOURCE_DIR}/tests/native/lazy_access.cmake)
  set_tests_properties(${name} PROPERTIES LABELS project TIMEOUT 300 RUN_SERIAL TRUE)
endfunction()
# A triangle fan reads indices resolved earlier in the frame, before any guest sync.
function(x360n_resolved_indices api)
  set(name native.resolved-indices-${api})
  foreach(lazy false true)
    set(variant ${name})
    if(lazy)
      string(APPEND variant -lazy)
    endif()
    add_test(NAME ${variant} COMMAND x360n_native_frame_probe
        ${CMAKE_CURRENT_BINARY_DIR}/resolved-indices-${lazy} ${api} 6 --resolved-indices
        native_lazy_resolve=${lazy})
    set_tests_properties(${variant} PROPERTIES LABELS project TIMEOUT 90 RUN_SERIAL TRUE)
  endforeach()
  if(TARGET rexgpu-xenos-${api})
    # Fans are converted on the CPU everywhere, so both Xenos command processors read the indices.
    add_test(NAME ${name}-xenos COMMAND x360n_native_frame_probe
        ${CMAKE_CURRENT_BINARY_DIR}/resolved-indices-xenos ${api} 6 --xenos --resolved-indices
        gpu.xenos.readback_resolve=full gpu.xenos.readback_resolve_watch_fallback=0
        gpu.xenos.force_convert_triangle_fans_to_lists=true gpu.xenos.async_shader_compilation=false)
    set_tests_properties(${name}-xenos PROPERTIES LABELS project TIMEOUT 90 RUN_SERIAL TRUE)
  endif()
endfunction()
function(x360n_depth_alias api)
  if(NOT TARGET rexgpu-xenos-${api})
    return()
  endif()
  if(api STREQUAL "d3d12")
    set(paths rov rtv)
  else()
    set(paths fsi fbo)
  endif()
  foreach(path IN LISTS paths)
    set(name native.depth-alias-${api}-${path})
    add_test(NAME ${name} COMMAND x360n_native_frame_probe
        ${CMAKE_CURRENT_BINARY_DIR}/depth-alias ${api} 7 --xenos --depth-alias
        gpu.xenos.readback_resolve=full gpu.xenos.readback_resolve_watch_fallback=0
        gpu.xenos.async_shader_compilation=false gpu.${api}.render_target_path=${path})
    set_tests_properties(${name} PROPERTIES LABELS project TIMEOUT 90 RUN_SERIAL TRUE)
  endforeach()
endfunction()
if(WIN32)
  x360n_native_capture_replay(d3d12)
  x360n_edram_capacity(d3d12)
  x360n_scalar_precision(d3d12)
  x360n_minmax_blend(d3d12)
  x360n_texture_fetch(d3d12)
  x360n_vertex_aliases(d3d12)
  x360n_depth_bias(d3d12)
  x360n_lazy_access(d3d12)
  x360n_depth_alias(d3d12)
  x360n_resolved_indices(d3d12)
  if(TARGET rexgpu-xenos-d3d12)
    foreach(capacity standard extended)
      set(cache_test native.pipeline-cache-d3d12)
      if(capacity STREQUAL "extended")
        string(APPEND cache_test -extended)
      endif()
      add_test(NAME ${cache_test} COMMAND ${CMAKE_COMMAND}
          -DPROBE=$<TARGET_FILE:x360n_native_frame_probe>
          -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/pipeline-cache-${capacity}
          -DCAPACITY=${capacity}
          -P ${CMAKE_SOURCE_DIR}/tests/native/pipeline_cache.cmake)
      set_tests_properties(${cache_test} PROPERTIES LABELS project
          TIMEOUT 180 RUN_SERIAL TRUE
          SKIP_REGULAR_EXPRESSION "requires a hardware D3D12 adapter")
    endforeach()
  endif()
endif()
if(REXGLUE_USE_VULKAN)
  x360n_native_capture_replay(vulkan)
  x360n_edram_capacity(vulkan)
  x360n_scalar_precision(vulkan)
  x360n_minmax_blend(vulkan)
  x360n_texture_fetch(vulkan)
  x360n_vertex_aliases(vulkan)
  x360n_depth_bias(vulkan)
  x360n_lazy_access(vulkan)
  x360n_depth_alias(vulkan)
  x360n_resolved_indices(vulkan)
endif()
if(NOT WIN32)
  # Headless Vulkan components; the remaining probes use D3D12/DXGI and Win32.
  if(REXGLUE_USE_VULKAN)
    add_executable(x360n_native_vulkan_probe ../../tests/native/vulkan_probe.cpp
        quality/settings.cpp pipeline/pipeline_workers.cpp
        vulkan/vulkan_core.cpp vulkan/vulkan_scanout.cpp)
    target_include_directories(x360n_native_vulkan_probe PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${X360_REXGLUE_DIR}/thirdparty/renderdoc)
    target_link_libraries(x360n_native_vulkan_probe PRIVATE ${X360N_SDK_LIBRARIES} ${_native_vulkan_libraries})
  target_include_directories(x360n_native_vulkan_probe PRIVATE ${X360_REXGLUE_DIR}/src)
  get_target_property(_probe_vk_host rexgpu-native SOURCES)
  list(FILTER _probe_vk_host INCLUDE REGEX "/host/vulkan/")
  target_sources(x360n_native_vulkan_probe PRIVATE ${_probe_vk_host}
      ${_gpu}/null/null_xenos_graphics_driver.cpp ${_gpu}/null/null_command_processor.cpp)
  target_compile_definitions(x360n_native_vulkan_probe PRIVATE REX_GPU_XENOS_STATIC)
  target_link_libraries(x360n_native_vulkan_probe PRIVATE rexcodegen rexgpu-xenos-base rex-vma)
    x360n_stage_runtime_dlls(x360n_native_vulkan_probe)
    add_test(NAME native.vulkan-components COMMAND x360n_native_vulkan_probe
        ${CMAKE_CURRENT_BINARY_DIR}/vulkan-components)
    set_tests_properties(native.vulkan-components PROPERTIES LABELS project TIMEOUT 60)
    # The same real-plugin contracts the Windows build runs for Vulkan.
    add_executable(x360n_native_memexport_probe ../../tests/native/memexport_probe.cpp memory/guest_memory_mirror.cpp)
    target_link_libraries(x360n_native_memexport_probe PRIVATE ${X360N_SDK_LIBRARIES})
    x360n_stage_runtime_dlls(x360n_native_memexport_probe PLUGIN_TARGETS ${_native_contract_plugins})
    add_test(NAME sdkcheck.Native-MEMEXPORT-vulkan COMMAND x360n_native_memexport_probe
        ${CMAKE_CURRENT_BINARY_DIR}/memexport-vulkan vulkan)
    set_tests_properties(sdkcheck.Native-MEMEXPORT-vulkan PROPERTIES LABELS project TIMEOUT 90)
    add_executable(x360n_native_occlusion_probe ../../tests/native/occlusion_probe.cpp)
    target_link_libraries(x360n_native_occlusion_probe PRIVATE ${X360N_SDK_LIBRARIES})
    x360n_stage_runtime_dlls(x360n_native_occlusion_probe PLUGIN_TARGETS rexgpu-native)
    add_test(NAME sdkcheck.Native-FSI-sample-counts COMMAND x360n_native_occlusion_probe
        ${CMAKE_CURRENT_BINARY_DIR}/occlusion-probe-vulkan vulkan)
    set_tests_properties(sdkcheck.Native-FSI-sample-counts PROPERTIES LABELS project TIMEOUT 60)
    x360n_native_pipeline_probe(vulkan)
  endif()
  return()
endif()
# Opt-in headless benchmarks of the real implementations, with internal C++
# classes linked locally rather than enlarging the GPU plugin's public ABI.
get_target_property(_native_perf_sources rexgpu-native SOURCES)
get_target_property(_native_perf_includes rexgpu-native INCLUDE_DIRECTORIES)
get_target_property(_native_perf_defines rexgpu-native COMPILE_DEFINITIONS)
get_target_property(_native_perf_libraries rexgpu-native LINK_LIBRARIES)
add_executable(x360n_native_d3d12_perf_probe EXCLUDE_FROM_ALL ../../tests/native/d3d12_perf_probe.cpp ${_native_perf_sources})
target_include_directories(x360n_native_d3d12_perf_probe PRIVATE ${_native_perf_includes})
target_compile_definitions(x360n_native_d3d12_perf_probe PRIVATE ${_native_perf_defines})
target_link_libraries(x360n_native_d3d12_perf_probe PRIVATE ${_native_perf_libraries})
x360n_stage_runtime_dlls(x360n_native_d3d12_perf_probe)
if(REXGLUE_USE_VULKAN)
  add_executable(x360n_native_perf_probe EXCLUDE_FROM_ALL ../../tests/native/perf_probe.cpp ${_native_perf_sources})
  target_include_directories(x360n_native_perf_probe PRIVATE ${_native_perf_includes})
  target_compile_definitions(x360n_native_perf_probe PRIVATE ${_native_perf_defines})
  target_link_libraries(x360n_native_perf_probe PRIVATE ${_native_perf_libraries})
  x360n_stage_runtime_dlls(x360n_native_perf_probe)
endif()
add_executable(x360n_native_probe ../../tests/native/probe.cpp)
target_compile_definitions(x360n_native_probe PRIVATE REX_GPU_XENOS_STATIC
    X360N_PROBE_HAS_VULKAN=$<BOOL:${REXGLUE_USE_VULKAN}>)
if(REXGLUE_USE_VULKAN)
  target_link_libraries(x360n_native_probe PRIVATE ${_native_shader_targets} rex-vulkan-headers)
endif()
# The probe includes the SDK's Vulkan provider, whose headers include renderdoc_app.h.
target_include_directories(x360n_native_probe PRIVATE ${X360_REXGLUE_DIR}/thirdparty/renderdoc ${X360_REXGLUE_DIR}/src)
target_link_libraries(x360n_native_probe PRIVATE ${X360N_SDK_LIBRARIES} rexgpu-xenos-base windowscodecs ole32 d3d12 dxc-headers)
target_include_directories(x360n_native_probe PRIVATE ${X360_REXGLUE_DIR}/thirdparty/dxc/include)
x360n_stage_runtime_dlls(x360n_native_probe PLUGIN_TARGETS rexgpu-native rexgpu-xenos)
add_executable(x360n_native_occlusion_probe ../../tests/native/occlusion_probe.cpp)
target_link_libraries(x360n_native_occlusion_probe PRIVATE ${X360N_SDK_LIBRARIES} d3d12)
x360n_stage_runtime_dlls(x360n_native_occlusion_probe PLUGIN_TARGETS rexgpu-native)
add_test(NAME sdkcheck.Native-ROV-sample-counts COMMAND x360n_native_occlusion_probe
    ${CMAKE_CURRENT_BINARY_DIR}/occlusion-probe)
set_tests_properties(sdkcheck.Native-ROV-sample-counts PROPERTIES LABELS project TIMEOUT 60)
add_executable(x360n_native_memexport_probe ../../tests/native/memexport_probe.cpp memory/guest_memory_mirror.cpp)
target_link_libraries(x360n_native_memexport_probe PRIVATE ${X360N_SDK_LIBRARIES} d3d12)
x360n_stage_runtime_dlls(x360n_native_memexport_probe PLUGIN_TARGETS ${_native_contract_plugins})
add_test(NAME sdkcheck.Native-MEMEXPORT-d3d12 COMMAND x360n_native_memexport_probe
    ${CMAKE_CURRENT_BINARY_DIR}/memexport-d3d12 d3d12)
set_tests_properties(sdkcheck.Native-MEMEXPORT-d3d12 PROPERTIES LABELS project TIMEOUT 90)
x360n_native_pipeline_probe(d3d12)
if(REXGLUE_USE_VULKAN)
  x360n_native_pipeline_probe(vulkan)
endif()
if(REXGLUE_USE_VULKAN)
  add_test(NAME sdkcheck.Native-MEMEXPORT-vulkan COMMAND x360n_native_memexport_probe
      ${CMAKE_CURRENT_BINARY_DIR}/memexport-vulkan vulkan)
  set_tests_properties(sdkcheck.Native-MEMEXPORT-vulkan PROPERTIES LABELS project TIMEOUT 90)
  add_test(NAME sdkcheck.Native-FSI-sample-counts COMMAND x360n_native_occlusion_probe
      ${CMAKE_CURRENT_BINARY_DIR}/occlusion-probe-vulkan vulkan)
  set_tests_properties(sdkcheck.Native-FSI-sample-counts PROPERTIES LABELS project TIMEOUT 60)
  add_executable(x360n_native_vulkan_probe ../../tests/native/vulkan_probe.cpp
        quality/settings.cpp pipeline/pipeline_workers.cpp
      vulkan/vulkan_core.cpp vulkan/vulkan_scanout.cpp)
  target_include_directories(x360n_native_vulkan_probe PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR} ${X360_REXGLUE_DIR}/thirdparty/renderdoc)
  target_link_libraries(x360n_native_vulkan_probe PRIVATE ${X360N_SDK_LIBRARIES} ${_native_vulkan_libraries})
  target_include_directories(x360n_native_vulkan_probe PRIVATE ${X360_REXGLUE_DIR}/src)
  get_target_property(_probe_vk_host rexgpu-native SOURCES)
  list(FILTER _probe_vk_host INCLUDE REGEX "/host/vulkan/")
  target_sources(x360n_native_vulkan_probe PRIVATE ${_probe_vk_host}
      ${_gpu}/null/null_xenos_graphics_driver.cpp ${_gpu}/null/null_command_processor.cpp)
  target_compile_definitions(x360n_native_vulkan_probe PRIVATE REX_GPU_XENOS_STATIC)
  target_link_libraries(x360n_native_vulkan_probe PRIVATE rexcodegen rexgpu-xenos-base rex-vma)
  x360n_stage_runtime_dlls(x360n_native_vulkan_probe)
  add_test(NAME native.vulkan-components COMMAND x360n_native_vulkan_probe
      ${CMAKE_CURRENT_BINARY_DIR}/vulkan-components)
  set_tests_properties(native.vulkan-components PROPERTIES LABELS project TIMEOUT 60)
endif()
if(TARGET Catch2::Catch2WithMain)
  add_executable(x360n_native_tests ../../tests/native/texture_test.cpp ../../tests/native/cadence_test.cpp quality/cadence.cpp ../../tests/native/packet_test.cpp ../../tests/native/rectangle_test.cpp ../../tests/native/point_test.cpp ../../tests/native/texture_load_test.cpp textures/texture.cpp textures/texture_load.cpp ../../tests/native/scaled_resolve_test.cpp memory/guest_memory_mirror.cpp memory/scaled_resolve.cpp commands/packet_guard.cpp shaders/rectangle_shader.cpp shaders/point_shader.cpp ${_gpu}/draw_state.cpp ${X360_REXGLUE_DIR}/src/xenos/register_file.cpp ${X360_REXGLUE_DIR}/src/xenos/register.cpp ${_gpu}/xenos_settings.h ${X360_REXGLUE_DIR}/thirdparty/dxbc/DXBCChecksum.cpp)
  target_include_directories(x360n_native_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${X360_REXGLUE_DIR} ${X360_REXGLUE_DIR}/thirdparty/renderdoc)
  target_link_libraries(x360n_native_tests PRIVATE ${_native_shader_targets} ${X360N_SDK_LIBRARIES} Catch2::Catch2WithMain d3d12 d3dcompiler)
  target_sources(x360n_native_tests PRIVATE ../../tests/native/pipeline_store_test.cpp pipeline/pipeline_store.cpp)
  target_sources(x360n_native_tests PRIVATE ../../tests/native/occlusion_test.cpp)
  target_sources(x360n_native_tests PRIVATE ../../tests/native/physical_write_test.cpp)
  target_link_libraries(x360n_native_tests PRIVATE xxHash::xxhash)
  x360n_stage_runtime_dlls(x360n_native_tests)
  add_test(NAME native.texture COMMAND x360n_native_tests ~[native-packet])
  # Includes exhaustive GPU/CPU texture comparisons, also in unoptimized Debug.
  set_tests_properties(native.texture PROPERTIES LABELS project TIMEOUT 180)
  add_test(NAME native.packet-payload COMMAND x360n_native_tests [native-packet])
  set_tests_properties(native.packet-payload PROPERTIES LABELS project TIMEOUT 30)
  add_test(NAME native.occlusion-contract COMMAND x360n_native_tests [native-zpd])
  set_tests_properties(native.occlusion-contract PROPERTIES LABELS project TIMEOUT 30)
  add_test(NAME native.physical-write-aliases COMMAND x360n_native_tests [native-memory])
  set_tests_properties(native.physical-write-aliases PROPERTIES LABELS project TIMEOUT 30)
  add_test(NAME native.abi COMMAND x360n_native_probe native ${CMAKE_CURRENT_BINARY_DIR}/abi-probe --abi)
  set_tests_properties(native.abi PROPERTIES LABELS project TIMEOUT 20)
  # D1OVL plane composed before gamma, programmed directly and through VdSwap's
  # system command buffer (PM4_XE_SYSTEM_COMMANDS), against computed pixels.
  set(_overlay_backends native xenos:d3d12)
  if(REXGLUE_USE_VULKAN)
    list(APPEND _overlay_backends xenos:vulkan)
  endif()
  foreach(_backend IN LISTS _overlay_backends)
    string(REPLACE ":" "-" _dir "${_backend}")
    foreach(_mode overlay overlay-system)
      add_test(NAME native.${_mode}-${_dir} COMMAND x360n_native_probe ${_backend}
          ${CMAKE_CURRENT_BINARY_DIR}/${_mode}-${_dir} --${_mode})
      set_tests_properties(native.${_mode}-${_dir} PROPERTIES LABELS project TIMEOUT 60)
    endforeach()
  endforeach()
  add_test(NAME sdkcheck.Native-packet-guard COMMAND ${CMAKE_COMMAND}
      -DPROBE=$<TARGET_FILE:x360n_native_probe> -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/guard-probe
      -P ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/native/reject_packet.cmake)
  set_tests_properties(sdkcheck.Native-packet-guard PROPERTIES LABELS project TIMEOUT 25)
  # Patches 0077 (D3D12) and 0145 (Vulkan): a synthetic draw whose invalid vertex
  # fetch p0 predicates out is issued; the same fetch made active is rejected.
  set(_fetch_apis d3d12)
  if(REXGLUE_USE_VULKAN)
    list(APPEND _fetch_apis vulkan)
  endif()
  foreach(_api IN LISTS _fetch_apis)
    string(REPLACE "d3d12" "D3D12" _name "${_api}")
    string(REPLACE "vulkan" "Vulkan" _name "${_name}")
    add_test(NAME sdkcheck.${_name}-predicated-vertex-fetch COMMAND x360n_native_probe xenos:${_api}
        ${CMAKE_CURRENT_BINARY_DIR}/predicated-fetch-${_api} --predicated-fetch)
    set_tests_properties(sdkcheck.${_name}-predicated-vertex-fetch PROPERTIES LABELS project TIMEOUT 60)
  endforeach()
  if(REXGLUE_USE_VULKAN)
    add_test(NAME sdkcheck.Vulkan-driver-pipeline-cache COMMAND x360n_native_probe xenos:vulkan
        ${CMAKE_CURRENT_BINARY_DIR}/driver-pipeline-cache --pipeline-driver-cache)
    set_tests_properties(sdkcheck.Vulkan-driver-pipeline-cache PROPERTIES LABELS project TIMEOUT 60)
  endif()
  # Patch 0142: non-memexport Xenos draws must not wait for the cvar registry lock.
  # native.edram-barriers: Native EDRAM barriers only on ROV layout changes.
  # Replays a retained draw from local evidence (user content, not distributed), so
  # the checks exist only where that snapshot does.
  set(X360N_DRAW_SNAPSHOT "${CMAKE_SOURCE_DIR}/.local/evidence/validation/native-n4/isolated-draw"
      CACHE PATH "Retained draw snapshot for the Xenos draw probes")
  if(EXISTS "${X360N_DRAW_SNAPSHOT}/draw.txt")
    set(_xenos_apis d3d12)
    if(REXGLUE_USE_VULKAN)
      list(APPEND _xenos_apis vulkan)
    endif()
    foreach(_api IN LISTS _xenos_apis)
      string(REPLACE "d3d12" "D3D12" _name "${_api}")
      string(REPLACE "vulkan" "Vulkan" _name "${_name}")
      add_test(NAME sdkcheck.${_name}-draw-registry-lock COMMAND x360n_native_probe xenos:${_api}
          ${CMAKE_CURRENT_BINARY_DIR}/registry-lock-${_api} --draw-registry-locked ${X360N_DRAW_SNAPSHOT})
      set_tests_properties(sdkcheck.${_name}-draw-registry-lock PROPERTIES LABELS project TIMEOUT 60)
    endforeach()
    add_test(NAME native.edram-barriers COMMAND ${CMAKE_COMMAND} -DPROBE=$<TARGET_FILE:x360n_native_probe>
        -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/edram-barriers -DSNAPSHOT=${X360N_DRAW_SNAPSHOT}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/native/edram_barriers.cmake)
    set_tests_properties(native.edram-barriers PROPERTIES LABELS project TIMEOUT 150)
    # Patch 0144: a system command buffer's fence is visible only after its resolves.
    add_test(NAME sdkcheck.Native-system-commands COMMAND x360n_native_probe native
        ${CMAKE_CURRENT_BINARY_DIR}/system-resolve --draw-system-resolve ${X360N_DRAW_SNAPSHOT})
    set_tests_properties(sdkcheck.Native-system-commands PROPERTIES LABELS project TIMEOUT 60)
    if(REXGLUE_USE_VULKAN)
      add_test(NAME sdkcheck.Vulkan-texture-exp-adjust COMMAND ${CMAKE_COMMAND}
          -DPROBE=$<TARGET_FILE:x360n_native_probe> -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/api-capture
          -DSNAPSHOT=${X360N_DRAW_SNAPSHOT} -P ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/native/api_capture_match.cmake)
      set_tests_properties(sdkcheck.Vulkan-texture-exp-adjust PROPERTIES LABELS project TIMEOUT 150)
    endif()
  endif()
endif()

foreach(_probe x360n_native_memexport_probe x360n_native_occlusion_probe)
  if(TARGET ${_probe})
    target_include_directories(${_probe} PRIVATE ${X360_REXGLUE_DIR}/src)
  endif()
endforeach()
