cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(buddy_os)

# Upstream microlink triggers -Werror=stringop-truncation under GCC 14 -O2
idf_component_get_property(ml_lib microlink COMPONENT_LIB)
if(TARGET ${ml_lib})
    target_compile_options(${ml_lib} PRIVATE -Wno-error=stringop-truncation)
endif()
