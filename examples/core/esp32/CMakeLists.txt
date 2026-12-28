cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
set(COMPONENTS src __pio_env)
# IDF 5.4 adds its C++ runtime to every component, even for a C application.
idf_build_get_property(common __COMPONENT_REQUIRES_COMMON)
list(REMOVE_ITEM common cxx)
idf_build_set_property(__COMPONENT_REQUIRES_COMMON "${common}")
project(firmware)
