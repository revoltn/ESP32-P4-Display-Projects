# blink_core: hardware-independent core of the blink_controller firmware.
#
# Two ways to build it:
#   - as an ESP-IDF component (this file is read by idf.py);
#   - with plain CMake on a PC:  cmake -S components/blink_core -B build
#     which builds the FatFs-independent part as a static library. The PC test
#     project in firmware/test_host builds everything, FatFs binding included.

include(${CMAKE_CURRENT_LIST_DIR}/sources.cmake)

if(ESP_PLATFORM)
    idf_component_register(
        SRCS ${BLINK_CORE_PURE_SRCS} ${BLINK_CORE_FATFS_SRCS} ${BLINK_CORE_IDF_SRCS}
        INCLUDE_DIRS include port/esp_idf
        REQUIRES fatfs)
    # Stricter than the IDF defaults, which switch two of these warnings off.
    target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra)
else()
    cmake_minimum_required(VERSION 3.16)
    project(blink_core C)
    set(CMAKE_C_STANDARD 11)
    set(CMAKE_C_STANDARD_REQUIRED ON)
    add_library(blink_core STATIC ${BLINK_CORE_PURE_SRCS})
    target_include_directories(blink_core PUBLIC ${BLINK_CORE_INCLUDE_DIR})
    if(MSVC)
        target_compile_options(blink_core PRIVATE /W4 /WX)
        target_compile_definitions(blink_core PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(blink_core PRIVATE -Wall -Wextra -Werror)
    endif()
endif()
