# host/CMakeLists.txt — Tier-1 native desktop build (Linux + SDL2 + LVGL).
#
# Completely independent of the ESP-IDF build: ESP-IDF consumes
# ../CMakeLists.txt, this file is configured on its own into ../build-host.
# `just build-desktop` drives it; `just build-s3` is untouched.
#
# What is listed here is only the simulator's own files (its backends and main).
# The ui/, model/ and hal/ boundaries come from ../libs.txt through
# ../sources.cmake — the same boundaries the IDF build registers as components.

cmake_minimum_required(VERSION 3.16)
project(dumbphone-desktop C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug)
endif()

# Optional flush instrumentation: counts the bytes/areas pushed through
# hal_display_blit* and prints a summary at exit. Off by default — the
# normal build is untouched (see `just build-desktop-stats`).
option(FLUSH_STATS "instrument LVGL flushes with byte/area counters" OFF)

add_compile_options(-Wall -Wextra -Wno-unused-parameter -fstack-usage)

# ---- dependencies ---------------------------------------------------------
# Dev headers/libs live in a user prefix on this machine (RPMs extracted with
# rpm2cpio by hp-nobara; no root needed). An explicit override wins:
#   cmake -DDEPS_PREFIX=/some/prefix ..
set(DEPS_PREFIX "$ENV{HOME}/dev-deps" CACHE PATH "user-space prefix with SDL2/freetype dev files")

find_path(SDL2_INCLUDE_DIR SDL2/SDL.h
          HINTS ${DEPS_PREFIX}/usr/include
          REQUIRED)
find_library(SDL2_LIBRARY NAMES SDL2
             HINTS ${DEPS_PREFIX}/usr/lib64 ${DEPS_PREFIX}/usr/lib
             REQUIRED)

# libjpeg (turbo): used by the browser frame server.
find_path(JPEG_INCLUDE_DIR jpeglib.h
          HINTS ${DEPS_PREFIX}/usr/include
          REQUIRED)
find_library(JPEG_LIBRARY NAMES jpeg
             HINTS ${DEPS_PREFIX}/usr/lib64 ${DEPS_PREFIX}/usr/lib /usr/lib64
             REQUIRED)

