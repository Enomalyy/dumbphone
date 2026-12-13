# kernel/CMakeLists.txt — the app kernel boundary (Phase 4, F4).
#
# Same dual-mode file as ui/ and model/: a static library for the
# desktop/web build and an ESP-IDF component for the device image. Sources
# come from the glob in ../sources.cmake (../libs.txt); no file is named.
#
# Dependencies: lvgl (the kernel pauses LVGL's timers in exclusive mode),
# dp_hal (hal_input_poll, hal_display_flush_wait) and dp_model
# (dp_mem_budget's tracked allocator — the arena and the SRAM pool are
# charged to it, not to the static ceilings).
include(${CMAKE_CURRENT_LIST_DIR}/../sources.cmake)

if(ESP_PLATFORM)
    dp_boundary(kernel REQUIRES lvgl dp_hal model)
else()
    dp_boundary(kernel lvgl dp_hal dp_model)

    # M27e: a second copy of the kernel boundary with the WASM inline pump
    # compiled in (-DDP_WORKERS_INLINE), linked only by the test-pump
    # binary. Same sources, one define apart: dp_workers.c's guards make
    # the two copies disjoint, and every other target keeps the threaded
    # worker.
    dp_boundary_sources(kernel inline_srcs)
    add_library(dp_kernel_inline STATIC ${inline_srcs})
    target_include_directories(dp_kernel_inline PUBLIC ${DP_ROOT}/kernel ${DP_ROOT})
    target_link_libraries(dp_kernel_inline PUBLIC lvgl dp_hal dp_model)
    target_compile_definitions(dp_kernel_inline PRIVATE DP_WORKERS_INLINE=1)
    target_compile_options(dp_kernel_inline PRIVATE -Wall -Wextra -fstack-usage)
endif()