cmake_minimum_required(VERSION 3.20)
project(LayraPS5)

# LayraPS5 keeps every generated build artifact inside its own source tree.
# Refuse to configure a build directory somewhere else on the machine.
file(REAL_PATH "${CMAKE_BINARY_DIR}" LAYRA_BUILD_DIR_REAL)
file(REAL_PATH "${CMAKE_SOURCE_DIR}" LAYRA_SOURCE_DIR_REAL)
cmake_path(IS_PREFIX LAYRA_SOURCE_DIR_REAL "${LAYRA_BUILD_DIR_REAL}" NORMALIZE LAYRA_BUILD_INSIDE)
if(NOT LAYRA_BUILD_INSIDE)
    message(FATAL_ERROR
        "LayraPS5 builds must stay inside ${LAYRA_SOURCE_DIR_REAL} "
        "(requested build directory: ${LAYRA_BUILD_DIR_REAL}).")
endif()

# No install rules exist yet, but keep the default destination local too.
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "${CMAKE_SOURCE_DIR}/dist" CACHE PATH
        "LayraPS5 install destination (inside the project)" FORCE)
endif()

if(WIN32 AND MSVC)
    enable_language(ASM_MASM)
endif()

include(CTest)
include(FetchContent)

# Guest graphics uses the installed Vulkan loader and headers. The shader
# translator emits SPIR-V directly; glslang is not used for guest shaders.
find_package(Vulkan REQUIRED)

# Pinned source revisions. Zydis v4.1.1 includes its Zycore submodule; AsmJit
# currently publishes a rolling source tree, so pin its exact commit as well.
set(ZYDIS_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_MAN OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZYDIS_FEATURE_ENCODER OFF CACHE BOOL "" FORCE)
set(ZYDIS_FEATURE_FORMATTER ON CACHE BOOL "" FORCE)
set(ZYDIS_FEATURE_AVX512 OFF CACHE BOOL "" FORCE)
set(ZYDIS_FEATURE_KNC OFF CACHE BOOL "" FORCE)
set(ZYDIS_FEATURE_SEGMENT ON CACHE BOOL "" FORCE)
set(ASMJIT_STATIC ON CACHE BOOL "" FORCE)
set(ASMJIT_TEST OFF CACHE BOOL "" FORCE)
set(ASMJIT_NO_CUSTOM_FLAGS ON CACHE BOOL "" FORCE)

FetchContent_Declare(zydis
    GIT_REPOSITORY https://github.com/zyantific/zydis.git
    GIT_TAG a2278f1d254e492f6a6b39f6cb5d1f5d515659dc
    GIT_SHALLOW FALSE
    GIT_SUBMODULES dependencies/zycore
    GIT_SUBMODULES_RECURSE TRUE
)
FetchContent_Declare(asmjit
    GIT_REPOSITORY https://github.com/asmjit/asmjit.git
    GIT_TAG c5e044a02494a0f01c2399940b7cd50e59880d67
    GIT_SHALLOW FALSE
)
FetchContent_MakeAvailable(zydis asmjit)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Source files
set(SOURCES
    src/main.cpp
    src/core/loader/self_image.cpp
    src/core/loader/guest_module.cpp
    src/core/loader/module_registry.cpp
    src/core/loader/guest_tls.cpp
    src/core/loader/self_loader.cpp
    src/core/loader/image_probe.cpp
    src/core/loader/param_loader.cpp
    src/core/library/game_library_scanner.cpp
    src/core/memory/virtual_memory.cpp
    src/core/gpu/agc/agc_packet.cpp
    src/core/gpu/agc/agc_state.cpp
    src/core/gpu/agc/agc_command_processor.cpp
    src/core/gpu/vertex/vertex_input.cpp
    src/core/gpu/texture/texture_descriptor.cpp
    src/core/gpu/buffer/buffer_descriptor.cpp
    src/core/gpu/shader/gcn_decoder.cpp
    src/core/gpu/shader/spirv_builder.cpp
    src/core/gpu/shader/shader_translator.cpp
    src/core/gpu/gpu_memory.cpp
    src/core/gpu/gpu_executor.cpp
    src/core/gpu/gpu_service.cpp
    src/core/audio/audio_out_service.cpp
    src/core/pad/pad_service.cpp
    src/core/gpu/vulkan/vulkan_context.cpp
    src/core/gpu/vulkan/offscreen_target.cpp
    src/core/gpu/vulkan/pipeline_cache.cpp
    src/core/runtime/layra_runtime.cpp
    src/core/runtime/runtime_execution.cpp
    src/core/runtime/diagnostic_runner.cpp
    src/core/diagnostics/session_trace.cpp
    src/core/diagnostics/execution_recorder.cpp
    src/core/diagnostics/xref_scanner.cpp
    src/core/cpu/cpu_dispatcher.cpp
    src/core/cpu/cpu_backend.cpp
    src/core/cpu/direct_execution_backend.cpp
    src/core/cpu/recompiler/instruction_decoder.cpp
    src/core/cpu/recompiler/block_translator.cpp
    src/core/cpu/recompiler/code_emitter.cpp
            src/core/cpu/guest_cpuid.cpp
    src/core/cpu/recompiler/code_cache.cpp
    src/core/cpu/recompiler/recompiler_backend.cpp
    src/hle/cpu_context.cpp
    src/hle/module_manager.cpp
    src/hle/filesystem.cpp
    src/libs/kernel/kernel_exports.cpp
    src/hle/guest_thread_execution.cpp
    src/hle/guest_exception_handlers.cpp
    src/libs/kernel/kernel_file_exports.cpp
    src/libs/kernel/guest_filesystem.cpp
    src/libs/libc_internal/libc_internal_exports.cpp
    src/libs/libc_stdio/libc_stdio_exports.cpp
    src/libs/pad/pad_exports.cpp
    src/libs/video_out/video_out_exports.cpp
    src/libs/agc/agc_exports.cpp
    src/libs/audio/audio_out_exports.cpp
    src/libs/gpu/gpu_exports.cpp
    src/libs/user_service/user_service_exports.cpp
    src/libs/system_service/system_service_exports.cpp
    src/libs/stubs/game_service_stubs.cpp
    src/gui/main_window.cpp
    src/gui/ps5_ui.cpp
    src/gui/image_loader.cpp
    src/logging/log.cpp
)

