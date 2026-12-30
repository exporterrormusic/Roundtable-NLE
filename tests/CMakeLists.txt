cmake_minimum_required(VERSION 3.28)

# ─── Tests ────────────────────────────────────────────────────────────────────
# Uses Google Test (fetched via FetchContent in third_party/)

include(GoogleTest)

# Test exes and their Qt/FFmpeg DLLs are colocated in
# ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/$<CONFIG> (windeployqt + copy_ffmpeg_dlls
# below), so tests need no PATH setup.  PRE_TEST discovery defers running the
# exes from build time to ctest time, after those deploy steps have run.
set(_QT_BIN_DIR "${CMAKE_SOURCE_DIR}/third_party/qt/6.8.3/msvc2022_64/bin")
set(_WINDEPLOYQT "${_QT_BIN_DIR}/windeployqt.exe")
set(_TEST_DISCOVERY_PROPS DISCOVERY_MODE PRE_TEST)

function(configure_roundtable_test target)
    set(options USES_QT)
    set(oneValue GROUP)
    cmake_parse_arguments(CRT "${options}" "${oneValue}" "" ${ARGN})
    if (NOT CRT_GROUP)
        set(CRT_GROUP core)
    endif()

    if (CRT_USES_QT)
        get_property(_qt_deploy_target GLOBAL PROPERTY ROUNDTABLE_QT_TEST_DEPLOY_TARGET)

        if (NOT _qt_deploy_target)
            set(_qt_deploy_target roundtable_qt_test_runtime)
            set_property(GLOBAL PROPERTY ROUNDTABLE_QT_TEST_DEPLOY_TARGET ${_qt_deploy_target})

            add_custom_target(${_qt_deploy_target} ALL
                DEPENDS ${target}
                COMMAND ${CMAKE_COMMAND} -E make_directory
                    "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/$<CONFIG>/platforms"
                COMMAND "${_WINDEPLOYQT}"
                    --dir "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/$<CONFIG>"
                    --no-compiler-runtime
                    --no-system-d3d-compiler
                    --no-translations
                    "$<TARGET_FILE:${target}>"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${_QT_BIN_DIR}/Qt6Test.dll"
                    "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/$<CONFIG>/"
                # windeployqt only deploys the windows plugin; tests that set
                # QT_QPA_PLATFORM=offscreen abort behind a hidden error box without it.
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${_QT_BIN_DIR}/../plugins/platforms/qoffscreen.dll"
                    "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/$<CONFIG>/platforms/"
            )

            if (TARGET copy_ffmpeg_dlls)
                add_dependencies(${_qt_deploy_target} copy_ffmpeg_dlls)
            endif()
        else()
            add_dependencies(${_qt_deploy_target} ${target})
        endif()
    endif()

    # LABELS lets CI run only the deterministic, headless-safe "core" group
    # (ctest -L core) while still BUILDING every test for compile coverage.
    gtest_discover_tests(${target} ${_TEST_DISCOVERY_PROPS}
        PROPERTIES LABELS ${CRT_GROUP})
endfunction()

# ─── Helper: add_roundtable_test(name LIBS lib1 lib2 ... [USES_QT]) ──────────
# Creates an executable, links libraries + GTest, and registers with CTest.
function(add_roundtable_test name)
    set(options USES_QT)
    set(oneValue GROUP)
    cmake_parse_arguments(ART "${options}" "${oneValue}" "LIBS" ${ARGN})
    if (NOT ART_GROUP)
        set(ART_GROUP core)
    endif()

    # Test sources live in a subfolder named for their run-group, which is
    # also the source library they exercise: core/ gpu/ export/ ui/
    # (mirrors src/).  The group thus selects BOTH the ctest LABEL and the
    # source path — adding a test = drop test_X.cpp into tests/<group>/ and
    # call add_roundtable_test(test_X LIBS ... [GROUP <group>]).
    add_executable(${name} ${ART_GROUP}/${name}.cpp)
    target_link_libraries(${name} PRIVATE ${ART_LIBS} GTest::gtest_main)

    if(ART_USES_QT)
        target_link_libraries(${name} PRIVATE Qt6::Test)
        configure_roundtable_test(${name} USES_QT GROUP ${ART_GROUP})
    else()
        configure_roundtable_test(${name} GROUP ${ART_GROUP})
    endif()
endfunction()

# ─── Test targets ─────────────────────────────────────────────────────────────

