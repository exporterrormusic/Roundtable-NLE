# Optional validation against the previously built Release libraries.
set(studio "${CMAKE_CURRENT_LIST_DIR}")
include("${repo}/src/EditorSources.cmake")
foreach(file IN LISTS editor_sources)
    target_sources(StudioCheck PRIVATE "${repo}/src/${file}")
endforeach()
