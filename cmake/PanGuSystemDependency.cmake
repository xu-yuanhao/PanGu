# Select the linker representation for small system libraries. Release product
# builds may static-link them to reduce loader work and per-library RSS; SDK
# config files still use the platform pkg-config targets for consumers.
option(PANGU_STATIC_SYSTEM_LIBS "Link libuv/utf8proc/yaml/expat/PCRE2 statically when available" OFF)

function(pangu_pkg_system_target prefix module archive library)
  if(TARGET PkgConfig::${prefix})
    return()
  endif()
  find_package(PkgConfig REQUIRED)
  if(PANGU_STATIC_SYSTEM_LIBS)
    pkg_check_modules(${prefix} REQUIRED ${module})
    find_library(${prefix}_STATIC_ARCHIVE NAMES ${archive})
    if(NOT ${prefix}_STATIC_ARCHIVE)
      message(FATAL_ERROR "PANGU_STATIC_SYSTEM_LIBS requires ${archive}")
    endif()
    add_library(PkgConfig::${prefix} STATIC IMPORTED GLOBAL)
    set_target_properties(PkgConfig::${prefix} PROPERTIES
      IMPORTED_LOCATION "${${prefix}_STATIC_ARCHIVE}"
      INTERFACE_INCLUDE_DIRECTORIES "${${prefix}_INCLUDE_DIRS}"
      INTERFACE_COMPILE_OPTIONS "${${prefix}_CFLAGS_OTHER}"
      INTERFACE_LINK_DIRECTORIES "${${prefix}_STATIC_LIBRARY_DIRS}")
    set(deps ${${prefix}_STATIC_LIBRARIES})
    list(REMOVE_ITEM deps ${library})
    if(deps)
      target_link_libraries(PkgConfig::${prefix} INTERFACE ${deps})
    endif()
  else()
    pkg_check_modules(${prefix} REQUIRED IMPORTED_TARGET ${module})
  endif()
endfunction()
