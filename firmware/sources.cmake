# sources.cmake — reads libs.txt and turns each boundary into a target.
#
# Included by the plain-CMake desktop build (host/CMakeLists.txt) and by each
# boundary's own CMakeLists.txt, which is dual-mode: the same file is a static
# library for the desktop and an ESP-IDF component for the device. Globbing is
# deliberate — a boundary is a directory and every file in it belongs to it.
#
# ARGN is the dependency list: idf_component_register REQUIRES for IDF,
# target_link_libraries for plain CMake.

get_filename_component(DP_ROOT ${CMAKE_CURRENT_LIST_DIR} ABSOLUTE)

# Seam sources: the part of the port that is pure contract, so it is identical
# in both targets and is named here once. Each target's port implementation
# (host/src/ui_port_host.c for the simulator, hal/esp32s3/ui_port_esp32.c for
# the chip) compiles these files as part of itself. They must therefore stay
# out of the boundary glob below — the same file cannot be in two libraries.
set(DP_SEAM_SRCS ${DP_ROOT}/ui/ui_port_flush.c)

function(dp_boundary_sources boundary out_var)
    # A boundary's device backend lives in <boundary>/esp32s3/, so the same glob
    # covers both targets without naming a file. It is added only for the IDF
    # build: the desktop and web builds must never pick up IDF code.
    if(ESP_PLATFORM)
        # IDF reads component files in script mode, where CONFIGURE_DEPENDS is
        # not allowed.
        file(GLOB found ${DP_ROOT}/${boundary}/*.c)
        file(GLOB device ${DP_ROOT}/${boundary}/esp32s3/*.c)
        list(APPEND found ${device})
    else()
        file(GLOB found CONFIGURE_DEPENDS ${DP_ROOT}/${boundary}/*.c)
    endif()
    list(REMOVE_ITEM found ${DP_SEAM_SRCS})
    set(${out_var} "${found}" PARENT_SCOPE)
endfunction()

# A macro, not a function: IDF reads each component CMakeLists in script mode,
# where idf_component_register sets its results in the calling scope and returns.
# Wrapped in a function, those sets would stop inside dp_boundary and the
# component would come back registered with nothing in it.
macro(dp_boundary boundary)
    dp_boundary_sources(${boundary} srcs)

    if(ESP_PLATFORM)
        if(NOT srcs)
            # A source-less boundary is the contract itself: an IDF component
            # carrying only its headers (see libs.txt for hal/).
            idf_component_register(INCLUDE_DIRS "${DP_ROOT}/${boundary}" ${DP_ROOT} ${ARGN})
        else()
            idf_component_register(SRCS ${srcs}
                                   INCLUDE_DIRS "${DP_ROOT}/${boundary}" ${DP_ROOT}
                                   ${ARGN})
        endif()

        # Zero warnings in our code, plus stack-usage instrumentation for the
        # Phase 0 budget gate (tools/budget_check.py reads the .su files this
        # emits). Guarded because in IDF script mode there is no target yet —
        # only the requirements being read.
        if(DEFINED COMPONENT_LIB)
            target_compile_options(${COMPONENT_LIB} PRIVATE "-Wall;-Wextra" "-fstack-usage")
        endif()
        return()
    endif()

    if(srcs)
        add_library(dp_${boundary} STATIC ${srcs})
        target_include_directories(dp_${boundary} PUBLIC ${DP_ROOT}/${boundary} ${DP_ROOT})
        target_link_libraries(dp_${boundary} PUBLIC ${ARGN})
        target_compile_options(dp_${boundary} PRIVATE -Wall -Wextra -fstack-usage)
    else()
        # Headers only: the target supplies the backends.
        add_library(dp_${boundary} INTERFACE)
        target_include_directories(dp_${boundary} INTERFACE ${DP_ROOT}/${boundary} ${DP_ROOT})
        target_link_libraries(dp_${boundary} INTERFACE ${ARGN})
    endif()
endmacro()
