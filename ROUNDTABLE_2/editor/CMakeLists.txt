find_package(Qt6 6.8 REQUIRED COMPONENTS Widgets Network Test)
# Keep the established portable filename for existing copies and shortcuts.
# The binary is the normal application target with portable data paths enabled.
set(repo "${CMAKE_SOURCE_DIR}")
set(studio "${CMAKE_CURRENT_LIST_DIR}")
add_custom_target(Roundtable2
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:roundtable>" "$<TARGET_FILE_DIR:roundtable>/Roundtable2.exe"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_BINARY_DIR}/shaders" "$<TARGET_FILE_DIR:roundtable>/shaders"
    DEPENDS roundtable VERBATIM)
add_test(NAME studio_workspace COMMAND roundtable --capture-workspace "${CMAKE_BINARY_DIR}/workspace.bin")
set_tests_properties(studio_workspace PROPERTIES TIMEOUT 90)
# Normal editing builds only need the editor and runtime assets.
add_custom_target(StudioChecks)
add_dependencies(StudioChecks Roundtable2)
add_executable(StudioEpisodes "${studio}/../tests/episodes.cpp")
target_link_libraries(StudioEpisodes PRIVATE roundtable_core Qt6::Core)
add_executable(StudioSync "${studio}/../tests/SyncProbe.cpp" "${studio}/../preview/scratch.cpp")
target_link_libraries(StudioSync PRIVATE roundtable_ui Qt6::Test sapi ole32 winmm)
add_executable(StudioDocks "${studio}/../tests/docks.cpp")
target_include_directories(StudioDocks PRIVATE "${studio}/../preview")
target_link_libraries(StudioDocks PRIVATE roundtable_ui Qt6::Test)
foreach(test IN ITEMS StudioEpisodes StudioSync StudioDocks)
    set_target_properties(${test} PROPERTIES UNITY_BUILD OFF)
    add_dependencies(StudioChecks ${test})
endforeach()
add_test(NAME studio_episodes COMMAND StudioEpisodes "${repo}/projects")
add_test(NAME studio_sync COMMAND StudioSync)
add_test(NAME studio_docks COMMAND StudioDocks)
add_test(NAME studio_gpu COMMAND roundtable --capture-workspace "${CMAKE_BINARY_DIR}/gpu.bin" --check-gpu)
set_tests_properties(studio_gpu studio_workspace PROPERTIES TIMEOUT 100 ENVIRONMENT "ROUNDTABLE_LOG_LEVEL=info" RUN_SERIAL TRUE)
set_tests_properties(studio_episodes studio_sync studio_docks PROPERTIES TIMEOUT 90)
# Deploy the supported Visual C++ runtime with the application.
set(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS_SKIP TRUE)
include(InstallRequiredSystemLibraries)
if(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS)
    add_custom_command(TARGET Roundtable2 POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS} "$<TARGET_FILE_DIR:roundtable>" VERBATIM)
endif()
file(GLOB episodes LIST_DIRECTORIES false "${repo}/projects/*/*.rtp")
if(episodes)
    list(SORT episodes COMPARE NATURAL ORDER DESCENDING)
    list(GET episodes 0 example)
    add_test(NAME studio_open_copy COMMAND roundtable --capture-workspace "${CMAKE_BINARY_DIR}/episode.bin" --check-gpu --check-episode "${example}")
    set_tests_properties(studio_open_copy PROPERTIES TIMEOUT 145 ENVIRONMENT "ROUNDTABLE_LOG_LEVEL=info" RUN_SERIAL TRUE)
endif()


# PortAudio's legacy CMake policy can leave RuntimeLibrary empty, which makes
# cl.exe select the static CRT. Match Qt and the rest of this editor explicitly.
if(MSVC AND TARGET portaudio_static)
    target_compile_options(portaudio_static PRIVATE "/MD$<$<CONFIG:Debug>:d>")
endif()

if(TARGET test_timeline)
    add_custom_target(StudioComparison)
    add_dependencies(StudioComparison test_timeline test_timeline_edit test_project_format
        test_audio test_audiofx test_audio_mix_stream test_audio_sync_match test_playback_scheduler
        test_transport test_export_plan test_export test_comfy_workflow)
    if(STUDIO_COMPARE)
        add_dependencies(Roundtable2 StudioComparison)
    endif()
endif()


add_executable(StudioLayouts "${studio}/../tests/layouts.cpp")
target_link_libraries(StudioLayouts PRIVATE Qt6::Widgets)
add_dependencies(StudioChecks StudioLayouts)
add_test(NAME studio_layouts COMMAND StudioLayouts)
set_tests_properties(studio_layouts PROPERTIES TIMEOUT 35)


if(EXISTS "${CMAKE_BINARY_DIR}/bin/Release/assets/OriginalLayouts.ini")
    add_test(NAME studio_imported_layouts COMMAND roundtable --capture-workspace "${CMAKE_BINARY_DIR}/layouts.bin" --check-layouts)
    set_tests_properties(studio_imported_layouts PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE ENVIRONMENT "ROUNDTABLE_LOG_LEVEL=info")
endif()


add_executable(StudioSpeech "${studio}/../tests/speech.cpp" "${studio}/../preview/scratch.cpp")
set_target_properties(StudioSpeech PROPERTIES UNITY_BUILD OFF)
target_link_libraries(StudioSpeech PRIVATE roundtable_ui sapi ole32 winmm)
add_dependencies(StudioChecks StudioSpeech)
add_test(NAME studio_speech COMMAND StudioSpeech)
set_tests_properties(studio_speech PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE)


# All registered test executables from the production dependency graph.
add_custom_target(StudioRegression)
get_property(regressionTargets DIRECTORY "${repo}/tests" PROPERTY BUILDSYSTEM_TARGETS)
set(regressionNames "")
foreach(t IN LISTS regressionTargets)
    if(t MATCHES "^test_")
        add_dependencies(StudioRegression ${t})
        string(APPEND regressionNames "${t}\n")
    endif()
endforeach()
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/regression.txt" CONTENT "@regressionNames@" @ONLY)


add_executable(StudioRender "${studio}/../tests/render.cpp")
target_link_libraries(StudioRender PRIVATE roundtable_ui Qt6::Gui)
add_dependencies(StudioChecks StudioRender)


if(WIN32 AND TARGET test_main_window)
    target_sources(test_main_window PRIVATE "${studio}/../tests/WindowTrace.cpp")
    target_link_libraries(test_main_window PRIVATE dbghelp)
endif()


add_executable(StudioContracts "${studio}/../tests/Contracts.cpp")
target_link_libraries(StudioContracts PRIVATE roundtable_ui Qt6::Test sapi ole32 winmm)
target_compile_definitions(StudioContracts PRIVATE STUDIO_SOURCE="${repo}")
add_dependencies(StudioChecks StudioContracts)
add_test(NAME studio_contracts COMMAND StudioContracts)
set_tests_properties(studio_contracts PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
