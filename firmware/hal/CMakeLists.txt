# hal/CMakeLists.txt — the HAL contract.
#
# On the desktop build the boundary is headers only: every target supplies its
# own backends (the simulator's are in host/src/), so this contributes includes,
# not objects.
#
# On the device build the backends exist — hal/esp32s3/ is the same boundary —
# and the component is registered from components/dp_hal, because ESP-IDF has a
# component of its own called `hal`. Same glob, same directory, different name;
# see that file for the device registration (it is also where the fonts are
# embedded).
get_filename_component(DP_ROOT ${CMAKE_CURRENT_LIST_DIR}/.. ABSOLUTE)
include(${DP_ROOT}/sources.cmake)

if(NOT ESP_PLATFORM)
    dp_boundary(hal lvgl)
endif()
