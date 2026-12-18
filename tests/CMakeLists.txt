function(dlss_frame_gen_core_test target)
    add_executable(${target} ${ARGN})
    target_link_libraries(${target} PRIVATE fallout76_dlss_frame_gen_core)
    target_compile_options(${target} PRIVATE /W4 /WX /permissive- /Zc:__cplusplus)
    set_target_properties(${target} PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endfunction()

dlss_frame_gen_core_test(offset_profile_tests offset_profile_tests.cpp)
add_test(NAME offset_profile_tests COMMAND offset_profile_tests)
set_tests_properties(offset_profile_tests PROPERTIES TIMEOUT 30)

if(TARGET fallout76_dlss_frame_gen_mfg_core)
    dlss_frame_gen_core_test(rtx40_mfg_tests rtx40_mfg_tests.cpp)
    add_test(NAME rtx40_mfg_tests COMMAND rtx40_mfg_tests)
    set_tests_properties(rtx40_mfg_tests PROPERTIES TIMEOUT 30)
endif()

dlss_frame_gen_core_test(translation_lifetime_tests translation_lifetime.cpp)
# needs the Windows import library for the dxgi target
target_link_libraries(translation_lifetime_tests PRIVATE dxgi.lib user32)
add_test(NAME translation_lifetime_warp COMMAND translation_lifetime_tests)
add_test(NAME translation_retention_warp COMMAND translation_lifetime_tests --retention)
add_test(NAME translation_off_thread_release_warp
    COMMAND translation_lifetime_tests --off-thread-release)
add_test(NAME translation_fullscreen_target_warp
    COMMAND translation_lifetime_tests --fullscreen-target)

dlss_frame_gen_core_test(d3d11_capture_tests d3d11_capture_tests.cpp)
add_test(NAME d3d11_capture_warp COMMAND d3d11_capture_tests)

dlss_frame_gen_core_test(dlss_textures_tests dlss_textures_tests.cpp)
target_link_libraries(dlss_textures_tests PRIVATE d3d11.lib)
add_test(NAME dlss_textures_warp COMMAND dlss_textures_tests)
set_tests_properties(dlss_textures_warp PROPERTIES TIMEOUT 30)

dlss_frame_gen_core_test(dlss_scene_tests dlss_scene_tests.cpp)
target_link_libraries(dlss_scene_tests PRIVATE d3d11.lib)
add_test(NAME dlss_scene_warp COMMAND dlss_scene_tests)
set_tests_properties(dlss_scene_warp PROPERTIES TIMEOUT 30)

dlss_frame_gen_core_test(fallout76_dlss_frame_gen_tests
    main.cpp
    frame_camera_constants_tests.cpp
    streamline_frame_coordinator_tests.cpp
)
target_link_libraries(fallout76_dlss_frame_gen_tests PRIVATE dxgi.lib)
target_include_directories(fallout76_dlss_frame_gen_tests PRIVATE
    "${FALLOUT76_DLSS_FRAME_GEN_STREAMLINE_ROOT}/include")
add_test(NAME fallout76_dlss_frame_gen_tests COMMAND fallout76_dlss_frame_gen_tests)

dlss_frame_gen_core_test(presenter_harness presenter_harness.cpp)
target_include_directories(presenter_harness PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(presenter_harness PRIVATE user32)
add_test(NAME native_d3d11_off_warp COMMAND presenter_harness --native-off)
add_test(NAME native_dlss_warp COMMAND presenter_harness --native-dlss)
set_tests_properties(native_dlss_warp PROPERTIES TIMEOUT 30)

dlss_frame_gen_core_test(frame_generation_ui_tests frame_generation_ui.cpp)
target_link_libraries(frame_generation_ui_tests PRIVATE dxgi.lib)
add_test(NAME frame_generation_ui_warp COMMAND frame_generation_ui_tests)

dlss_frame_gen_core_test(frame_generation_present_tests frame_generation_present_tests.cpp)
target_sources(frame_generation_present_tests PRIVATE
    "${FALLOUT76_DLSS_FRAME_GEN_DEPTH_SHADER_HEADER}")
target_include_directories(frame_generation_present_tests PRIVATE
    "${FALLOUT76_DLSS_FRAME_GEN_GENERATED_DIR}")
target_link_libraries(frame_generation_present_tests PRIVATE dxgi.lib)
add_test(NAME frame_generation_present_warp COMMAND frame_generation_present_tests)

dlss_frame_gen_core_test(upscaling_settings_tests upscaling_settings_tests.cpp)
add_test(NAME upscaling_settings_tests COMMAND upscaling_settings_tests)

set_tests_properties(
    translation_lifetime_warp
    translation_retention_warp
    translation_off_thread_release_warp
    translation_fullscreen_target_warp
    d3d11_capture_warp
    fallout76_dlss_frame_gen_tests
    native_d3d11_off_warp
    frame_generation_ui_warp
    frame_generation_present_warp
    upscaling_settings_tests
    PROPERTIES TIMEOUT 30
)
