cmake_minimum_required(VERSION 3.22)
set(ENV{IDF_COMPONENT_MANAGER} 0)
# This profile owns the module bus and PSRAM layout. Keep these choices when
# reusing a build directory originally made with the no-PSRAM fallback.
set(SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/../firmware/sdkconfig.base"
                       "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults")
set(CONFIG_SPIRAM y CACHE BOOL "" FORCE)
set(CONFIG_SPIRAM_MODE_OCT y CACHE BOOL "" FORCE)
set(CONFIG_SPIRAM_SPEED_40M y CACHE BOOL "" FORCE)
set(CONFIG_SPIRAM_BOOT_INIT y CACHE BOOL "" FORCE)
set(CONFIG_SPIRAM_USE_CAPS_ALLOC y CACHE BOOL "" FORCE)
set(CONFIG_SPIRAM_IGNORE_NOTFOUND y CACHE BOOL "" FORCE)
set(CONFIG_SPIRAM_MEMTEST y CACHE BOOL "" FORCE)
set(CONFIG_ESPTOOLPY_FLASHMODE_QIO y CACHE BOOL "" FORCE)
set(CONFIG_ESPTOOLPY_FLASHMODE_DIO n CACHE BOOL "" FORCE)
set(CONFIG_ESPTOOLPY_FLASHFREQ_40M y CACHE BOOL "" FORCE)
set(CONFIG_ESPTOOLPY_FLASHFREQ_80M n CACHE BOOL "" FORCE)
set(EXTRA_COMPONENT_DIRS
  "${CMAKE_CURRENT_LIST_DIR}/components/airframe"
  "${CMAKE_CURRENT_LIST_DIR}/components/cell_engine"
  "${CMAKE_CURRENT_LIST_DIR}/../firmware/components/esp_sdr"
  "${CMAKE_CURRENT_LIST_DIR}/../firmware/components/sdr_os"
  "${CMAKE_CURRENT_LIST_DIR}/../firmware/components/board_xtal"
  "${CMAKE_CURRENT_LIST_DIR}/../firmware/components/lte_sec")
set(SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/../firmware/sdkconfig.base"
                       "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults")
if(CONSOLE_UART)
  list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/../firmware/sdkconfig.console_uart")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
get_filename_component(repo "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
foreach(map "$ENV{HOME}=~" "$ENV{IDF_PATH}=/IDF" "${repo}=.")
  if(NOT map MATCHES "^=")
    idf_build_set_property(COMPILE_OPTIONS "-ffile-prefix-map=${map}" APPEND)
  endif()
endforeach()
project(yesmodem_cellsite)
