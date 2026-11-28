idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES ui model hal lvgl
)

# -Wall -Wextra on our code (see sources.cmake for the boundary components).
if(DEFINED COMPONENT_LIB)
    target_compile_options(${COMPONENT_LIB} PRIVATE "-Wall;-Wextra")
endif()
