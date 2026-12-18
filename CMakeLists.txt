include("${CMAKE_CURRENT_LIST_DIR}/../cmake/dynamic_crt_copy.cmake")

option(FALLOUT76_DLSS_FRAME_GEN_ENABLE_DIAGNOSTICS "Write DLSSFrameGen events and errors to the host log" OFF)
option(FALLOUT76_DLSS_FRAME_GEN_ENABLE_CAPTURE
    "Build the D3D11 frame capture. The plugin tests turn it on." OFF)
set(FALLOUT76_DLSS_FRAME_GEN_DLSS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/external/dlss-sdk-310.9.1"
    CACHE PATH "DLSSFrameGen DLSS SDK headers and static libraries")
option(FALLOUT76_DLSS_FRAME_GEN_ENABLE_RTX40_MFG
    "Build DLSSFrameGen with embedded RTX 40 Multi Frame Generation patch code" ON)
set(FALLOUT76_DLSS_FRAME_GEN_STREAMLINE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/external/streamline-sdk-2.14.16"
    CACHE PATH "DLSSFrameGen Streamline SDK")
set(FALLOUT76_DLSS_FRAME_GEN_FSR_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/external/fsr-sdk-2.3.0"
    CACHE PATH "DLSSFrameGen FSR SDK headers and optional signedbin runtimes")
set(FALLOUT76_DLSS_FRAME_GEN_XESS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/external/xess-sdk-3.0.2"
    CACHE PATH "DLSSFrameGen XeSS SDK headers and libxess.dll")

