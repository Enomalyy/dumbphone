# Top-level ESP-IDF project file. Plain CMake; the IDF build system wraps it.
cmake_minimum_required(VERSION 3.16)

# The boundaries in libs.txt are components too — the same dual-mode
# CMakeLists.txt files the desktop build uses, so the one source list is what
# both builds consume. Nothing here names a file: sources.cmake resolves DP_ROOT
# from its own location and globs each boundary directory.
#
# components/lvgl is the thin wrapper around the single vendor/lvgl v9.4.0
# checkout; the boundaries live at the project root, so they have to be listed
# for IDF to see them as components.
set(EXTRA_COMPONENT_DIRS
    ${CMAKE_CURRENT_LIST_DIR}/components
    ${CMAKE_CURRENT_LIST_DIR}/ui
    ${CMAKE_CURRENT_LIST_DIR}/model
    ${CMAKE_CURRENT_LIST_DIR}/components/dp_hal)

# Link the boundaries in one group: the boundaries cross-reference each other
# (model <-> ui, lvgl -> model), so flat archive order cannot resolve them.
# This is the ESP-IDF mechanism for circular component dependencies.
set(__PROJECT_GROUP_LINK_COMPONENTS ON)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(dumbphone)

# -Wall -Wextra and -fstack-usage are set per component (sources.cmake, main,
# hal). IDF's own code is not ours to police. The top-level file cannot reach
# component targets through IDF's script-mode include, so the flags live in the
# components themselves (see sources.cmake).