# Core-only tests
add_roundtable_test(test_timeline      LIBS roundtable_core)
add_roundtable_test(test_keyframe      LIBS roundtable_core)
add_roundtable_test(test_adaptive_quality LIBS roundtable_core)
add_roundtable_test(test_clips         LIBS roundtable_core)
add_roundtable_test(test_color_conversion LIBS roundtable_core)
add_roundtable_test(test_video_frame_mapping LIBS roundtable_core)
add_roundtable_test(test_corridorkey LIBS roundtable_core)
# Runs the bundled ffmpeg against the app's VideoDecoder (frame-exact renders).
add_roundtable_test(test_corridorkey_extract LIBS roundtable_core)
add_roundtable_test(test_convert_decoded_frame LIBS roundtable_core)
add_roundtable_test(test_video_decoder_seek LIBS roundtable_core)
add_roundtable_test(test_decoder_pictures LIBS roundtable_core)
add_roundtable_test(test_frame_label LIBS roundtable_core)
add_roundtable_test(test_composite_hold LIBS roundtable_core)
add_roundtable_test(test_auto_sync LIBS roundtable_core)
add_roundtable_test(test_clip_playback LIBS roundtable_core)
add_roundtable_test(test_export_plan LIBS roundtable_core)
add_roundtable_test(test_threaded_sws LIBS roundtable_core)
add_roundtable_test(test_av1_decode LIBS roundtable_core)
add_roundtable_test(test_render_complexity LIBS roundtable_core)
add_roundtable_test(test_passthrough_eligibility LIBS roundtable_core)
add_roundtable_test(test_render_state_hash LIBS roundtable_core)
add_roundtable_test(test_model_snapshot LIBS roundtable_core)
add_roundtable_test(test_edit_session LIBS roundtable_core)
add_roundtable_test(test_frame_time LIBS roundtable_core)
add_roundtable_test(test_segment_render_cache LIBS roundtable_core)
add_roundtable_test(test_command       LIBS roundtable_core)
add_roundtable_test(test_project       LIBS roundtable_core)
add_roundtable_test(test_project_format LIBS roundtable_core)
add_roundtable_test(test_record_io     LIBS roundtable_core)
# The corpus test reads real projects from projects/ and artifacts/ (local,
# never committed) unless ROUNDTABLE_PROJECT_CORPUS points elsewhere.
target_compile_definitions(test_project_format PRIVATE
    ROUNDTABLE_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
# The frozen v47 writer (tests/support): the oracle for the v48 records and
# the maker of old-version files for migration tests.
foreach(_legacy_writer_test test_project test_project_format)
    target_sources(${_legacy_writer_test} PRIVATE support/LegacyProjectWriterV47.cpp)
    target_include_directories(${_legacy_writer_test} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
endforeach()
add_roundtable_test(test_performance_profile LIBS roundtable_gpu roundtable_core)
add_roundtable_test(test_audio         LIBS roundtable_core)
add_roundtable_test(test_spine         LIBS roundtable_gpu roundtable_core)
add_roundtable_test(test_timeline_ui   LIBS roundtable_core)
add_roundtable_test(test_timeline_edit LIBS roundtable_core)
add_roundtable_test(test_transport     LIBS roundtable_core)
add_roundtable_test(test_effects       LIBS roundtable_core)
add_roundtable_test(test_audiofx       LIBS roundtable_core)
add_roundtable_test(test_sample_buffer LIBS roundtable_core)
add_roundtable_test(test_audio_sync    LIBS roundtable_core)
add_roundtable_test(test_autosave      LIBS roundtable_core)
add_roundtable_test(test_integration   LIBS roundtable_core)
# Pulls in AnimationVideoCache → SpinePrerenderer, whose GPU render path
# references roundtable_gpu symbols; the tests themselves need no Vulkan.
add_roundtable_test(test_animation_video_cache LIBS roundtable_gpu roundtable_core)
# Both pull in roundtable_core TUs that reference roundtable_gpu symbols
# (MediaPool prefetch -> Nv12Converter/GpuScheduler; FrameProducer ->
# GpuContext::get()), so they need roundtable_gpu at link time. Neither
# creates a device at run time, so they stay headless-safe ("core" group).
add_roundtable_test(test_media_source_service LIBS roundtable_gpu roundtable_core)
add_roundtable_test(test_worker_shutdown LIBS roundtable_gpu roundtable_core)
add_roundtable_test(test_worker_thread LIBS roundtable_core)
add_roundtable_test(test_shutdown_report LIBS roundtable_core)
add_roundtable_test(test_playback_scheduler   LIBS roundtable_gpu roundtable_core)
# CPU-only mask rasterizer (effects/CpuComposite in core)
add_roundtable_test(test_mask_raster          LIBS roundtable_core)
# UI hang watchdog (Windows x64; ~7 s — it waits out the stall threshold)
add_roundtable_test(test_hang_watchdog        LIBS roundtable_core)

# GPU tests — need a real Vulkan device, so NOT in the headless CI "core" run.
add_roundtable_test(test_decoder       LIBS roundtable_gpu roundtable_core GROUP gpu)
add_roundtable_test(test_export_decode LIBS roundtable_gpu roundtable_core GROUP gpu)
add_roundtable_test(test_frame_request LIBS roundtable_gpu roundtable_core GROUP gpu)
add_roundtable_test(test_rgb_to_nv12 LIBS roundtable_gpu roundtable_core GROUP gpu)
add_roundtable_test(test_nv12_converter LIBS roundtable_gpu roundtable_core GROUP gpu)
add_roundtable_test(test_gpu_spine     LIBS roundtable_gpu roundtable_core GROUP gpu)
add_roundtable_test(test_compositor    LIBS roundtable_gpu roundtable_core GROUP gpu)
target_compile_definitions(test_compositor PRIVATE
    ROUNDTABLE_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
add_roundtable_test(test_gpu_resource_manager LIBS roundtable_gpu roundtable_core GROUP gpu)
add_roundtable_test(test_render_soak   LIBS roundtable_gpu roundtable_core GROUP gpu)

# Export tests
add_roundtable_test(test_export        LIBS roundtable_export roundtable_core GROUP export)
add_roundtable_test(test_audio_mix_stream LIBS roundtable_export roundtable_core GROUP export)
add_roundtable_test(test_rgba16f_pack  LIBS roundtable_export roundtable_core GROUP export)

# UI tests (Qt required)
add_roundtable_test(test_monitors        LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_media_task_queue LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_notification_center LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
# Ultra Key's CorridorKey row; CorridorKeyLive.* (real setup + GPU render) is opt-in.
add_roundtable_test(test_corridorkey_panel LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_project_bin     LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_properties      LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_edit_gestures   LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_timeline_drags  LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_workspace_wiring LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_media_warmup    LIBS roundtable_ui roundtable_gpu roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_monitor_overlay_drags LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_shot_composer   LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_waveform        LIBS roundtable_ui roundtable_gpu roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_keyframe_editor LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_project_panel   LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_library_files   LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_library_import  LIBS roundtable_ui roundtable_export roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_main_window     LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_render_policy   LIBS roundtable_ui roundtable_gpu roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_history_panel   LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
# Whole-timeline pixel regression harness (needs Vulkan; skips without).
# Golden PNGs live in tests/golden; ROUNDTABLE_GOLDEN_UPDATE=1 rewrites them.
add_roundtable_test(test_golden_frames   LIBS roundtable_ui roundtable_export roundtable_gpu roundtable_core USES_QT GROUP ui)
target_compile_definitions(test_golden_frames PRIVATE
    ROUNDTABLE_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/golden"
    ROUNDTABLE_GOLDEN_FAILURE_DIR="${CMAKE_BINARY_DIR}/golden_failures")
add_roundtable_test(test_mask_tracker    LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
# Pure QtCore JSON logic: headless + deterministic, so it gates CI.
add_roundtable_test(test_comfy_workflow LIBS roundtable_ui roundtable_export roundtable_core USES_QT GROUP core)
# Batch runner against an in-process fake ComfyUI HTTP server (localhost only).
add_roundtable_test(test_comfy_runner   LIBS roundtable_ui roundtable_export roundtable_core USES_QT GROUP core)
# Transcription run sequencing with a fake transcribe function.
add_roundtable_test(test_transcription_runner LIBS roundtable_ui roundtable_export roundtable_core USES_QT GROUP core)
# AudioSync's background sample decode with a fake decoder.
add_roundtable_test(test_audio_sample_loader LIBS roundtable_ui roundtable_export roundtable_core USES_QT GROUP core)
# AudioSync's use of the shared AudioEngine (an engine with no device).
add_roundtable_test(test_audio_sync_player LIBS roundtable_ui roundtable_export roundtable_core USES_QT GROUP core)
add_roundtable_test(test_update_checker LIBS roundtable_ui roundtable_export roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_comfy_panel LIBS roundtable_ui roundtable_export roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_video_frame_grabber LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_manual_match_dialog LIBS roundtable_ui roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_voice_generation LIBS roundtable_ui roundtable_export roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_audio_sync_match LIBS roundtable_ui roundtable_export roundtable_core USES_QT GROUP ui)
add_roundtable_test(test_audio_sync_workflow LIBS roundtable_ui roundtable_export roundtable_core USES_QT GROUP ui)
# Service lifecycle tests drive a protocol-compatible fake worker.
target_compile_definitions(test_voice_generation PRIVATE
    ROUNDTABLE_FAKE_VOICE_WORKER="${CMAKE_CURRENT_SOURCE_DIR}/ui/fake_voice_worker.py")
