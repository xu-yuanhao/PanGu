# TUI component build: standalone (scope) and integrated (root) entry.
# Sources are platform-split: shared logic in src/tui/*.c, adapters appended
# per platform by the caller.

set(PANGU_TUI_SOURCES
  src/tui/keys.c
  src/tui/buffer.c
  src/tui/completion.c
  src/tui/markdown.c
  src/tui/image.c
  src/tui/view.c
  src/tui/editor.c
  src/tui/chat.c
)

if(WIN32)
  list(APPEND PANGU_TUI_SOURCES src/tui/terminal_win32.c)
else()
  list(APPEND PANGU_TUI_SOURCES src/tui/terminal.c)
endif()

find_package(PkgConfig REQUIRED)
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/PanGuSystemDependency.cmake")
pangu_pkg_system_target(TUI_UTF8PROC libutf8proc libutf8proc.a utf8proc)
pangu_pkg_system_target(TUI_UV libuv libuv.a uv)
add_library(pangu_tui ${PANGU_TUI_SOURCES})
pangu_byte_search_sources(src/tui/buffer.c src/tui/editor.c)
target_link_libraries(pangu_tui PUBLIC PkgConfig::TUI_UTF8PROC PkgConfig::TUI_UV)
if(APPLE)
  # Darwin hides SIGWINCH under strict POSIX feature selection.
  target_compile_definitions(pangu_tui PRIVATE _DARWIN_C_SOURCE)
endif()
add_library(PanGu::tui ALIAS pangu_tui)
if(WIN32)
  target_link_libraries(pangu_tui PRIVATE user32)
endif()
set_target_properties(pangu_tui PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO EXPORT_NAME tui)
target_include_directories(pangu_tui PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
if(MSVC)
  target_compile_options(pangu_tui PRIVATE /W4)
else()
  target_compile_options(pangu_tui PRIVATE -Wall -Wextra -Wpedantic -Werror)
  find_package(Threads REQUIRED)
  target_link_libraries(pangu_tui PUBLIC Threads::Threads)
endif()

# Keep the static plugin available to TUI-only compile checks. Such builds
# have no installable Agent/Services closure, so only export/install it when
# the parent selects the runtime. Root includes this file before Agent targets
# are created; use the parent's selection rather than TARGET at this point.
add_library(pangu_tui_plugin STATIC "${CMAKE_CURRENT_LIST_DIR}/plugin.c")
add_library(PanGu::tui_plugin ALIAS pangu_tui_plugin)
target_link_libraries(pangu_tui_plugin PUBLIC PanGu::tui PanGu::core)
set_target_properties(pangu_tui_plugin PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES C_EXTENSIONS NO EXPORT_NAME tui_plugin)
if(UNIX)
  target_compile_definitions(pangu_tui_plugin PRIVATE _POSIX_C_SOURCE=200809L)
endif()
if(PANGU_BUILD_AGENT OR PANGU_AGENT_TUI)
  # plugin.h exposes Agent session and Services host ABI; plugin.c directly
  # calls Services, Core and libuv, while session operations use a service table.
  target_link_libraries(pangu_tui_plugin PUBLIC PanGu::agent PanGu::services)
  install(TARGETS pangu_tui_plugin EXPORT PanGuTUIPresentationTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT TUIPresentation)
  install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/include/pangu/tui/plugin.h"
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/pangu/tui COMPONENT TUIPresentation)
  install(EXPORT PanGuTUIPresentationTargets FILE PanGuTUIPresentationTargets.cmake
    NAMESPACE PanGu:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/PanGuTUIPresentation
    COMPONENT TUIPresentation)
endif()

# Config files and third-party notices are installed by the root owner.
# Keep plugin.h out of the independent terminal/editor SDK.
set_target_properties(pangu_tui PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
install(TARGETS pangu_tui EXPORT PanGuTUITargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT TUI
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT TUI
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT TUI)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/pangu/tui/"
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/pangu/tui COMPONENT TUI
  FILES_MATCHING PATTERN "*.h" PATTERN "plugin.h" EXCLUDE)
install(EXPORT PanGuTUITargets FILE PanGuTUITargets.cmake NAMESPACE PanGu::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/PanGuTUI COMPONENT TUI)