# ImGui Source files
set(IMGUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/lib/imgui")
set(IMGUI_SOURCES
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_demo.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_sdl3.cpp
    ${IMGUI_DIR}/backends/imgui_impl_sdlrenderer3.cpp
)

# Executable
add_executable(LayraPS5 ${SOURCES} ${IMGUI_SOURCES})
if(WIN32 AND MSVC)
    target_sources(LayraPS5 PRIVATE native_tls_probe.asm)
endif()

# Include directories
target_include_directories(LayraPS5 PRIVATE
    src
    ${IMGUI_DIR}
    ${IMGUI_DIR}/backends
    lib/json
)

# SDL3
set(SDL3_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/lib/SDL3/include")
set(SDL3_LIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/lib/SDL3/x64")
target_include_directories(LayraPS5 PRIVATE ${SDL3_INCLUDE_DIR})
target_link_directories(LayraPS5 PRIVATE ${SDL3_LIB_DIR})
target_link_libraries(LayraPS5 PRIVATE SDL3)
target_link_libraries(LayraPS5 PRIVATE Zydis asmjit::asmjit Vulkan::Vulkan)

# MSVC specific settings
if(MSVC)
    target_compile_options(LayraPS5 PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:/W4>
        $<$<COMPILE_LANGUAGE:CXX>:/WX->
    )
endif()

# Post-build step to copy SDL3.dll to the output directory
add_custom_command(TARGET LayraPS5 POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_CURRENT_SOURCE_DIR}/lib/SDL3/x64/SDL3.dll"
    "$<TARGET_FILE_DIR:LayraPS5>"
)

if(BUILD_TESTING)
    add_executable(LayraPS5LoaderTests
        tests/loader_validation_tests.cpp
        src/core/loader/self_loader.cpp
        src/core/loader/image_probe.cpp
        src/core/loader/guest_module.cpp
    src/core/loader/module_registry.cpp
        src/core/loader/guest_tls.cpp
        src/core/loader/param_loader.cpp
        src/core/memory/virtual_memory.cpp
        src/core/runtime/layra_runtime.cpp
        src/core/runtime/runtime_execution.cpp
        src/core/gpu/agc/agc_packet.cpp
        src/core/gpu/agc/agc_state.cpp
        src/core/gpu/agc/agc_command_processor.cpp
        src/core/gpu/vertex/vertex_input.cpp
        src/core/gpu/texture/texture_descriptor.cpp
    src/core/gpu/buffer/buffer_descriptor.cpp
        src/core/gpu/shader/gcn_decoder.cpp
        src/core/gpu/shader/spirv_builder.cpp
        src/core/gpu/shader/shader_translator.cpp
        src/core/gpu/gpu_memory.cpp
        src/core/gpu/gpu_executor.cpp
        src/core/gpu/gpu_service.cpp
        src/core/gpu/vulkan/vulkan_context.cpp
        src/core/gpu/vulkan/offscreen_target.cpp
        src/core/gpu/vulkan/pipeline_cache.cpp
        src/libs/kernel/kernel_exports.cpp
        src/hle/guest_thread_execution.cpp
    src/hle/guest_exception_handlers.cpp
        src/libs/kernel/kernel_file_exports.cpp
        src/libs/kernel/guest_filesystem.cpp
        src/libs/libc_internal/libc_internal_exports.cpp
        src/libs/stubs/game_service_stubs.cpp
        src/libs/video_out/video_out_exports.cpp
        src/libs/agc/agc_exports.cpp
        src/libs/gpu/gpu_exports.cpp
        src/logging/log.cpp
    )
    target_sources(LayraPS5LoaderTests PRIVATE
        tests/pthread_guest_tests.cpp
        src/core/audio/audio_out_service.cpp
        src/core/pad/pad_service.cpp
        src/libs/audio/audio_out_exports.cpp
        src/libs/pad/pad_exports.cpp
    )
    target_link_libraries(LayraPS5LoaderTests PRIVATE Vulkan::Vulkan)
    target_include_directories(LayraPS5LoaderTests PRIVATE src src/core)
    if(WIN32)
        target_sources(LayraPS5LoaderTests PRIVATE
            src/core/cpu/cpu_dispatcher.cpp
            src/core/cpu/cpu_backend.cpp
            src/core/cpu/direct_execution_backend.cpp
            src/core/cpu/recompiler/instruction_decoder.cpp
            src/core/cpu/recompiler/block_translator.cpp
            src/core/cpu/recompiler/code_emitter.cpp
            src/core/cpu/guest_cpuid.cpp
            src/core/cpu/recompiler/code_cache.cpp
            src/core/cpu/recompiler/recompiler_backend.cpp
            native_tls_probe.asm
        )
        target_link_libraries(LayraPS5LoaderTests PRIVATE Zydis asmjit::asmjit)
        if(MSVC)
            target_sources(LayraPS5LoaderTests PRIVATE tests/host_register_probe.asm)
        endif()
    endif()
    target_include_directories(LayraPS5LoaderTests PRIVATE
        src
        lib/json
    )
    if(MSVC)
        target_compile_options(LayraPS5LoaderTests PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:/W4>
            $<$<COMPILE_LANGUAGE:CXX>:/WX->
        )
    endif()
    add_test(NAME LayraPS5LoaderTests COMMAND LayraPS5LoaderTests)

    add_executable(LayraPS5DiagnosticsTests
        tests/diagnostics_tests.cpp
        src/core/diagnostics/session_trace.cpp
        src/core/diagnostics/execution_recorder.cpp
        src/core/diagnostics/xref_scanner.cpp
        src/core/runtime/diagnostic_runner.cpp
        src/core/loader/self_loader.cpp
        src/core/loader/image_probe.cpp
        src/core/loader/guest_module.cpp
    src/core/loader/module_registry.cpp
        src/core/loader/guest_tls.cpp
        src/core/loader/param_loader.cpp
        src/core/memory/virtual_memory.cpp
        src/core/runtime/layra_runtime.cpp
        src/core/runtime/runtime_execution.cpp
        src/core/gpu/agc/agc_packet.cpp
        src/core/gpu/agc/agc_state.cpp
        src/core/gpu/agc/agc_command_processor.cpp
        src/core/gpu/vertex/vertex_input.cpp
        src/core/gpu/texture/texture_descriptor.cpp
    src/core/gpu/buffer/buffer_descriptor.cpp
        src/core/gpu/shader/gcn_decoder.cpp
        src/core/gpu/shader/spirv_builder.cpp
        src/core/gpu/shader/shader_translator.cpp
        src/core/gpu/gpu_memory.cpp
        src/core/gpu/gpu_executor.cpp
        src/core/gpu/gpu_service.cpp
        src/core/gpu/vulkan/vulkan_context.cpp
        src/core/gpu/vulkan/offscreen_target.cpp
        src/core/gpu/vulkan/pipeline_cache.cpp
        src/libs/kernel/kernel_exports.cpp
        src/hle/guest_thread_execution.cpp
    src/hle/guest_exception_handlers.cpp
        src/libs/kernel/kernel_file_exports.cpp
        src/libs/kernel/guest_filesystem.cpp
        src/libs/libc_internal/libc_internal_exports.cpp
        src/libs/stubs/game_service_stubs.cpp
        src/libs/video_out/video_out_exports.cpp
        src/libs/agc/agc_exports.cpp
        src/libs/gpu/gpu_exports.cpp
        src/logging/log.cpp
    )
    target_sources(LayraPS5DiagnosticsTests PRIVATE
        src/core/audio/audio_out_service.cpp
        src/core/pad/pad_service.cpp
        src/libs/audio/audio_out_exports.cpp
        src/libs/pad/pad_exports.cpp
    )
    target_link_libraries(LayraPS5DiagnosticsTests PRIVATE Vulkan::Vulkan)
    target_include_directories(LayraPS5DiagnosticsTests PRIVATE src src/core tests lib/json)
    if(WIN32)
        target_sources(LayraPS5DiagnosticsTests PRIVATE
            src/core/cpu/cpu_dispatcher.cpp
            src/core/cpu/cpu_backend.cpp
            src/core/cpu/direct_execution_backend.cpp
            src/core/cpu/recompiler/instruction_decoder.cpp
            src/core/cpu/recompiler/block_translator.cpp
            src/core/cpu/recompiler/code_emitter.cpp
            src/core/cpu/guest_cpuid.cpp
            src/core/cpu/recompiler/code_cache.cpp
            src/core/cpu/recompiler/recompiler_backend.cpp
            native_tls_probe.asm
        )
        target_link_libraries(LayraPS5DiagnosticsTests PRIVATE Zydis asmjit::asmjit)
    endif()
    if(MSVC)
        target_compile_options(LayraPS5DiagnosticsTests PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:/W4>
            $<$<COMPILE_LANGUAGE:CXX>:/WX->
        )
    endif()
    add_test(NAME LayraPS5DiagnosticsTests COMMAND LayraPS5DiagnosticsTests)
    set_tests_properties(LayraPS5DiagnosticsTests PROPERTIES
        TIMEOUT 180
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        SKIP_RETURN_CODE 77
    )

    add_executable(LayraPS5KernelFsTests
        tests/kernel_fs_tests.cpp
        src/libs/kernel/guest_filesystem.cpp
    )
    target_include_directories(LayraPS5KernelFsTests PRIVATE src)
    if(MSVC)
        target_compile_options(LayraPS5KernelFsTests PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:/W4>
            $<$<COMPILE_LANGUAGE:CXX>:/WX->
        )
    endif()
    add_test(NAME LayraPS5KernelFsTests COMMAND LayraPS5KernelFsTests)

    add_executable(LayraPS5GameLibraryTests
        tests/game_library_tests.cpp
        src/core/library/game_library_scanner.cpp
        src/core/loader/image_probe.cpp
        src/core/loader/param_loader.cpp
    )
    target_include_directories(LayraPS5GameLibraryTests PRIVATE src lib/json)
    if(MSVC)
        target_compile_options(LayraPS5GameLibraryTests PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:/W4>
            $<$<COMPILE_LANGUAGE:CXX>:/WX->
        )
    endif()
    add_test(NAME LayraPS5GameLibraryTests COMMAND LayraPS5GameLibraryTests)

    add_executable(LayraPS5GuestFsAbiTests
        tests/kernel_guest_fs_tests.cpp
        src/libs/kernel/guest_filesystem.cpp
        src/libs/kernel/kernel_file_exports.cpp
        src/core/memory/virtual_memory.cpp
        src/hle/cpu_context.cpp
        src/logging/log.cpp
    )
    target_include_directories(LayraPS5GuestFsAbiTests PRIVATE src)
    if(MSVC)
        target_compile_options(LayraPS5GuestFsAbiTests PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:/W4>
            $<$<COMPILE_LANGUAGE:CXX>:/WX->
        )
    endif()
    add_test(NAME LayraPS5GuestFsAbiTests COMMAND LayraPS5GuestFsAbiTests)

    add_executable(LayraPS5AgcPacketTests
        tests/gpu_packet_tests.cpp
        src/core/gpu/agc/agc_packet.cpp
        src/core/gpu/agc/agc_state.cpp
        src/core/gpu/agc/agc_command_processor.cpp
        src/core/gpu/vertex/vertex_input.cpp
        src/core/gpu/texture/texture_descriptor.cpp
    src/core/gpu/buffer/buffer_descriptor.cpp
        src/core/memory/virtual_memory.cpp
        src/logging/log.cpp
    )
    target_include_directories(LayraPS5AgcPacketTests PRIVATE src src/core tests)
    if(MSVC)
        target_compile_options(LayraPS5AgcPacketTests PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:/W4>
            $<$<COMPILE_LANGUAGE:CXX>:/WX->
        )
    endif()
    add_test(NAME LayraPS5AgcPacketTests COMMAND LayraPS5AgcPacketTests)

    add_executable(LayraPS5GcnShaderTests
        tests/gcn_shader_tests.cpp
        src/core/gpu/shader/gcn_decoder.cpp
        src/core/gpu/shader/spirv_builder.cpp
        src/core/gpu/shader/shader_translator.cpp
        src/core/memory/virtual_memory.cpp
        src/logging/log.cpp
    )
    target_include_directories(LayraPS5GcnShaderTests PRIVATE src src/core tests)
    if(MSVC)
        target_compile_options(LayraPS5GcnShaderTests PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:/W4>
            $<$<COMPILE_LANGUAGE:CXX>:/WX->
        )
    endif()
    add_test(NAME LayraPS5GcnShaderTests COMMAND LayraPS5GcnShaderTests)

    add_executable(LayraPS5VulkanSmokeTests
        tests/vulkan_smoke_tests.cpp
        src/core/gpu/vulkan/vulkan_context.cpp
        src/core/gpu/vulkan/offscreen_target.cpp
    )
    target_include_directories(LayraPS5VulkanSmokeTests PRIVATE src src/core)
    target_link_libraries(LayraPS5VulkanSmokeTests PRIVATE Vulkan::Vulkan)
    if(MSVC)
        target_compile_options(LayraPS5VulkanSmokeTests PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:/W4>
            $<$<COMPILE_LANGUAGE:CXX>:/WX->
        )
    endif()
    add_test(NAME LayraPS5VulkanSmokeTests COMMAND LayraPS5VulkanSmokeTests)
    set_tests_properties(LayraPS5VulkanSmokeTests PROPERTIES
        TIMEOUT 60
        SKIP_RETURN_CODE 77
    )

    add_executable(LayraPS5GpuGuestTriangleTests
        tests/gpu_guest_triangle_tests.cpp
        src/core/gpu/agc/agc_packet.cpp
        src/core/gpu/agc/agc_state.cpp
        src/core/gpu/agc/agc_command_processor.cpp
        src/core/gpu/vertex/vertex_input.cpp
        src/core/gpu/texture/texture_descriptor.cpp
        src/core/gpu/buffer/buffer_descriptor.cpp
        src/core/gpu/shader/gcn_decoder.cpp
        src/core/gpu/shader/spirv_builder.cpp
        src/core/gpu/shader/shader_translator.cpp
        src/core/gpu/gpu_memory.cpp
        src/core/gpu/gpu_executor.cpp
        src/core/gpu/gpu_service.cpp
        src/core/gpu/vulkan/vulkan_context.cpp
        src/core/gpu/vulkan/offscreen_target.cpp
        src/core/gpu/vulkan/pipeline_cache.cpp
        src/core/memory/virtual_memory.cpp
        src/logging/log.cpp
    )
    target_include_directories(LayraPS5GpuGuestTriangleTests PRIVATE src src/core tests)
    target_link_libraries(LayraPS5GpuGuestTriangleTests PRIVATE Vulkan::Vulkan)
    if(MSVC)
        target_compile_options(LayraPS5GpuGuestTriangleTests PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:/W4>
            $<$<COMPILE_LANGUAGE:CXX>:/WX->
        )
    endif()
    add_test(NAME LayraPS5GpuGuestTriangleTests COMMAND LayraPS5GpuGuestTriangleTests)
    set_tests_properties(LayraPS5GpuGuestTriangleTests PROPERTIES
        TIMEOUT 120
        SKIP_RETURN_CODE 77
        ENVIRONMENT "LAYRA_VK_VALIDATION=1"
    )
    if(WIN32)
        add_executable(LayraPS5GraphicsE2ETests
            tests/graphics_e2e_tests.cpp
            src/core/loader/self_loader.cpp
            src/core/loader/image_probe.cpp
            src/core/loader/guest_module.cpp
    src/core/loader/module_registry.cpp
            src/core/loader/guest_tls.cpp
            src/core/loader/param_loader.cpp
            src/core/memory/virtual_memory.cpp
            src/core/runtime/layra_runtime.cpp
            src/core/runtime/runtime_execution.cpp
            src/core/gpu/agc/agc_packet.cpp
            src/core/gpu/agc/agc_state.cpp
            src/core/gpu/agc/agc_command_processor.cpp
            src/core/gpu/vertex/vertex_input.cpp
            src/core/gpu/texture/texture_descriptor.cpp
    src/core/gpu/buffer/buffer_descriptor.cpp
            src/core/gpu/shader/gcn_decoder.cpp
            src/core/gpu/shader/spirv_builder.cpp
            src/core/gpu/shader/shader_translator.cpp
            src/core/gpu/gpu_memory.cpp
            src/core/gpu/gpu_executor.cpp
            src/core/gpu/gpu_service.cpp
            src/core/gpu/vulkan/vulkan_context.cpp
            src/core/gpu/vulkan/offscreen_target.cpp
            src/core/gpu/vulkan/pipeline_cache.cpp
            src/core/cpu/cpu_dispatcher.cpp
            src/core/cpu/cpu_backend.cpp
            src/core/cpu/direct_execution_backend.cpp
            src/core/cpu/recompiler/instruction_decoder.cpp
            src/core/cpu/recompiler/block_translator.cpp
            src/core/cpu/recompiler/code_emitter.cpp
            src/core/cpu/guest_cpuid.cpp
            src/core/cpu/recompiler/code_cache.cpp
            src/core/cpu/recompiler/recompiler_backend.cpp
            src/libs/kernel/kernel_exports.cpp
            src/hle/guest_thread_execution.cpp
    src/hle/guest_exception_handlers.cpp
            src/libs/kernel/kernel_file_exports.cpp
            src/libs/kernel/guest_filesystem.cpp
            src/libs/libc_internal/libc_internal_exports.cpp
            src/libs/stubs/game_service_stubs.cpp
            src/libs/video_out/video_out_exports.cpp
            src/libs/agc/agc_exports.cpp
            src/libs/gpu/gpu_exports.cpp
            src/logging/log.cpp
            native_tls_probe.asm
        )
        target_sources(LayraPS5GraphicsE2ETests PRIVATE
            src/core/audio/audio_out_service.cpp
            src/core/pad/pad_service.cpp
            src/libs/audio/audio_out_exports.cpp
            src/libs/pad/pad_exports.cpp
        )
        target_include_directories(LayraPS5GraphicsE2ETests PRIVATE src src/core tests lib/json)
        target_link_libraries(LayraPS5GraphicsE2ETests PRIVATE Zydis asmjit::asmjit Vulkan::Vulkan)
        target_compile_definitions(LayraPS5GraphicsE2ETests PRIVATE LAYRA_ENABLE_TEST_FAILURES)
        if(MSVC)
            target_compile_options(LayraPS5GraphicsE2ETests PRIVATE
                $<$<COMPILE_LANGUAGE:CXX>:/W4>
                $<$<COMPILE_LANGUAGE:CXX>:/WX->
            )
        endif()
        add_test(NAME LayraPS5GraphicsE2ETests COMMAND LayraPS5GraphicsE2ETests)
        set_tests_properties(LayraPS5GraphicsE2ETests PROPERTIES
            TIMEOUT 240
            SKIP_RETURN_CODE 77
            WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
            ENVIRONMENT "LAYRA_VK_VALIDATION=1"
        )
        add_executable(LayraPS5IntegratedGuestTests
            tests/integrated_guest_tests.cpp
            src/core/loader/self_loader.cpp
            src/core/loader/image_probe.cpp
            src/core/loader/guest_module.cpp
    src/core/loader/module_registry.cpp
            src/core/loader/guest_tls.cpp
            src/core/loader/param_loader.cpp
            src/core/memory/virtual_memory.cpp
            src/core/runtime/layra_runtime.cpp
            src/core/runtime/runtime_execution.cpp
            src/core/gpu/agc/agc_packet.cpp
            src/core/gpu/agc/agc_state.cpp
            src/core/gpu/agc/agc_command_processor.cpp
            src/core/gpu/vertex/vertex_input.cpp
            src/core/gpu/texture/texture_descriptor.cpp
    src/core/gpu/buffer/buffer_descriptor.cpp
            src/core/gpu/shader/gcn_decoder.cpp
            src/core/gpu/shader/spirv_builder.cpp
            src/core/gpu/shader/shader_translator.cpp
            src/core/gpu/gpu_memory.cpp
            src/core/gpu/gpu_executor.cpp
            src/core/gpu/gpu_service.cpp
            src/core/gpu/vulkan/vulkan_context.cpp
            src/core/gpu/vulkan/offscreen_target.cpp
            src/core/gpu/vulkan/pipeline_cache.cpp
            src/core/cpu/cpu_dispatcher.cpp
            src/core/cpu/cpu_backend.cpp
            src/core/cpu/direct_execution_backend.cpp
            src/core/cpu/recompiler/instruction_decoder.cpp
            src/core/cpu/recompiler/block_translator.cpp
            src/core/cpu/recompiler/code_emitter.cpp
            src/core/cpu/guest_cpuid.cpp
            src/core/cpu/recompiler/code_cache.cpp
            src/core/cpu/recompiler/recompiler_backend.cpp
            src/libs/kernel/kernel_exports.cpp
            src/hle/guest_thread_execution.cpp
            src/hle/guest_exception_handlers.cpp
            src/libs/kernel/kernel_file_exports.cpp
            src/libs/kernel/guest_filesystem.cpp
            src/libs/libc_internal/libc_internal_exports.cpp
            src/libs/stubs/game_service_stubs.cpp
            src/libs/video_out/video_out_exports.cpp
            src/libs/agc/agc_exports.cpp
            src/libs/gpu/gpu_exports.cpp
            src/libs/audio/audio_out_exports.cpp
            src/libs/pad/pad_exports.cpp
            src/core/audio/audio_out_service.cpp
            src/core/pad/pad_service.cpp
            src/logging/log.cpp
            native_tls_probe.asm
        )
        target_include_directories(LayraPS5IntegratedGuestTests PRIVATE src src/core tests lib/json)
        target_link_libraries(LayraPS5IntegratedGuestTests PRIVATE Zydis asmjit::asmjit Vulkan::Vulkan)
        if(MSVC)
            target_compile_options(LayraPS5IntegratedGuestTests PRIVATE
                $<$<COMPILE_LANGUAGE:CXX>:/W4>
                $<$<COMPILE_LANGUAGE:CXX>:/WX->
            )
        endif()
        add_test(NAME LayraPS5IntegratedGuestTests COMMAND LayraPS5IntegratedGuestTests)
        set_tests_properties(LayraPS5IntegratedGuestTests PROPERTIES
            TIMEOUT 240
            SKIP_RETURN_CODE 77
            WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
            ENVIRONMENT "LAYRA_VK_VALIDATION=1"
        )
    endif()
    if(WIN32)
        add_executable(LayraPS5RecompilerTests
            tests/recompiler_tests.cpp
            src/hle/guest_thread_execution.cpp
    src/hle/guest_exception_handlers.cpp
            src/core/loader/guest_tls.cpp
            src/core/loader/module_registry.cpp
            src/libs/kernel/kernel_exports.cpp
            src/logging/log.cpp
            src/core/cpu/recompiler/instruction_decoder.cpp
            src/core/cpu/recompiler/block_translator.cpp
            src/core/cpu/recompiler/code_emitter.cpp
            src/core/cpu/guest_cpuid.cpp
            src/core/cpu/recompiler/code_cache.cpp
            src/core/cpu/recompiler/recompiler_backend.cpp
            src/core/memory/virtual_memory.cpp
            native_tls_probe.asm
        )
        target_include_directories(LayraPS5RecompilerTests PRIVATE src)
        target_link_libraries(LayraPS5RecompilerTests PRIVATE Zydis asmjit::asmjit)
        if(MSVC)
            target_compile_options(LayraPS5RecompilerTests PRIVATE
                $<$<COMPILE_LANGUAGE:CXX>:/W4>
                $<$<COMPILE_LANGUAGE:CXX>:/WX->
            )
        endif()
        foreach(case decode decode_vmovss guest_memory decode_errors arithmetic flags logical branches blocks cache unsupported budget budget_resume memory tls cleanup calls stack_ops effective_address memory_addressing compiler_function stack_flags indirect hle simd vptest vpcmpistrm vpcmpistri vpcmpestri simd_fault avx sse_ext avx2 threading mutex cmov bls high_byte muldiv cpuid atomics prefetch strings_compare mxcsr vex_gaps bswap)
            add_test(NAME Recompiler_${case} COMMAND LayraPS5RecompilerTests ${case})
            # A JIT block that fails to advance RIP must fail the suite, not
            # hold it open until the production instruction budget expires.
            set_tests_properties(Recompiler_${case} PROPERTIES TIMEOUT 120)
        endforeach()
    endif()
    if(WIN32)
        add_executable(LayraPS5GuestExceptionTests
            tests/guest_exception_tests.cpp
            src/core/memory/virtual_memory.cpp
            src/core/loader/guest_tls.cpp
            src/hle/guest_thread_execution.cpp
            src/hle/guest_exception_handlers.cpp
            src/libs/kernel/kernel_exports.cpp
            src/logging/log.cpp
            src/core/cpu/recompiler/instruction_decoder.cpp
            src/core/cpu/recompiler/block_translator.cpp
            src/core/cpu/recompiler/code_emitter.cpp
            src/core/cpu/guest_cpuid.cpp
            src/core/cpu/recompiler/code_cache.cpp
            src/core/cpu/recompiler/recompiler_backend.cpp
            native_tls_probe.asm
        )
        target_include_directories(LayraPS5GuestExceptionTests PRIVATE src)
        target_link_libraries(LayraPS5GuestExceptionTests PRIVATE Zydis asmjit::asmjit)
        if(MSVC)
            target_compile_options(LayraPS5GuestExceptionTests PRIVATE
                $<$<COMPILE_LANGUAGE:CXX>:/W4>
                $<$<COMPILE_LANGUAGE:CXX>:/WX->
            )
        endif()
        add_test(NAME LayraPS5GuestExceptionTests COMMAND LayraPS5GuestExceptionTests)
        set_tests_properties(LayraPS5GuestExceptionTests PROPERTIES TIMEOUT 120)
    endif()
    if(WIN32)
        add_test(NAME LayraPS5LifecycleTests COMMAND LayraPS5LoaderTests --lifecycle)
        set_tests_properties(LayraPS5LifecycleTests PROPERTIES TIMEOUT 180)
        add_test(NAME LayraPS5RuntimeStateTests COMMAND LayraPS5LoaderTests --runtime-state)
        set_tests_properties(LayraPS5RuntimeStateTests PROPERTIES TIMEOUT 60)
        add_test(NAME LayraPS5UnresponsiveGuestTests COMMAND LayraPS5LoaderTests --unresponsive-parent)
        set_tests_properties(LayraPS5UnresponsiveGuestTests PROPERTIES TIMEOUT 15)
        add_test(NAME LayraPS5MultiModuleGuestTests COMMAND LayraPS5LoaderTests --multi-module)
        set_tests_properties(LayraPS5MultiModuleGuestTests PROPERTIES TIMEOUT 60)
        add_test(NAME LayraPS5GuestLibcPrxTests COMMAND LayraPS5LoaderTests --guest-libc)
        set_tests_properties(LayraPS5GuestLibcPrxTests PROPERTIES TIMEOUT 30)
        add_test(NAME LayraPS5FakelibPolicyTests COMMAND LayraPS5LoaderTests --fakelib-policy)
        set_tests_properties(LayraPS5FakelibPolicyTests PROPERTIES TIMEOUT 30)
        add_test(NAME LayraPS5KernelProcParamTests COMMAND LayraPS5LoaderTests --kernel-proc-param)
        set_tests_properties(LayraPS5KernelProcParamTests PROPERTIES TIMEOUT 30)
        add_test(NAME LayraPS5KernelSanitizerTests COMMAND LayraPS5LoaderTests --kernel-sanitizer)
        set_tests_properties(LayraPS5KernelSanitizerTests PROPERTIES TIMEOUT 30)
        add_test(NAME LayraPS5GuestModuleRegistryTests COMMAND LayraPS5LoaderTests --module-registry)
        set_tests_properties(LayraPS5GuestModuleRegistryTests PROPERTIES TIMEOUT 15)
        add_test(NAME LayraPS5ModuleInitCancellationTests COMMAND LayraPS5LoaderTests --module-init-cancel)
        set_tests_properties(LayraPS5ModuleInitCancellationTests PROPERTIES TIMEOUT 15)
        add_test(NAME LayraPS5GuestTlsTests COMMAND LayraPS5LoaderTests --guest-tls)
        set_tests_properties(LayraPS5GuestTlsTests PROPERTIES TIMEOUT 15)
        add_test(NAME LayraPS5GuestTlsResolverTests COMMAND LayraPS5LoaderTests --guest-tls-resolver)
        set_tests_properties(LayraPS5GuestTlsResolverTests PROPERTIES TIMEOUT 15)
        add_test(NAME runtime_guest_tls_continuity COMMAND LayraPS5LoaderTests --runtime-guest-tls-continuity)
        set_tests_properties(runtime_guest_tls_continuity PROPERTIES TIMEOUT 180)
        add_test(NAME LayraPS5NativeFsExecutionTests COMMAND LayraPS5LoaderTests --native-fs-execution)
        set_tests_properties(LayraPS5NativeFsExecutionTests PROPERTIES TIMEOUT 15)
        add_test(NAME LayraPS5RecompilerGuestIntegrationTests COMMAND LayraPS5LoaderTests --recompiler-integration)
        set_tests_properties(LayraPS5RecompilerGuestIntegrationTests PROPERTIES TIMEOUT 60)
        add_test(NAME LayraPS5GuestThreadElfTests COMMAND LayraPS5LoaderTests --pthread-guest)
        set_tests_properties(LayraPS5GuestThreadElfTests PROPERTIES TIMEOUT 180)
        add_test(NAME LayraPS5GuestFsRuntimeTests COMMAND LayraPS5LoaderTests --guest-fs-runtime)
        set_tests_properties(LayraPS5GuestFsRuntimeTests PROPERTIES TIMEOUT 60)
    endif()

    add_executable(LayraPS5ImageLoaderTests
        tests/image_loader_tests.cpp
        src/gui/image_loader.cpp
    )
    target_include_directories(LayraPS5ImageLoaderTests PRIVATE src)
    if(MSVC)
        target_compile_options(LayraPS5ImageLoaderTests PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:/W4>
            $<$<COMPILE_LANGUAGE:CXX>:/WX->
        )
    endif()
    add_test(NAME LayraPS5ImageLoaderTests
        COMMAND LayraPS5ImageLoaderTests
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/icon0.png")

    add_executable(LayraPS5HleTests
        tests/hle_tests.cpp
        src/core/memory/virtual_memory.cpp
        src/core/loader/guest_tls.cpp
        src/core/loader/module_registry.cpp
        src/libs/kernel/kernel_exports.cpp
        src/libs/kernel/kernel_file_exports.cpp
        src/libs/kernel/guest_filesystem.cpp
        src/libs/libc_internal/libc_internal_exports.cpp
        src/hle/guest_thread_execution.cpp
    src/hle/guest_exception_handlers.cpp
        src/libs/stubs/game_service_stubs.cpp
        src/libs/system_service/system_service_exports.cpp
        src/libs/video_out/video_out_exports.cpp
        src/libs/agc/agc_exports.cpp
        src/logging/log.cpp
    )
    if(WIN32)
        target_sources(LayraPS5HleTests PRIVATE
            src/core/cpu/cpu_dispatcher.cpp
            src/core/cpu/cpu_backend.cpp
            src/core/cpu/direct_execution_backend.cpp
            src/core/cpu/recompiler/instruction_decoder.cpp
            src/core/cpu/recompiler/block_translator.cpp
            src/core/cpu/recompiler/code_emitter.cpp
            src/core/cpu/guest_cpuid.cpp
            src/core/cpu/recompiler/code_cache.cpp
            src/core/cpu/recompiler/recompiler_backend.cpp
            native_tls_probe.asm
        )
        target_link_libraries(LayraPS5HleTests PRIVATE Zydis asmjit::asmjit)
    endif()
    target_include_directories(LayraPS5HleTests PRIVATE src)
    if(MSVC)
        target_compile_options(LayraPS5HleTests PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:/W4>
            $<$<COMPILE_LANGUAGE:CXX>:/WX->
        )
    endif()
    add_test(NAME LayraPS5HleRegistryTests COMMAND LayraPS5HleTests registry)
    add_test(NAME LayraPS5HleAbiTests COMMAND LayraPS5HleTests abi)
    add_test(NAME LayraPS5HleLibcInternalTests COMMAND LayraPS5HleTests libc-internal)
    add_test(NAME LayraPS5HleExportTests COMMAND LayraPS5HleTests exports)
    if(WIN32)
        add_test(NAME LayraPS5HleSyntheticGuestTests COMMAND LayraPS5HleTests e2e)
        add_test(NAME LayraPS5HleCancellationTests COMMAND LayraPS5HleTests cancellation)
        add_test(NAME LayraPS5SyncWaitCancellationTests COMMAND LayraPS5HleTests sync-cancel)
        set_tests_properties(LayraPS5SyncWaitCancellationTests PROPERTIES TIMEOUT 15)
        add_test(NAME LayraPS5VideoOutTests COMMAND LayraPS5HleTests videoout)
        add_test(NAME LayraPS5VideoOutGuestTests COMMAND LayraPS5HleTests videoout-guest)
        set_tests_properties(LayraPS5HleCancellationTests PROPERTIES TIMEOUT 15)
        set_tests_properties(LayraPS5VideoOutGuestTests PROPERTIES TIMEOUT 30)

        add_executable(LayraPS5AudioPadTests
            tests/audio_pad_tests.cpp
            src/core/memory/virtual_memory.cpp
            src/core/loader/guest_tls.cpp
            src/core/audio/audio_out_service.cpp
            src/core/pad/pad_service.cpp
            src/libs/audio/audio_out_exports.cpp
            src/libs/pad/pad_exports.cpp
            src/hle/cpu_context.cpp
            src/hle/module_manager.cpp
            src/logging/log.cpp
        )
        target_include_directories(LayraPS5AudioPadTests PRIVATE src)
        add_test(NAME LayraPS5AudioPadTests COMMAND LayraPS5AudioPadTests)
        set_tests_properties(LayraPS5AudioPadTests PROPERTIES TIMEOUT 30)
        if(MSVC)
            add_executable(LayraPS5NativeTlsProbe
                tests/native_tls_probe.cpp
                native_tls_probe.asm
            )
            add_test(NAME LayraPS5NativeTlsProbeTests COMMAND LayraPS5NativeTlsProbe)
            set_tests_properties(LayraPS5NativeTlsProbeTests PROPERTIES
                TIMEOUT 15
                SKIP_RETURN_CODE 77
            )
        endif()
    endif()
endif()