set(FALLOUT76_DLSS_FRAME_GEN_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")

set(FALLOUT76_DLSS_FRAME_GEN_DEPTH_SHADER_HEADER
    "${FALLOUT76_DLSS_FRAME_GEN_GENERATED_DIR}/depth_conversion_shader.hpp")
set(FALLOUT76_DLSS_FRAME_GEN_UI_SHADER_HEADER
    "${FALLOUT76_DLSS_FRAME_GEN_GENERATED_DIR}/frame_generation_ui_shader.hpp")
set(FALLOUT76_DLSS_FRAME_GEN_DLSS_INPUTS_HEADER
    "${FALLOUT76_DLSS_FRAME_GEN_GENERATED_DIR}/dlss_inputs_shader.hpp")
set(FALLOUT76_DLSS_FRAME_GEN_DLSS_OUTPUT_HEADER
    "${FALLOUT76_DLSS_FRAME_GEN_GENERATED_DIR}/dlss_output_shader.hpp")
set(FALLOUT76_DLSS_FRAME_GEN_DLSS_RESOLVE_HEADER
    "${FALLOUT76_DLSS_FRAME_GEN_GENERATED_DIR}/dlss_resolve_shader.hpp")
set(FALLOUT76_DLSS_FRAME_GEN_DLSS_SHARPEN_HEADER
    "${FALLOUT76_DLSS_FRAME_GEN_GENERATED_DIR}/dlss_sharpen_shader.hpp")
set(FALLOUT76_DLSS_FRAME_GEN_NEURAL_GAMMA_HEADER
    "${FALLOUT76_DLSS_FRAME_GEN_GENERATED_DIR}/neural_gamma_shader.hpp")
set(FALLOUT76_DLSS_FRAME_GEN_UI_LAYER_SCALE_HEADER
    "${FALLOUT76_DLSS_FRAME_GEN_GENERATED_DIR}/ui_layer_scale_shader.hpp")

if(NOT FALLOUT76_DLSS_FRAME_GEN_WINEPREFIX)
    message(FATAL_ERROR "Set FALLOUT76_DLSS_FRAME_GEN_WINEPREFIX to the Wine prefix used by build.sh")
endif()
find_program(FALLOUT76_DLSS_FRAME_GEN_WINE64 NAMES wine64 REQUIRED NO_CMAKE_FIND_ROOT_PATH)
add_executable(fallout76_dlss_frame_gen_shader_compiler EXCLUDE_FROM_ALL
    tools/shader_compiler.cpp)
target_compile_features(fallout76_dlss_frame_gen_shader_compiler PRIVATE cxx_std_20)
target_compile_options(fallout76_dlss_frame_gen_shader_compiler PRIVATE /W4 /WX /permissive-)
target_link_libraries(fallout76_dlss_frame_gen_shader_compiler PRIVATE d3dcompiler)

function(fallout76_dlss_frame_gen_compile_shader output variable source entry profile)
    add_custom_command(
        OUTPUT "${output}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${FALLOUT76_DLSS_FRAME_GEN_GENERATED_DIR}"
        COMMAND ${CMAKE_COMMAND} -E env
            "WINEPREFIX=${FALLOUT76_DLSS_FRAME_GEN_WINEPREFIX}"
            WINEDEBUG=-all
            "${FALLOUT76_DLSS_FRAME_GEN_WINE64}"
            "$<TARGET_FILE:fallout76_dlss_frame_gen_shader_compiler>"
            "Z:${source}" "${entry}" "${profile}" "Z:${output}" "${variable}"
        DEPENDS fallout76_dlss_frame_gen_shader_compiler "${source}"
        VERBATIM)
endfunction()

fallout76_dlss_frame_gen_compile_shader(
    "${FALLOUT76_DLSS_FRAME_GEN_DLSS_INPUTS_HEADER}" dlssInputsShaderBytecode
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/dlss_inputs.hlsl" main cs_5_0)
fallout76_dlss_frame_gen_compile_shader(
    "${FALLOUT76_DLSS_FRAME_GEN_DLSS_OUTPUT_HEADER}" dlssOutputShaderBytecode
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/dlss_output.hlsl" main cs_5_0)
fallout76_dlss_frame_gen_compile_shader(
    "${FALLOUT76_DLSS_FRAME_GEN_DLSS_RESOLVE_HEADER}" dlssResolveShaderBytecode
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/dlss_resolve.hlsl" main cs_5_0)
fallout76_dlss_frame_gen_compile_shader(
    "${FALLOUT76_DLSS_FRAME_GEN_DLSS_SHARPEN_HEADER}" dlssSharpenShaderBytecode
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/dlss_sharpen.hlsl" main cs_5_0)
fallout76_dlss_frame_gen_compile_shader(
    "${FALLOUT76_DLSS_FRAME_GEN_NEURAL_GAMMA_HEADER}" neuralGammaShaderBytecode
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/neural_gamma.hlsl" main cs_5_0)
fallout76_dlss_frame_gen_compile_shader(
    "${FALLOUT76_DLSS_FRAME_GEN_DEPTH_SHADER_HEADER}" depthConversionShaderBytecode
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/depth_conversion.hlsl" main cs_5_0)
fallout76_dlss_frame_gen_compile_shader(
    "${FALLOUT76_DLSS_FRAME_GEN_UI_SHADER_HEADER}" frameGenerationUiShaderBytecode
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/frame_generation_ui.hlsl" main cs_5_0)
fallout76_dlss_frame_gen_compile_shader(
    "${FALLOUT76_DLSS_FRAME_GEN_UI_LAYER_SCALE_HEADER}" userInterfaceLayerScaleShaderBytecode
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/ui_layer_scale.hlsl" main cs_5_0)

add_library(fallout76_dlss_frame_gen_core STATIC
    "${FALLOUT76_DLSS_FRAME_GEN_DLSS_INPUTS_HEADER}"
    "${FALLOUT76_DLSS_FRAME_GEN_DLSS_OUTPUT_HEADER}"
    "${FALLOUT76_DLSS_FRAME_GEN_DLSS_RESOLVE_HEADER}"
    "${FALLOUT76_DLSS_FRAME_GEN_DLSS_SHARPEN_HEADER}"
    "${FALLOUT76_DLSS_FRAME_GEN_NEURAL_GAMMA_HEADER}"
    "${FALLOUT76_DLSS_FRAME_GEN_DEPTH_SHADER_HEADER}"
    "${FALLOUT76_DLSS_FRAME_GEN_UI_SHADER_HEADER}"
    "${FALLOUT76_DLSS_FRAME_GEN_UI_LAYER_SCALE_HEADER}"
    src/config/menu_options.cpp
    src/config/upscaling_settings.cpp
    src/dlss/dlss_d3d11.cpp
    src/dlss/neural_renderer.cpp
    src/dlss/ngx_d3d12_session.cpp
    src/dlss/dlss_pipeline_state.cpp
    src/dlss/dlss_scene.cpp
    src/dlss/dlss_temporal_pass.cpp
    src/dlss/dlss_textures.cpp
    src/fsr/fsr_runtime.cpp
    src/game/creation_scale.cpp
    src/game/scene_camera.cpp
    src/streamline/frame_camera_constants.cpp
    src/streamline/frame_generation_ui.cpp
    src/streamline/frame_generation_present.cpp
    src/streamline/rtx40_mfg.cpp
    src/platform/module.cpp
    src/rendering/d3d11_context_hooks.cpp
    src/reshade/reshade_runtime.cpp
    src/shim/system_d3d11.cpp
    src/shim/system_dxgi.cpp
    src/streamline/streamline_frame_coordinator.cpp
    src/streamline/streamline_runtime.cpp
    src/streamline/taa_streamline_pass.cpp
    src/streamline/taa_streamline_ingress.cpp
    src/streamline/taa_streamline_reflex.cpp
    src/upscaling/d3d12_interop.cpp
    src/upscaling/fsr_upscaler.cpp
    src/upscaling/super_resolution_backend.cpp
    src/upscaling/xess_upscaler.cpp
    src/translation/back_buffers.cpp
    src/translation/direct_frame_generation.cpp
    src/translation/presenter_runtime.cpp
    src/translation/game_swap_chain.cpp
    src/translation/queue_fence.cpp)
target_compile_features(fallout76_dlss_frame_gen_core PUBLIC cxx_std_20)
target_compile_definitions(fallout76_dlss_frame_gen_core PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(FALLOUT76_DLSS_FRAME_GEN_ENABLE_CAPTURE OR XSCAL_BUILD_PLUGIN_TESTS)
    target_sources(fallout76_dlss_frame_gen_core PRIVATE src/diagnostics/d3d11_frame_capture.cpp)
    target_compile_definitions(fallout76_dlss_frame_gen_core PUBLIC FALLOUT76_DLSS_FRAME_GEN_ENABLE_CAPTURE=1)
endif()
if(FALLOUT76_DLSS_FRAME_GEN_ENABLE_DIAGNOSTICS)
    target_sources(fallout76_dlss_frame_gen_core PRIVATE src/platform/diagnostics.cpp)
    target_compile_definitions(fallout76_dlss_frame_gen_core PUBLIC FALLOUT76_DLSS_FRAME_GEN_ENABLE_DIAGNOSTICS=1)
endif()
target_compile_options(fallout76_dlss_frame_gen_core PRIVATE /W4 /WX /permissive- /Zc:__cplusplus)
target_include_directories(fallout76_dlss_frame_gen_core
    PUBLIC src
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${FALLOUT76_DLSS_FRAME_GEN_GENERATED_DIR}"
        "${FALLOUT76_DLSS_FRAME_GEN_XESS_ROOT}/inc")
target_link_libraries(fallout76_dlss_frame_gen_core PUBLIC xscal::plugin_sdk d3d12 d3dcompiler version bcrypt)

xscal_add_plugin(xscal_dlss_frame_gen_plugin
    OUTPUT_NAME Fallout76_DLSSFrameGen
    SOURCES plugin.cpp src/bootstrap/dllmain.cpp)
target_link_libraries(xscal_dlss_frame_gen_plugin PRIVATE fallout76_dlss_frame_gen_core_dynamic_crt)
target_include_directories(xscal_dlss_frame_gen_plugin PRIVATE "${FALLOUT76_DLSS_FRAME_GEN_GENERATED_DIR}")
target_compile_options(xscal_dlss_frame_gen_plugin PRIVATE /WX)
# SDK links the CRT statically, but Fallout76.exe imports vcruntime140/msvcp140, so use the dynamic CRT
set_property(TARGET xscal_dlss_frame_gen_plugin PROPERTY
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
set_property(TARGET fallout76_dlss_frame_gen_core PROPERTY
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_custom_command(TARGET xscal_dlss_frame_gen_plugin POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
        "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/dlssg"
        "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/fsr"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/Fallout76_DLSSFrameGen.ini.example"
        "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/Fallout76_DLSSFrameGen.ini.example"
    VERBATIM)

target_include_directories(fallout76_dlss_frame_gen_core PRIVATE "${FALLOUT76_DLSS_FRAME_GEN_DLSS_ROOT}/include")
target_link_libraries(fallout76_dlss_frame_gen_core PUBLIC
    "$<$<CONFIG:Debug>:${FALLOUT76_DLSS_FRAME_GEN_DLSS_ROOT}/lib/nvsdk_ngx_s_dbg.lib>"
    "$<$<NOT:$<CONFIG:Debug>>:${FALLOUT76_DLSS_FRAME_GEN_DLSS_ROOT}/lib/nvsdk_ngx_s.lib>")
add_custom_command(TARGET xscal_dlss_frame_gen_plugin POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
        "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/dlss"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${FALLOUT76_DLSS_FRAME_GEN_DLSS_ROOT}/bin/nvngx_dlss.dll"
        "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/dlss/nvngx_dlss.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${FALLOUT76_DLSS_FRAME_GEN_DLSS_ROOT}/LICENSE.txt"
        "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/dlss/DLSS.LICENSE.txt"
    VERBATIM)

target_include_directories(fallout76_dlss_frame_gen_core PRIVATE "${FALLOUT76_DLSS_FRAME_GEN_STREAMLINE_ROOT}/include")
target_link_libraries(fallout76_dlss_frame_gen_core PUBLIC crypt32 wintrust)
foreach(runtime IN ITEMS sl.interposer.dll sl.common.dll sl.dlss_g.dll
        sl.pcl.dll sl.reflex.dll nvngx_dlssg.dll reflex.license.txt)
    add_custom_command(TARGET xscal_dlss_frame_gen_plugin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${FALLOUT76_DLSS_FRAME_GEN_STREAMLINE_ROOT}/bin/x64/${runtime}"
            "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/dlssg/${runtime}" VERBATIM)
endforeach()
# nvngx_dlssg.dll is the Streamline 2.14.16 copy (310.9.16). The RTX 40 MFG patcher only
# accepts versions in dlssg_provider_policy.h, anything else turns NVIDIA FG off
add_custom_command(TARGET xscal_dlss_frame_gen_plugin POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${FALLOUT76_DLSS_FRAME_GEN_STREAMLINE_ROOT}/license.txt"
        "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/dlssg/streamline.LICENSE.txt"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${FALLOUT76_DLSS_FRAME_GEN_STREAMLINE_ROOT}/3rd-party-licenses.md"
        "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/dlssg/streamline.3rd-party-licenses.md" VERBATIM)

set(FALLOUT76_DLSS_FRAME_GEN_MFG_ROOT
    "${CMAKE_CURRENT_SOURCE_DIR}/external/rtx40mfg-unlock/source/native")
add_library(fallout76_dlss_frame_gen_mfg_minhook STATIC
    "${FALLOUT76_DLSS_FRAME_GEN_MFG_ROOT}/third_party/minhook/src/buffer.c"
    "${FALLOUT76_DLSS_FRAME_GEN_MFG_ROOT}/third_party/minhook/src/hook.c"
    "${FALLOUT76_DLSS_FRAME_GEN_MFG_ROOT}/third_party/minhook/src/trampoline.c"
    "${FALLOUT76_DLSS_FRAME_GEN_MFG_ROOT}/third_party/minhook/src/hde/hde64.c")
target_include_directories(fallout76_dlss_frame_gen_mfg_minhook PUBLIC
    "${FALLOUT76_DLSS_FRAME_GEN_MFG_ROOT}/third_party/minhook/include"
    PRIVATE
    "${FALLOUT76_DLSS_FRAME_GEN_MFG_ROOT}/third_party/minhook/src"
    "${FALLOUT76_DLSS_FRAME_GEN_MFG_ROOT}/third_party/minhook/src/hde")
target_compile_definitions(fallout76_dlss_frame_gen_mfg_minhook PRIVATE WIN32_LEAN_AND_MEAN)
set_target_properties(fallout76_dlss_frame_gen_mfg_minhook PROPERTIES
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

target_link_libraries(fallout76_dlss_frame_gen_core PUBLIC fallout76_dlss_frame_gen_mfg_minhook)

if(FALLOUT76_DLSS_FRAME_GEN_ENABLE_RTX40_MFG)
    add_library(fallout76_dlss_frame_gen_mfg_core STATIC
        "${FALLOUT76_DLSS_FRAME_GEN_MFG_ROOT}/patcher.cpp"
        "${FALLOUT76_DLSS_FRAME_GEN_MFG_ROOT}/midpoint_fix.cpp"
        "${FALLOUT76_DLSS_FRAME_GEN_MFG_ROOT}/dlssg_preset.cpp"
        "${FALLOUT76_DLSS_FRAME_GEN_MFG_ROOT}/dlssg_provider_policy.cpp"
        "${FALLOUT76_DLSS_FRAME_GEN_MFG_ROOT}/entry_detour.cpp"
        "${FALLOUT76_DLSS_FRAME_GEN_MFG_ROOT}/entry_detour.asm"
        "${FALLOUT76_DLSS_FRAME_GEN_MFG_ROOT}/nvidia_mfg_policy.cpp")
    target_compile_features(fallout76_dlss_frame_gen_mfg_core PRIVATE cxx_std_20)
    target_compile_definitions(fallout76_dlss_frame_gen_mfg_core PRIVATE
        UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
        MFG_UNLOCK_UNIVERSAL_CONFIG=1
        MFG_UNLOCK_NX_STATIC=1
        MFG_UNLOCK_NX_DISABLE_BACKGROUND_WORKER=1
        MFG_UNLOCK_NX_DISABLE_INTERVAL_TRACE=1
        MFG_UNLOCK_NX_DISABLE_LOG=1
        $<$<OR:$<BOOL:${XSCAL_BUILD_TESTS}>,$<BOOL:${XSCAL_BUILD_PLUGIN_TESTS}>>:MFG_UNLOCK_NX_TESTING=1>)
    target_include_directories(fallout76_dlss_frame_gen_mfg_core PRIVATE
        "${FALLOUT76_DLSS_FRAME_GEN_STREAMLINE_ROOT}/include"
        "${FALLOUT76_DLSS_FRAME_GEN_STREAMLINE_ROOT}/external/ngx-sdk/include")
    target_link_libraries(fallout76_dlss_frame_gen_mfg_core PRIVATE
        fallout76_dlss_frame_gen_mfg_minhook bcrypt version)
    set_target_properties(fallout76_dlss_frame_gen_mfg_minhook fallout76_dlss_frame_gen_mfg_core PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    target_link_libraries(fallout76_dlss_frame_gen_core PUBLIC fallout76_dlss_frame_gen_mfg_core)
    target_compile_definitions(fallout76_dlss_frame_gen_core PUBLIC FALLOUT76_DLSS_FRAME_GEN_HAS_RTX40_MFG=1)
    add_custom_command(TARGET xscal_dlss_frame_gen_plugin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/external/rtx40mfg-unlock/LICENSE"
            "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/dlssg/RTX40MFG-Unlock.LICENSE.txt"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/external/rtx40mfg-unlock/UPSTREAM.md"
            "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/dlssg/RTX40MFG-Unlock.README.md"
        VERBATIM)
endif()

target_include_directories(fallout76_dlss_frame_gen_core SYSTEM PUBLIC "${FALLOUT76_DLSS_FRAME_GEN_FSR_ROOT}")
foreach(runtime IN ITEMS amd_fidelityfx_loader_dx12.dll
        amd_fidelityfx_framegeneration_dx12.dll amd_fidelityfx_upscaler_dx12.dll)
    if(EXISTS "${FALLOUT76_DLSS_FRAME_GEN_FSR_ROOT}/signedbin/${runtime}")
        add_custom_command(TARGET xscal_dlss_frame_gen_plugin POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${FALLOUT76_DLSS_FRAME_GEN_FSR_ROOT}/signedbin/${runtime}"
                "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/fsr/${runtime}" VERBATIM)
    endif()
endforeach()
if(EXISTS "${FALLOUT76_DLSS_FRAME_GEN_FSR_ROOT}/LICENSE.txt")
    add_custom_command(TARGET xscal_dlss_frame_gen_plugin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${FALLOUT76_DLSS_FRAME_GEN_FSR_ROOT}/LICENSE.txt"
            "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/fsr/fsr.LICENSE.txt" VERBATIM)
endif()

if(MSVC)
    foreach(target IN ITEMS
            fallout76_dlss_frame_gen_core
            fallout76_dlss_frame_gen_mfg_minhook
            fallout76_dlss_frame_gen_mfg_core
            xscal_dlss_frame_gen_plugin)
        if(TARGET ${target})
            target_compile_options(${target} PRIVATE
                $<$<COMPILE_LANGUAGE:C>:/Gy>
                $<$<COMPILE_LANGUAGE:C>:/Gw>
                $<$<COMPILE_LANGUAGE:CXX>:/Gy>
                $<$<COMPILE_LANGUAGE:CXX>:/Gw>
                $<$<COMPILE_LANGUAGE:CXX>:/GR->
                # same size options as dxgi.dll (ThinLTO on clang-cl, -flto after it gives full LTO)
                $<$<CONFIG:MinSizeRel>:$<$<COMPILE_LANGUAGE:C,CXX>:/clang:-Oz>>
                $<$<CONFIG:Release,MinSizeRel>:$<$<COMPILE_LANGUAGE:C,CXX>:-flto>>)
            # vectorized STL algorithms add lookup tables to the DLL
            target_compile_definitions(${target} PRIVATE _USE_STD_VECTOR_ALGORITHMS=0)
            set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
            set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION_MINSIZEREL TRUE)
        endif()
    endforeach()
    target_link_options(xscal_dlss_frame_gen_plugin PRIVATE
        $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:/OPT:REF>
        $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:/OPT:ICF>)
endif()

# plugin DLL links these copies, tests link the originals; the core copy uses the
# dynamic-CRT nvsdk_ngx_d.lib
xscal_add_dynamic_crt_copy(fallout76_dlss_frame_gen_mfg_minhook)
if(TARGET fallout76_dlss_frame_gen_mfg_core)
    xscal_add_dynamic_crt_copy(fallout76_dlss_frame_gen_mfg_core)
endif()
xscal_add_dynamic_crt_copy(fallout76_dlss_frame_gen_core REPLACE
    nvsdk_ngx_s_dbg.lib nvsdk_ngx_d_dbg.lib
    nvsdk_ngx_s.lib nvsdk_ngx_d.lib)

# XeSS SR (D3D12 libxess.dll) and Intel's license notices
add_custom_command(TARGET xscal_dlss_frame_gen_plugin POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/xess"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${FALLOUT76_DLSS_FRAME_GEN_XESS_ROOT}/bin/libxess.dll"
        "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/xess/libxess.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${FALLOUT76_DLSS_FRAME_GEN_XESS_ROOT}/LICENSE.txt"
        "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/xess/XeSS.LICENSE.txt"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${FALLOUT76_DLSS_FRAME_GEN_XESS_ROOT}/third-party-programs.txt"
        "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/xess/XeSS.third-party-programs.txt"
    VERBATIM)

# DLSS 5 neural renderer only accepts calls from a module named nvngx.dll; the bridge goes
# in the pack, nvngx_dlssnr.dll is user-supplied
add_library(fallout76_dlss_frame_gen_ngx_bridge SHARED src/dlss/ngx_bridge.cpp)
target_compile_options(fallout76_dlss_frame_gen_ngx_bridge PRIVATE /W4 /WX /permissive-)
set_target_properties(fallout76_dlss_frame_gen_ngx_bridge PROPERTIES OUTPUT_NAME nvngx PREFIX ""
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/ngx_bridge/$<CONFIG>")
add_dependencies(xscal_dlss_frame_gen_plugin fallout76_dlss_frame_gen_ngx_bridge)
add_custom_command(TARGET xscal_dlss_frame_gen_plugin POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/dlss_nr"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:fallout76_dlss_frame_gen_ngx_bridge>"
        "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/upscalers/dlss_nr/nvngx.dll"
    VERBATIM)

# Framegen.Pack2 is what ships: xScal extracts it to Data/XSCAL/Framegen and loads the DLL
# from there. Added last so it runs after signing and all the copies above.
find_program(FALLOUT76_DLSS_FRAME_GEN_PYTHON NAMES python3 REQUIRED NO_CMAKE_FIND_ROOT_PATH)
add_custom_command(TARGET xscal_dlss_frame_gen_plugin POST_BUILD
    COMMAND "${FALLOUT76_DLSS_FRAME_GEN_PYTHON}" -I
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/pack_upscalers.py" --pack2
        "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>"
        "$<TARGET_FILE_DIR:xscal_dlss_frame_gen_plugin>/Framegen.Pack2"
        "$<TARGET_FILE_NAME:xscal_dlss_frame_gen_plugin>"
        "$<TARGET_FILE_NAME:xscal_dlss_frame_gen_plugin>.sig"
        Fallout76_DLSSFrameGen.ini.example
        upscalers
    VERBATIM)

if(XSCAL_BUILD_PLUGIN_TESTS)
    add_subdirectory(tests)
endif()