# ---- LVGL (vendored, pinned tag v9.4.0) -----------------------------------
# One checkout for every build: this subdirectory and the IDF component both
# point at vendor/lvgl (issue #17). The device build uses the same tree through
# its own component wrapper.
set(LVGL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../vendor/lvgl")
if(NOT EXISTS "${LVGL_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "LVGL not found at ${LVGL_DIR}. Run `just vendor` or:\n"
                        "  git clone --depth 1 --branch v9.4.0 https://github.com/lvgl/lvgl.git vendor/lvgl")
endif()

set(LV_CONF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/lv_conf.h" CACHE STRING "" FORCE)
# Keep the skeleton lean: no examples/demos/vector graphics in the host build.
set(CONFIG_LV_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CONFIG_LV_BUILD_DEMOS OFF CACHE BOOL "" FORCE)
set(CONFIG_LV_USE_THORVG_INTERNAL OFF CACHE BOOL "" FORCE)
add_subdirectory(${LVGL_DIR} ${CMAKE_BINARY_DIR}/lvgl)

# LVGL is vendored at a pinned tag and is not ours to fix. It carries one
# -Wunused-but-set-variable in lv_buttonmatrix.c; keep the build log quiet so
# a warning in OUR code can never hide in third-party noise.
target_compile_options(lvgl PRIVATE -Wno-unused-but-set-variable)

# ---- the boundaries --------------------------------------------------------
set(FW_DIR "${CMAKE_CURRENT_SOURCE_DIR}/..")
include(${FW_DIR}/sources.cmake)
add_subdirectory(${FW_DIR}/ui ${CMAKE_BINARY_DIR}/dp_ui)
# storage_device.h is host-only; ui/ui_storage.c must see it only in this build.
target_compile_definitions(dp_ui PRIVATE DP_HOST_BUILD=1)
add_subdirectory(${FW_DIR}/model ${CMAKE_BINARY_DIR}/dp_model)
add_subdirectory(${FW_DIR}/kernel ${CMAKE_BINARY_DIR}/dp_kernel)
add_subdirectory(${FW_DIR}/hal ${CMAKE_BINARY_DIR}/dp_hal)

# The simulator's side of the port seam (ui/ui_port.h): its own implementation
# plus the shared seam sources from ../sources.cmake. The device side lives in
# hal/esp32s3/ and is compiled only by the IDF build.
add_library(dp_port STATIC src/ui_port_host.c ${DP_SEAM_SRCS})
target_include_directories(dp_port PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include ${FW_DIR})
target_link_libraries(dp_port PUBLIC lvgl dp_hal pthread)
# Font assets are resolved at runtime; bake the source-tree path in. A device
# build has no filesystem: faces come from the copy embedded in the image.
target_compile_definitions(dp_port PRIVATE
    FONT_DIR="${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts")

# ---- single source of truth for hard ceilings (audit M8) -----------------
# Generate a tiny C header from docs/constraints.json at configure time, so
# no test file hardcodes a number from that file. Re-configure after editing
# constraints.json (the header lives in the build dir, not the source tree).
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set_property(DIRECTORY APPEND PROPERTY
    CMAKE_CONFIGURE_DEPENDS "${FW_DIR}/../docs/constraints.json")
set(DP_CONSTRAINTS_GEN_DIR "${CMAKE_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${DP_CONSTRAINTS_GEN_DIR}")
execute_process(
    COMMAND ${Python3_EXECUTABLE} ${FW_DIR}/tools/gen_dp_constraints.py
            ${FW_DIR}/../docs/constraints.json
            ${DP_CONSTRAINTS_GEN_DIR}/dp_constraints.h
    RESULT_VARIABLE _dp_constraints_rc)
if(NOT _dp_constraints_rc EQUAL 0)
    message(FATAL_ERROR "gen_dp_constraints.py failed (rc=${_dp_constraints_rc})")
endif()

# ---- the simulator --------------------------------------------------------
add_executable(dumbphone-desktop
    src/main.c
    src/hal_sdl_display.c
    src/hal_sdl_input.c
    src/sdl_key_held.c
    src/bezel.c
    src/frame_server.c
    src/frame_route.c
    src/chat_source_json.c
    src/transport_fixture.c
    src/hal_ws_posix.c
    src/hal_stubs.c
    src/hal_notify_stub.c
    src/storage_device.c
    src/dp_sim_clock.c
    src/dp_diag.c
)

target_include_directories(dumbphone-desktop PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${DP_CONSTRAINTS_GEN_DIR}
    ${SDL2_INCLUDE_DIR}
    ${JPEG_INCLUDE_DIR}
)

target_compile_definitions(dumbphone-desktop PRIVATE
    CHAT_DATA_PATH="${CMAKE_CURRENT_SOURCE_DIR}/data/chats.json"
    CHAT_SAMPLE_PATH="${FW_DIR}/fixtures/chats.sample.json"
    T9_SAMPLE_PATH="${FW_DIR}/build-host/t9_sample.base"
)

# Optional flush instrumentation (see `just build-desktop-stats`): counts
# the bytes/areas pushed through hal_display_blit*, summary at exit.
if(FLUSH_STATS)
    target_compile_definitions(dumbphone-desktop PRIVATE UI_FLUSH_STATS=1)
    target_compile_definitions(dp_port PRIVATE UI_FLUSH_STATS=1)
endif()

# The boundaries cross-reference each other (lvgl -> model -> ui, and ui
# between them), so the group wrapper lets the linker revisit archives until
# the references resolve. Same mechanism ESP-IDF uses on the device side.
target_link_libraries(dumbphone-desktop PRIVATE
    -Wl,--start-group lvgl dp_ui dp_model dp_kernel dp_hal dp_port -Wl,--end-group
    ${SDL2_LIBRARY}
    ${JPEG_LIBRARY}
    pthread
    m
)

# ---- host unit tests (spec §16.1, issue #7) ----------------------------
# Display-free tests for the pure UI modules: the data-text direction rule
# and the geometry derivations. No framework — main() + checks + a
# PASS/FAIL summary; exit 0 iff everything passes. `just test-host` runs it,
# `just check` includes it in the local gate. Same boundaries, no file list of
# its own: the linker pulls only the objects the tests reference.
add_executable(test-host ${FW_DIR}/test/test_host.c ${FW_DIR}/test/test_load_harness.c
    ${FW_DIR}/test/test_ui.c ${FW_DIR}/test/test_msg_store.c ${FW_DIR}/test/test_storage.c
    ${FW_DIR}/test/test_ws.c ${FW_DIR}/test/test_relay.c ${FW_DIR}/test/test_kernel.c
    ${FW_DIR}/test/test_wifi.c ${FW_DIR}/test/test_clock.c
    src/hal_stubs.c src/storage_device.c src/dp_sim_clock.c src/hal_input_stub.c
    src/hal_display_stub.c src/chat_source_json.c src/frame_route.c src/sdl_key_held.c src/dp_diag.c
    src/hal_ws_posix.c src/hal_notify_stub.c)
# ui_field.c pulls the LVGL widget code the tests drive; tiny_ttf needs libm,
# which the desktop binary gets from its own list above.
# TEST_HOOKS=1: the hal_ws POSIX backend grows a test-only seam (a forced
# state machine + TX capture) so the transport's auth lifecycle can be
# driven without sockets. Never defined for the desktop or any other target.
target_compile_definitions(test-host PRIVATE TEST_HOOKS=1)
# F7: the load harness loads the committed WAHA-import fixture from the
# repo, not from a build artefact.
target_compile_definitions(test-host PRIVATE
    LH_FIXTURE_DIR="${FW_DIR}/fixtures/wa_import")

target_link_libraries(test-host PRIVATE
    -Wl,--start-group lvgl dp_ui dp_model dp_kernel dp_hal dp_port -Wl,--end-group m)

# S3a: the thread-stress harness. Same boundaries as test-host (the linker
# pulls only what the harness references); its own main(), own store path,
# own scratch files. `just test-stress` runs it; `just test-tsan` builds it
# with -fsanitize=thread in build-host-tsan (NOT in `just check` — see the
# S3a report for timings).
add_executable(test-stress ${FW_DIR}/test/test_stress.c
    src/hal_stubs.c src/storage_device.c src/dp_sim_clock.c
    src/hal_input_stub.c src/hal_display_stub.c src/hal_notify_stub.c
    src/hal_ws_posix.c)
target_link_libraries(test-stress PRIVATE
    -Wl,--start-group lvgl dp_ui dp_model dp_kernel dp_hal dp_port -Wl,--end-group m)
target_include_directories(test-stress PRIVATE ${DP_CONSTRAINTS_GEN_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

# M27e: the WASM inline pump, host-tested. test-pump links the INLINE copy
# of the kernel (dp_kernel_inline) so dp_io_done_poll() IS the pump — the
# main test-host binary keeps the threaded worker and never compiles the
# pump in. Standalone: own store path, own main, run by `just test-pump`.
add_executable(test-pump ${FW_DIR}/test/test_pump.c
    src/hal_stubs.c src/storage_device.c src/dp_sim_clock.c
    src/hal_display_stub.c src/hal_input_stub.c src/hal_notify_stub.c
    src/hal_ws_posix.c)
target_link_libraries(test-pump PRIVATE
    -Wl,--start-group lvgl dp_kernel_inline dp_model dp_hal -Wl,--end-group m)
target_include_directories(test-pump PRIVATE
    ${DP_CONSTRAINTS_GEN_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_include_directories(test-host PRIVATE ${DP_CONSTRAINTS_GEN_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

# The T9 tests read the sample dictionary the `t9-sample` recipe builds from
# fixtures/t9_sample_words.txt (a build artefact, like the real blob).
target_compile_definitions(test-host PRIVATE
    T9_TEST_DICT="${FW_DIR}/build-host/t9_sample.base"
    T9_TEST_DICT_HE="${FW_DIR}/build-host/t9_sample_he.base"
    # The partition mapper reads these as its t9_dict / t9_dict_he partitions:
    # the fixture blobs, so the contract runs on a fresh clone. The desktop
    # binary keeps the real blob paths (t9_dict_en/t9_dict_he.base).
    T9_DICT_EN_PATH="${FW_DIR}/build-host/t9_sample.base"
    T9_DICT_HE_PATH="${FW_DIR}/build-host/t9_sample_he.base"
    CHAT_DATA_PATH="${CMAKE_CURRENT_SOURCE_DIR}/data/chats.json"
    CHAT_SAMPLE_PATH="${FW_DIR}/fixtures/chats.sample.json")
