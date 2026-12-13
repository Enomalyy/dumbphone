idf_component_register(
    SRCS "main.c" "dp_selftest.c"
    INCLUDE_DIRS "."
    REQUIRES ui model hal lvgl fatfs
)

# -Wall -Wextra on our code (see sources.cmake for the boundary components),
# plus -fstack-usage for the Phase 0 budget gate.
if(DEFINED COMPONENT_LIB)
    target_compile_options(${COMPONENT_LIB} PRIVATE "-Wall;-Wextra" "-fstack-usage")
endif()
