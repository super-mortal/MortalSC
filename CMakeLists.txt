cmake_minimum_required(VERSION 3.24)
project(MortalSC VERSION 0.15.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

enable_testing()

# ---------------------------------------------------------------------------
# mortal_core: Native Windows recording static library (no UI dependencies)
# ---------------------------------------------------------------------------
add_library(mortal_core STATIC
    src/core/src/utf8_util.cpp
    src/core/src/state_machine.cpp
    src/core/src/timeline.cpp
    src/core/src/config.cpp
    src/core/src/hotkeys.cpp
    src/core/src/selection_geometry.cpp
    src/core/src/space_estimate.cpp
    src/core/src/camera_tiers.cpp
    src/core/src/feature_support.cpp
    src/core/src/prompter.cpp
    src/core/src/desktop_guard.cpp
    src/core/src/app_paths.cpp
    src/core/src/app_config.cpp
    src/core/src/cli_args.cpp
    src/core/src/markers.cpp
    src/core/src/logger.cpp
    src/core/src/device_enumerator.cpp
    src/core/src/audio_mixer.cpp
    src/core/src/camera_capture.cpp
    src/core/src/recorder.cpp
    src/core/src/mp4_verifier.cpp
    src/core/src/clip_exporter.cpp
    src/core/src/recording_library.cpp
    src/core/src/json_lite.cpp
    src/core/src/mp4_duration.cpp
    src/core/src/project.cpp
    src/core/src/project_export.cpp
    src/core/src/cursor_motion.cpp
    src/core/src/frame_compositor.cpp
    src/core/src/recording_events.cpp
    src/core/src/wav_writer.cpp
    src/core/src/recovery.cpp
    src/core/src/file_uri.cpp
    src/core/src/edit_timeline.cpp
    src/core/src/motion_track.cpp
    src/core/src/media_cache.cpp
    src/core/src/export_shared.cpp
    src/core/src/timeline_export.cpp
    src/core/src/timeline_preview.cpp
    src/core/src/canvas_layout.cpp
    src/core/src/canvas_background.cpp
    src/core/src/mockup_frame.cpp
    src/core/src/camera_post.cpp
    src/core/src/scene_preset.cpp
    src/core/src/scene_timeline.cpp
    src/core/src/sound_synth.cpp
    src/core/src/audio_mix.cpp
    src/core/src/audio_file_reader.cpp
    src/core/src/audio_mix_engine.cpp
    src/core/src/audio_loudness_cache.cpp
    src/core/src/audio_player.cpp
    src/core/src/audio_session.cpp
    src/core/src/visual_timeline.cpp
    src/core/src/visual_assets.cpp
    src/core/src/transcript_audio_source.cpp
    src/core/src/acoustic_pause.cpp
    src/core/src/subtitle_track.cpp
    src/core/src/speech_transcriber.cpp
    src/core/src/mcp_protocol.cpp
    src/core/src/mcp_tools.cpp
    src/core/src/mcp_document.cpp
    src/core/src/mcp_snapshot.cpp
    src/core/src/mcp_bridge.cpp
)

target_include_directories(mortal_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/core/include
)

target_compile_definitions(mortal_core
    PRIVATE
        UNICODE
        _UNICODE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
)

if(MSVC)
    target_compile_options(mortal_core PRIVATE
        /W3
        /EHsc
        /utf-8
        /permissive-
        /Zc:__cplusplus
    )
endif()

target_link_libraries(mortal_core
    PUBLIC
        d3d11
        d2d1
        dwrite
        dxgi
        windowscodecs
        mfplat
        mfreadwrite
        mfuuid
        mf
        ole32
        avrt
        mmdevapi
        windowsapp
        user32
        gdi32
        dwmapi
        shcore
        shell32
        propsys
        strmiids
        uiautomationcore
        winhttp
        crypt32
        advapi32
        bcrypt
)

# ---------------------------------------------------------------------------
# mortalsc-cli: Headless CLI recorder & native MP4 verifier
# ---------------------------------------------------------------------------
add_executable(mortalsc-cli
    src/cli/main.cpp
)

target_compile_definitions(mortalsc-cli PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

if(MSVC)
    target_compile_options(mortalsc-cli PRIVATE
        /W3
        /EHsc
        /utf-8
        /permissive-
        /Zc:__cplusplus
    )
endif()

target_link_libraries(mortalsc-cli PRIVATE mortal_core)

# ---------------------------------------------------------------------------
# mortal_core_tests: Core logic unit tests
# ---------------------------------------------------------------------------
add_executable(mortal_core_tests
    tests/core_tests.cpp
    tests/media_synth.cpp
)

target_compile_definitions(mortal_core_tests PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

if(MSVC)
    target_compile_options(mortal_core_tests PRIVATE
        /W3
        /EHsc
        /utf-8
        /permissive-
        /Zc:__cplusplus
    )
endif()

target_link_libraries(mortal_core_tests PRIVATE mortal_core)

add_test(NAME mortal_core_tests COMMAND mortal_core_tests)

# ---------------------------------------------------------------------------
# mortal_v010_foundation_tests: Independent v0.10 foundation unit tests
# ---------------------------------------------------------------------------
add_executable(mortal_v010_foundation_tests
    tests/v010_foundation_tests.cpp
)

target_compile_definitions(mortal_v010_foundation_tests PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

if(MSVC)
    target_compile_options(mortal_v010_foundation_tests PRIVATE
        /W3
        /EHsc
        /utf-8
        /permissive-
        /Zc:__cplusplus
    )
endif()

target_link_libraries(mortal_v010_foundation_tests PRIVATE mortal_core)

add_test(NAME mortal_v010_foundation_tests COMMAND mortal_v010_foundation_tests)

# ---------------------------------------------------------------------------
# mortal_v012_visual_tests: Independent v0.12 visual overlay unit tests
# ---------------------------------------------------------------------------
add_executable(mortal_v012_visual_tests
    tests/v012_visual_tests.cpp
    tests/media_synth.cpp
)

target_compile_definitions(mortal_v012_visual_tests PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

if(MSVC)
    target_compile_options(mortal_v012_visual_tests PRIVATE
        /W3
        /EHsc
        /utf-8
        /permissive-
        /Zc:__cplusplus
    )
endif()

target_link_libraries(mortal_v012_visual_tests PRIVATE mortal_core)

add_test(NAME mortal_v012_visual_tests COMMAND mortal_v012_visual_tests)

# ---------------------------------------------------------------------------
# mortal_v013_subtitle_tests: Independent v0.13 acoustic pause, subtitle & ASR unit tests
# ---------------------------------------------------------------------------
add_executable(mortal_v013_subtitle_tests
    tests/v013_subtitle_tests.cpp
    tests/media_synth.cpp
)

target_compile_definitions(mortal_v013_subtitle_tests PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

if(MSVC)
    target_compile_options(mortal_v013_subtitle_tests PRIVATE
        /W3
        /EHsc
        /utf-8
        /permissive-
        /Zc:__cplusplus
    )
endif()

target_link_libraries(mortal_v013_subtitle_tests PRIVATE mortal_core)

add_test(NAME mortal_v013_subtitle_tests COMMAND mortal_v013_subtitle_tests)

# ---------------------------------------------------------------------------
# mortalsc-mcp: v0.15 local stdio MCP (JSON-RPC 2.0) server for AI editing
# assistants; standalone on a package or bridged into the open editor
# ---------------------------------------------------------------------------
add_executable(mortalsc-mcp
    src/mcp/main.cpp
)

target_compile_definitions(mortalsc-mcp PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

if(MSVC)
    target_compile_options(mortalsc-mcp PRIVATE
        /W3
        /EHsc
        /utf-8
        /permissive-
        /Zc:__cplusplus
    )
endif()

target_link_libraries(mortalsc-mcp PRIVATE mortal_core)

# ---------------------------------------------------------------------------
# mortal_v015_mcp_tests: Independent v0.15 MCP protocol, revision, round-undo
# and bridge security unit tests
# ---------------------------------------------------------------------------
add_executable(mortal_v015_mcp_tests
    tests/v015_mcp_tests.cpp
    tests/media_synth.cpp
)

target_compile_definitions(mortal_v015_mcp_tests PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

if(MSVC)
    target_compile_options(mortal_v015_mcp_tests PRIVATE
        /W3
        /EHsc
        /utf-8
        /permissive-
        /Zc:__cplusplus
    )
endif()

target_link_libraries(mortal_v015_mcp_tests PRIVATE mortal_core)

add_test(NAME mortal_v015_mcp_tests COMMAND mortal_v015_mcp_tests)
