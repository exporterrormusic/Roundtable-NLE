# Keep these translation units separate from unity batches. This also
# confines the portable defaults to the modules that use them.
set(editor_sources
    core/AppPaths.cpp
    core/audiosync/AutoSync.cpp
    core/audiosync/AutoSyncAlign.cpp
    core/audiosync/ExportPlan.cpp
    core/command/CompoundCommand.cpp
    core/decode/VideoDecoder.cpp
    core/decode/VideoDecoderDecode.cpp
    core/decode/VideoDecoderInit.cpp
    core/project/AutoSave.cpp
    core/project/ProjectSerializerIO.cpp
    core/project/schema/ClipSchemas.cpp
    gpu/CompositeServiceFrameStages.cpp
    ui/App.cpp
    ui/MainWindowUIBuild.cpp
    ui/MainWindowUINav.cpp
    ui/panels/audio/AudioSync.cpp
    ui/panels/audio/AudioSyncData.cpp
    ui/panels/audio/AudioSyncExport.cpp
    ui/panels/audio/AudioSyncFileList.cpp
    ui/panels/audio/AudioSyncHandlers.cpp
    ui/panels/audio/AudioSyncPopulateCards.cpp
    ui/panels/audio/AudioSyncState.cpp
    ui/panels/audio/AudioSyncUI.cpp
    ui/panels/captions/CaptionsPanel.cpp
    ui/panels/characters/ShotComposerLibrary.cpp
    ui/panels/comfy/ComfyPanelAssemble.cpp
    ui/panels/comfy/ComfyPanelRender.cpp
    ui/panels/export/ExportPanel.cpp
    ui/panels/export/ExportPanelRun.cpp
    ui/panels/export/ExportPanelTransport.cpp
    ui/panels/monitors/ProgramMonitor.cpp
    ui/panels/timeline/DockEdgeDragWatcher.cpp
    ui/panels/timeline/DockLayoutManager.cpp
    ui/panels/timeline/OverlayControllerHandlers.cpp
    ui/panels/timeline/TimelinePanelMouse.cpp
    ui/panels/timeline/TimelineWorkspacePanels.cpp
    ui/panels/timeline/TimelineWorkspacePanelsLayout.cpp
    ui/QtHelpers.cpp
    ui/Theme.cpp
    ui/viewport/TransformOverlayInlineText.cpp
    ui/viewport/VulkanViewport.cpp
    ui/viewport/VulkanViewportSetup.cpp
)
foreach(file IN LISTS editor_sources)
    string(REGEX MATCH "^[a-z]+" library "${file}")
    if(TARGET roundtable_${library})
        set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/${file}" TARGET_DIRECTORY roundtable_${library}
            PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
        if(ROUNDTABLE_PORTABLE_EDITOR)
            set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/${file}" TARGET_DIRECTORY roundtable_${library}
                APPEND PROPERTY COMPILE_DEFINITIONS ROUNDTABLE_PORTABLE_EDITOR)
        endif()
    endif()
endforeach()
