cmake_minimum_required(VERSION 3.24)
project(RoundtablePreview LANGUAGES CXX)
find_package(Qt6 6.8 COMPONENTS Widgets Test REQUIRED)
add_executable(RoundtablePreview WIN32 preview/main.cpp preview/timeline.cpp)
target_compile_features(RoundtablePreview PRIVATE cxx_std_23)
target_link_libraries(RoundtablePreview PRIVATE Qt6::Widgets Qt6::Test)
target_compile_options(RoundtablePreview PRIVATE /utf-8 /permissive-)
set(dest "$<TARGET_FILE_DIR:RoundtablePreview>")
foreach(module Core Gui Widgets Test)
  add_custom_command(TARGET RoundtablePreview POST_BUILD COMMAND
    ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:Qt6::${module}>" "${dest}")
endforeach()
foreach(plugin QWindowsIntegrationPlugin)
  add_custom_command(TARGET RoundtablePreview POST_BUILD COMMAND
    ${CMAKE_COMMAND} -E make_directory "${dest}/platforms" COMMAND
    ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:Qt6::${plugin}>" "${dest}/platforms/")
endforeach()
set(shots "${CMAKE_CURRENT_SOURCE_DIR}/../assets/presets/shots/thumbnails")
foreach(shot "Chime (Close-Up)" "Crown (Close-Up)" "Kilo (Close-Up)" "Crown (Wide)" "Chime (Default)" "Kilo (Default)")
  if(EXISTS "${shots}/${shot}.png")
    add_custom_command(TARGET RoundtablePreview POST_BUILD COMMAND
      ${CMAKE_COMMAND} -E copy_if_different "${shots}/${shot}.png" "${dest}" VERBATIM)
  endif()
endforeach()
enable_testing()
add_test(NAME review COMMAND RoundtablePreview -platform windows --test)

include(Native.cmake)