if(BUILD_TESTING)
  add_executable(pangu_tui_keys_test tests/tui/keys.c)
  target_link_libraries(pangu_tui_keys_test PRIVATE PanGu::tui)
  add_test(NAME tui_keys COMMAND pangu_tui_keys_test)
  add_executable(pangu_tui_buffer_test tests/tui/buffer.c)
  target_link_libraries(pangu_tui_buffer_test PRIVATE PanGu::tui)
  add_test(NAME tui_buffer COMMAND pangu_tui_buffer_test)
  set_tests_properties(tui_keys tui_buffer PROPERTIES LABELS tui)
  add_executable(pangu_tui_chat examples/tui/chat.c)
  target_link_libraries(pangu_tui_chat PRIVATE PanGu::tui PanGu::core)
  add_executable(pangu_tui_editor_test tests/tui/editor.c)
  target_link_libraries(pangu_tui_editor_test PRIVATE PanGu::tui)
  target_compile_definitions(pangu_tui_editor_test PRIVATE _POSIX_C_SOURCE=200809L)
  if(MSVC)
    target_compile_options(pangu_tui_editor_test PRIVATE /UNDEBUG)
  else()
    target_compile_options(pangu_tui_editor_test PRIVATE -UNDEBUG)
  endif()
  add_test(NAME tui_editor COMMAND pangu_tui_editor_test)
  set_tests_properties(tui_editor PROPERTIES LABELS tui WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
  add_executable(pangu_tui_markdown_test tests/tui/markdown.c)
  target_link_libraries(pangu_tui_markdown_test PRIVATE PanGu::tui)
  add_test(NAME tui_markdown COMMAND pangu_tui_markdown_test)
  set_tests_properties(tui_markdown PROPERTIES LABELS tui)
  add_executable(pangu_tui_image_test tests/tui/image.c)
  target_link_libraries(pangu_tui_image_test PRIVATE PanGu::tui)
  add_test(NAME tui_image COMMAND pangu_tui_image_test)
  set_tests_properties(tui_image PROPERTIES LABELS tui)
  if(UNIX AND NOT CMAKE_CROSSCOMPILING)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_executable(pangu_tui_history_test tests/tui/history.c)
    target_link_libraries(pangu_tui_history_test PRIVATE PanGu::tui)
    add_test(NAME tui_history COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/tui/history.py $<TARGET_FILE:pangu_tui_history_test>)
    set_tests_properties(tui_history PROPERTIES LABELS tui TIMEOUT 20)

    add_test(NAME tui_terminal COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/tui/terminal.py $<TARGET_FILE:pangu_tui_chat>)
    set_tests_properties(tui_terminal PROPERTIES LABELS tui TIMEOUT 40 WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
  endif()
  add_custom_target(pangu_check_tui DEPENDS pangu_tui_markdown_test pangu_tui_image_test pangu_tui_editor_test pangu_tui_keys_test pangu_tui_buffer_test pangu_tui_chat)
  if(TARGET pangu_tui_history_test)
    add_dependencies(pangu_check_tui pangu_tui_history_test)
  endif()
  if(TARGET pangu_tui_plugin)
    add_dependencies(pangu_check_tui pangu_tui_plugin)
  endif()
endif()

# Product fixture stays in the TUI ownership area; only build this small target
# in a parent configuration that already enables the runtime and services.
if(BUILD_TESTING AND PANGU_BUILD_AGENT AND NOT PANGU_AGENT_EMBEDDED_ONLY AND UNIX AND NOT CMAKE_CROSSCOMPILING AND TARGET pangu_tui_plugin)
  add_executable(pangu_tui_session_test tests/tui/session.c)
  target_link_libraries(pangu_tui_session_test PRIVATE PanGu::agent_app PanGu::tui_plugin)
  target_compile_definitions(pangu_tui_session_test PRIVATE _POSIX_C_SOURCE=200809L)
  target_compile_options(pangu_tui_session_test PRIVATE -UNDEBUG)
  add_test(NAME tui_session COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/tui/session.py $<TARGET_FILE:pangu_tui_session_test>)
  set_tests_properties(tui_session PROPERTIES LABELS tui TIMEOUT 40)
  add_test(NAME tui_session_history COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/tui/session_history.py $<TARGET_FILE:pangu_tui_session_test>)
  set_tests_properties(tui_session_history PROPERTIES LABELS tui TIMEOUT 30)
  add_test(NAME tui_approval COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/tui/approval.py $<TARGET_FILE:pangu_tui_session_test>)
  set_tests_properties(tui_approval PROPERTIES LABELS tui TIMEOUT 30)
  add_dependencies(pangu_check_tui pangu_tui_session_test)
endif()

# Root includes TUI before declaring resource targets/options. Defer this small
# fixture until the selected services have been defined; optional builds stay
# free of resource symbols and YAML dependencies.
function(pangu_tui_add_resources_test)
  if(TARGET pangu_tui_session_test)
    # Only the explicit "live" mode needs a concrete provider.
    if(TARGET PanGu::services_deepseek)
      target_link_libraries(pangu_tui_session_test PRIVATE PanGu::services_deepseek)
      target_compile_definitions(pangu_tui_session_test PRIVATE PANGU_TUI_LIVE=1)
    endif()
    set_tests_properties(tui_session PROPERTIES ENVIRONMENT "PG_TEST_PI=$<BOOL:${PANGU_AGENT_PI_COMPACTION}>")
    set_tests_properties(tui_approval tui_session_history PROPERTIES ENVIRONMENT "PG_TEST_SQLITE=$<BOOL:${PANGU_AGENT_SQLITE}>")
  endif()
  if(TARGET PanGu::services_resources)
    target_include_directories(pangu_tui_plugin PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/deps/yyjson")
    target_compile_definitions(pangu_tui_plugin PRIVATE PANGU_TUI_RESOURCES=1)
    target_link_libraries(pangu_tui_plugin PRIVATE PanGu::services_resources)
  endif()
  if(BUILD_TESTING AND TARGET PanGu::agent_app AND TARGET PanGu::services_resources AND UNIX AND NOT CMAKE_CROSSCOMPILING)
    add_executable(pangu_tui_resources_test tests/tui/session.c)
    target_link_libraries(pangu_tui_resources_test PRIVATE PanGu::agent_app PanGu::tui_plugin PanGu::services_resources)
    target_compile_definitions(pangu_tui_resources_test PRIVATE _POSIX_C_SOURCE=200809L PANGU_TUI_RESOURCES_TEST=1)
    target_compile_options(pangu_tui_resources_test PRIVATE -UNDEBUG)
    set(workflow_module)
    if(PANGU_SERVICES_DYNAMIC AND TARGET pangu_services_workflow)
      add_dependencies(pangu_tui_resources_test pangu_services_workflow)
      set(workflow_module $<TARGET_FILE:pangu_services_workflow>)
    endif()
    add_test(NAME tui_resources COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/tui/resources.py $<TARGET_FILE:pangu_tui_resources_test> ${workflow_module})
    set_tests_properties(tui_resources PROPERTIES LABELS tui TIMEOUT 40 ENVIRONMENT "PG_TEST_SQLITE=$<BOOL:${PANGU_AGENT_SQLITE}>")
    add_dependencies(pangu_check_tui pangu_tui_resources_test)
    if(TARGET pangu_agent_cli AND TARGET pangu_services_tools AND TARGET PanGu::services_schema AND TARGET PanGu::services_deepseek)
      add_dependencies(pangu_check_tui pangu_agent_cli)
      add_test(NAME tui_product_settings COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/tui/product.py $<TARGET_FILE:pangu_agent_cli>)
      set_tests_properties(tui_product_settings PROPERTIES LABELS tui TIMEOUT 60 ENVIRONMENT "PG_TEST_SQLITE=$<BOOL:${PANGU_AGENT_SQLITE}>")
    endif()
    if(TARGET pangu_agent_cli AND PANGU_SERVICES_DYNAMIC)
      # The Services integration suite builds this fixture only with the full
      # provider stack. The UI itself only consumes the host ABI.
      set(ui_demo pangu_services_ui_demo)
      if(NOT TARGET pangu_services_ui_demo)
        set(ui_demo pangu_tui_ui_demo)
        add_library(${ui_demo} MODULE examples/services/native-plugin/ui-demo.c)
        target_include_directories(${ui_demo} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
        set_target_properties(${ui_demo} PROPERTIES C_STANDARD 17 C_EXTENSIONS NO C_VISIBILITY_PRESET hidden)
      endif()
      add_dependencies(pangu_check_tui pangu_agent_cli ${ui_demo})
      add_test(NAME tui_product_extensions COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/tui/extensions.py $<TARGET_FILE:pangu_agent_cli>
        $<TARGET_FILE:${ui_demo}>)
      set_tests_properties(tui_product_extensions PROPERTIES LABELS tui TIMEOUT 60 ENVIRONMENT "PG_TEST_REAL=$<AND:$<TARGET_EXISTS:PanGu::services_deepseek>,$<TARGET_EXISTS:PanGu::services_tools>,$<TARGET_EXISTS:PanGu::services_schema>>;PG_TEST_SQLITE=$<BOOL:${PANGU_AGENT_SQLITE}>")
    endif()
  endif()
endfunction()
cmake_language(DEFER CALL pangu_tui_add_resources_test)

if(WIN32 AND TARGET pangu_check_tui AND NOT CMAKE_CROSSCOMPILING)
  add_executable(pangu_tui_clipboard_test tests/tui/windows_clipboard.c)
  target_link_libraries(pangu_tui_clipboard_test PRIVATE PanGu::tui)
  add_dependencies(pangu_check_tui pangu_tui_clipboard_test)
  add_test(NAME tui_windows_clipboard COMMAND pangu_tui_clipboard_test)
  set_tests_properties(tui_windows_clipboard PROPERTIES LABELS tui TIMEOUT 15)
  add_executable(pangu_tui_console_test tests/tui/windows.c)
  target_link_libraries(pangu_tui_console_test PRIVATE PanGu::tui)
  add_dependencies(pangu_check_tui pangu_tui_console_test)
  add_test(NAME tui_windows_console COMMAND pangu_tui_console_test)
  set_tests_properties(tui_windows_console PROPERTIES LABELS tui TIMEOUT 25)
endif()
