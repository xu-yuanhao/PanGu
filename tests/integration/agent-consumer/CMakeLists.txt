cmake_minimum_required(VERSION 3.20)
project(PanGuInstalledAgent LANGUAGES C)
find_package(PanGuAgent CONFIG REQUIRED)
add_executable(agent_consumer main.c)
target_link_libraries(agent_consumer PRIVATE PanGu::agent_app)
set_target_properties(agent_consumer PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
enable_testing()
set(storage_backends jsonl)
if(PanGuAgent_SQLITE)
  list(APPEND storage_backends sqlite)
endif()
if(PANGU_CONSUMER_DURABLE)
  add_executable(installed_durable_driver ../../agent/durable_driver.c)
  target_link_libraries(installed_durable_driver PRIVATE PanGu::agent_app PanGu::agent_durable)
  set_target_properties(installed_durable_driver PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
  add_test(NAME installed_durable_driver COMMAND ${CMAKE_COMMAND}
    "-Dexe=$<TARGET_FILE:installed_durable_driver>" -P "${CMAKE_CURRENT_SOURCE_DIR}/../../agent/durable_driver.cmake")
  set_tests_properties(installed_durable_driver PROPERTIES TIMEOUT 30)
  # Run the same process-crash scenarios against only the installed SDK.
  add_executable(installed_recovery ../../agent/durable_r03.c)
  target_link_libraries(installed_recovery PRIVATE PanGu::agent_durable SQLite3::SQLite3 PkgConfig::PG_AGENT_UV)
  set_target_properties(installed_recovery PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
  if(UNIX)
    target_compile_definitions(installed_recovery PRIVATE _POSIX_C_SOURCE=200809L)
  endif()
  if(MSVC)
    target_compile_options(installed_recovery PRIVATE /UNDEBUG)
  else()
    target_compile_options(installed_recovery PRIVATE -UNDEBUG)
  endif()
  add_test(NAME installed_durable_recovery COMMAND installed_recovery)
  set_tests_properties(installed_durable_recovery PROPERTIES TIMEOUT 45)
elseif(TARGET PanGu::agent_durable)
  message(FATAL_ERROR "Unexpected Durable plugin in default SDK")
endif()
if(TARGET PanGu::services_mcp_http AND TARGET PanGu::services_schema)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  add_executable(app_http_consumer mcp-http.c)
  target_link_libraries(app_http_consumer PRIVATE PanGu::agent_app PanGu::services_mcp_http PanGu::services_schema)
  set_target_properties(app_http_consumer PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
  foreach(backend IN LISTS storage_backends)
    add_test(NAME installed_app_http_${backend} COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../../services/mcp-http.py" $<TARGET_FILE:app_http_consumer> --installed)
    set_tests_properties(installed_app_http_${backend} PROPERTIES ENVIRONMENT "PANGU_HTTP_STORE=${backend}")
  endforeach()
endif()
add_executable(approval_consumer approval.c)
target_link_libraries(approval_consumer PRIVATE PanGu::agent_app)
set_target_properties(approval_consumer PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
if(PanGuAgent_DYNAMIC)
add_library(consumer_model MODULE plugin.c)
target_include_directories(consumer_model PRIVATE "$<TARGET_PROPERTY:PanGu::agent_app,INTERFACE_INCLUDE_DIRECTORIES>")
set_target_properties(consumer_model PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO C_VISIBILITY_PRESET hidden)
endif()
foreach(backend IN LISTS storage_backends)
  add_test(NAME approval_consumer_${backend} COMMAND approval_consumer "${CMAKE_CURRENT_BINARY_DIR}/approval-${backend}" ${backend})
  if(TARGET consumer_model)
  add_test(NAME agent_consumer_${backend} COMMAND agent_consumer "${CMAKE_CURRENT_BINARY_DIR}/session-${backend}" ${backend} $<TARGET_FILE:consumer_model>)
  endif()
endforeach()
find_program(installed_cli NAMES pangu_agent_cli PATHS ${CMAKE_PREFIX_PATH} PATH_SUFFIXES bin NO_DEFAULT_PATH REQUIRED)
set(mcp_arguments)
if(TARGET PanGu::services_mcp AND TARGET PanGu::services_schema AND NOT WIN32)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  list(APPEND mcp_arguments "-Dpython=${Python3_EXECUTABLE}" "-Dpeer=${CMAKE_CURRENT_SOURCE_DIR}/../services-consumer/mcp-server.py")
  if(UNIX AND TARGET PanGu::services_codemode AND TARGET PanGu::services_resources)
    add_test(NAME installed_cli_codemode COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../../agent/codemode_cli.py" "${installed_cli}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../../services/mcp-server.py")
    set_tests_properties(installed_cli_codemode PROPERTIES TIMEOUT 45)
  endif()
endif()
if(TARGET PanGu::services_deepseek AND TARGET consumer_model AND TARGET PanGu::services_schema AND TARGET PanGu::services_tools)
add_test(NAME installed_cli_reopen COMMAND ${CMAKE_COMMAND} "-Dcli=${installed_cli}" "-Dsqlite=${PanGuAgent_SQLITE}" "-Dsession=${CMAKE_CURRENT_BINARY_DIR}/cli-session" "-Dplugin=$<TARGET_FILE:consumer_model>" ${mcp_arguments} -P "${CMAKE_CURRENT_SOURCE_DIR}/cli.cmake")
endif()

if(UNIX AND PANGU_CONSUMER_PRESENTATION AND TARGET PanGu::services_resources)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  add_test(NAME installed_cli_model_reload COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../model-reload.py" "${installed_cli}")
  set_tests_properties(installed_cli_model_reload PROPERTIES TIMEOUT 45)
  if(TARGET PanGu::services_schema AND TARGET PanGu::services_tools AND TARGET PanGu::services_deepseek)
    add_test(NAME installed_cli_resource_tools COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../resource-tools.py" "${installed_cli}")
    set_tests_properties(installed_cli_resource_tools PROPERTIES TIMEOUT 60)
  endif()
endif()

add_executable(installed_storage ../../agent/storage_provider.c)
target_link_libraries(installed_storage PRIVATE PanGu::agent_app)
target_compile_definitions(installed_storage PRIVATE TEST_APP)
if(PanGuAgent_SQLITE)
  target_compile_definitions(installed_storage PRIVATE EXPECT_SQLITE)
endif()
add_test(NAME installed_storage COMMAND installed_storage)
add_test(NAME installed_storage_recovery COMMAND ${CMAKE_COMMAND}
  "-Dexe=$<TARGET_FILE:installed_storage>" -P "${CMAKE_CURRENT_SOURCE_DIR}/../../agent/storage_recovery.cmake")
set_tests_properties(installed_storage_recovery PROPERTIES TIMEOUT 30)
set_tests_properties(installed_storage installed_storage_recovery PROPERTIES RESOURCE_LOCK storage_files)
set_tests_properties(installed_storage PROPERTIES TIMEOUT 15)

add_executable(installed_window ../../agent/compaction_plugin.c)
target_compile_definitions(installed_window PRIVATE PANGU_TEST_EXTERNAL_WINDOW)
target_link_libraries(installed_window PRIVATE PanGu::agent_app)
set_target_properties(installed_window PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
add_test(NAME installed_window COMMAND installed_window)

add_executable(installed_driver driver.c)
target_link_libraries(installed_driver PRIVATE PanGu::agent_app)
set_target_properties(installed_driver PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
add_test(NAME installed_driver COMMAND installed_driver)
set_tests_properties(installed_driver PROPERTIES TIMEOUT 15)

if(TARGET consumer_model)
  add_library(native_view MODULE ../../agent/native_view.c)
  target_include_directories(native_view PRIVATE "$<TARGET_PROPERTY:PanGu::agent_app,INTERFACE_INCLUDE_DIRECTORIES>")
  set_target_properties(native_view PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO C_VISIBILITY_PRESET hidden)
  add_test(NAME installed_native_view COMMAND ${CMAKE_COMMAND}
    "-Dcli=${installed_cli}" "-Dsession=${CMAKE_CURRENT_BINARY_DIR}/native-view.jsonl"
    "-Dview=$<TARGET_FILE:native_view>" "-Dwrong=$<TARGET_FILE:consumer_model>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/native-view.cmake")
  set_tests_properties(installed_native_view PROPERTIES TIMEOUT 20)
  if(PanGuAgent_CODEMODE_ADAPTER)
    add_library(code_model MODULE plugin.c)
    add_library(code_provider MODULE native-tools.c)
    foreach(module code_model code_provider)
      target_include_directories(${module} PRIVATE "$<TARGET_PROPERTY:PanGu::agent_app,INTERFACE_INCLUDE_DIRECTORIES>")
      target_compile_definitions(${module} PRIVATE TEST_CODEMODE)
      set_target_properties(${module} PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO C_VISIBILITY_PRESET hidden)
    endforeach()
    add_test(NAME installed_native_code COMMAND ${CMAKE_COMMAND}
      "-Dcli=${installed_cli}" "-Dsession=${CMAKE_CURRENT_BINARY_DIR}/native-code.jsonl"
      "-Dmodel=$<TARGET_FILE:code_model>" "-Dprovider=$<TARGET_FILE:code_provider>"
      "-Dtools=$<TARGET_FILE:native_tools>" -P "${CMAKE_CURRENT_SOURCE_DIR}/native-code.cmake")
    set_tests_properties(installed_native_code PROPERTIES TIMEOUT 20)
  endif()
  if(TARGET PanGu::services_snapshot)
    add_library(native_resources MODULE native-resources.c)
    target_link_libraries(native_resources PRIVATE PanGu::services_snapshot PanGu::services)
    set_target_properties(native_resources PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO C_VISIBILITY_PRESET hidden)
    add_test(NAME installed_native_resources COMMAND ${CMAKE_COMMAND}
      "-Dcli=${installed_cli}" "-Dsession=${CMAKE_CURRENT_BINARY_DIR}/native-resources.jsonl"
      "-Dplugin=$<TARGET_FILE:native_resources>" -P "${CMAKE_CURRENT_SOURCE_DIR}/native-resources.cmake")
    set_tests_properties(installed_native_resources PROPERTIES TIMEOUT 20)
  endif()
  add_library(native_cancel MODULE ../../agent/native_view.c)
  target_compile_definitions(native_cancel PRIVATE TEST_CANCEL_VIEW)
  add_test(NAME installed_native_combination COMMAND ${CMAKE_COMMAND}
    "-Dcli=${installed_cli}" "-Dsession=${CMAKE_CURRENT_BINARY_DIR}/native-combination"
    "-Dview=$<TARGET_FILE:native_cancel>" "-Ddriver=$<TARGET_FILE:native_driver>"
    "-Dstorage=$<TARGET_FILE:native_storage>" "-Dwindow=$<TARGET_FILE:native_window>"
    "-Dmodel=$<TARGET_FILE:consumer_model>" "-Dtools=$<TARGET_FILE:native_tools>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/native-combination.cmake")
  set_tests_properties(installed_native_combination PROPERTIES TIMEOUT 30)
  add_library(native_storage MODULE native-storage.c)
  add_library(native_window MODULE native-window.c)
  target_link_libraries(native_window PRIVATE PanGu::core)
  foreach(module native_storage native_window native_cancel)
    target_include_directories(${module} PRIVATE "$<TARGET_PROPERTY:PanGu::agent_app,INTERFACE_INCLUDE_DIRECTORIES>")
    set_target_properties(${module} PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO C_VISIBILITY_PRESET hidden)
  endforeach()
  add_test(NAME installed_native_storage COMMAND ${CMAKE_COMMAND}
    "-Dcli=${installed_cli}" "-Dsession=${CMAKE_CURRENT_BINARY_DIR}/native-storage.jsonl"
    "-Dstorage=$<TARGET_FILE:native_storage>" -P "${CMAKE_CURRENT_SOURCE_DIR}/native-storage.cmake")
  add_test(NAME installed_native_window COMMAND ${CMAKE_COMMAND}
    "-Dcli=${installed_cli}" "-Dsession=${CMAKE_CURRENT_BINARY_DIR}/native-window.jsonl"
    "-Dwindow=$<TARGET_FILE:native_window>" "-Dwrong=$<TARGET_FILE:consumer_model>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/native-window.cmake")
  set_tests_properties(installed_native_storage installed_native_window PROPERTIES TIMEOUT 30)
  add_library(native_tools MODULE native-tools.c)
  target_include_directories(native_tools PRIVATE "$<TARGET_PROPERTY:PanGu::agent_app,INTERFACE_INCLUDE_DIRECTORIES>")
  set_target_properties(native_tools PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO C_VISIBILITY_PRESET hidden)
  add_library(native_driver MODULE native-driver.c)
  target_link_libraries(native_driver PRIVATE PanGu::core)
  set_target_properties(native_driver PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO C_VISIBILITY_PRESET hidden)
  add_test(NAME installed_native_driver COMMAND ${CMAKE_COMMAND}
    "-Dcli=${installed_cli}" "-Dsession=${CMAKE_CURRENT_BINARY_DIR}/native-driver.jsonl"
    "-Dtools=$<TARGET_FILE:native_tools>" "-Dwrong=$<TARGET_FILE:consumer_model>" "-Ddriver=$<TARGET_FILE:native_driver>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/native-driver.cmake")
  set_tests_properties(installed_native_driver PROPERTIES TIMEOUT 20)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CROSSCOMPILING)
  set(forbidden "pangu_tui_")
  if(NOT PanGuAgent_SQLITE)
    string(APPEND forbidden "|sqlite3_|libsqlite")
  endif()
  if(NOT PanGuAgent_PI_COMPACTION)
    string(APPEND forbidden "|pg_pi_compaction")
  endif()
  if(PanGuAgent_HOST_ONLY)
    string(APPEND forbidden "|curl_|libcurl|libcrypto|libssl|libgit2|libstdc[+][+]|pg_mcp_")
    if(NOT PanGuAgent_DYNAMIC)
      string(APPEND forbidden "|uv_dlopen|uv_dlsym|uv_dlclose")
    endif()
  endif()
  foreach(part agent agent_app services)
    add_test(NAME closure_${part} COMMAND ${CMAKE_COMMAND}
      "-Dnm=${CMAKE_NM}" "-Dreadelf=${CMAKE_READELF}" "-Dpattern=${forbidden}"
      "-Dlibrary=$<TARGET_FILE:PanGu::${part}>" "-Dprogram=$<TARGET_FILE:installed_driver>"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/../../core/closure.cmake")
  endforeach()
endif()

add_executable(installed_view ../../agent/view.c)
target_link_libraries(installed_view PRIVATE PanGu::agent_app)
set_target_properties(installed_view PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
add_test(NAME installed_view COMMAND installed_view)
set_tests_properties(installed_view PROPERTIES TIMEOUT 15)

if(NOT PanGuAgent_DYNAMIC)
  add_test(NAME installed_view_disabled COMMAND ${CMAKE_COMMAND}
    "-Dcli=${installed_cli}" "-Dsession=${CMAKE_CURRENT_BINARY_DIR}/disabled-view.jsonl"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/native-view.cmake")
endif()

if(PANGU_CONSUMER_DURABLE)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  add_test(NAME installed_cli_durable COMMAND ${CMAKE_COMMAND}
    "-Dcli=${installed_cli}" "-Dpython=${Python3_EXECUTABLE}"
    "-Dsession=${CMAKE_CURRENT_BINARY_DIR}/durable-cli.jsonl"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/durable-cli.cmake")
  set_tests_properties(installed_cli_durable PROPERTIES TIMEOUT 30)
  if(TARGET native_storage)
    add_library(checkpoint_model MODULE plugin.c)
    target_link_libraries(checkpoint_model PRIVATE PanGu::core)
    add_library(checkpoint_tool MODULE native-tools.c)
    foreach(module checkpoint_model checkpoint_tool)
      target_include_directories(${module} PRIVATE "$<TARGET_PROPERTY:PanGu::agent_app,INTERFACE_INCLUDE_DIRECTORIES>")
      target_compile_definitions(${module} PRIVATE TEST_DURABLE)
      set_target_properties(${module} PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO C_VISIBILITY_PRESET hidden)
    endforeach()
    add_test(NAME installed_durable_checkpoint COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/checkpoint.py" "${installed_cli}"
      $<TARGET_FILE:native_storage> $<TARGET_FILE:checkpoint_model> $<TARGET_FILE:checkpoint_tool>)
    set_tests_properties(installed_durable_checkpoint PROPERTIES TIMEOUT 45)
  endif()
endif()
