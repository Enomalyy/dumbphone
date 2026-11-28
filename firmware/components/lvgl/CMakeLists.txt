# components/lvgl/CMakeLists.txt — the thin IDF wrapper around the one LVGL pin.
#
# vendor/lvgl (v9.4.0) is the only LVGL checkout in the tree; the desktop build
# and web/build.sh compile it directly, and the IDF build consumes it through
# this wrapper. No fork, no second checkout, no patched copy. The wrapper owns
# exactly two things: the source glob (the same set LVGL's own CMake uses —
# everything under src/, no examples or demos) and the device lv_conf.h next to
# it. The host build has its own lv_conf (host/lv_conf.h); the two targets want
# different buffers and a different font path, so two configs is correct — but
# the code is one copy.
#
# LVGL's own env_support/cmake/esp.cmake cannot be reused here: it derives
# LVGL_ROOT_DIR from CMAKE_CURRENT_LIST_DIR, which is this wrapper's directory
# when it is included from elsewhere. Reproducing the glob is what keeps the
# wrapper thin instead of a fork.
get_filename_component(DP_ROOT ${CMAKE_CURRENT_LIST_DIR}/../.. ABSOLUTE)
# Plain glob (no CONFIGURE_DEPENDS): IDF processes components in script mode,
# where it is not allowed. RECURSE matters: almost nothing sits at src/ top
# level, the library lives in its subdirectories.
file(GLOB_RECURSE LVGL_SOURCES ${DP_ROOT}/vendor/lvgl/src/*.c)

# vendor/ itself is an include dir too: the UI spells its LVGL header both ways
# ("lvgl.h" and "lvgl/lvgl.h"), so both roots must be visible.
idf_component_register(SRCS ${LVGL_SOURCES}
                       INCLUDE_DIRS "." ${DP_ROOT}/vendor ${DP_ROOT}/vendor/lvgl ${DP_ROOT}/vendor/lvgl/src
                       REQUIRES esp_timer)

# Absolute path, not a search-order guess: lv_conf_internal.h includes
# LV_CONF_PATH directly, so the device can never pick up the host's config.
if(DEFINED COMPONENT_LIB)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC
    "-DLV_CONF_PATH=\"${CMAKE_CURRENT_LIST_DIR}/lv_conf.h\"")
endif()
