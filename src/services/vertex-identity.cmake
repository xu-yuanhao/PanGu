target_sources(pangu_services_deepseek PRIVATE vertex-identity.c)
if(BUILD_TESTING)
  add_executable(pangu_services_vertex_identity_test
    "${PANGU_SERVICES_ROOT}/tests/services/vertex-identity.c")
  target_include_directories(pangu_services_vertex_identity_test PRIVATE
    "${PANGU_SERVICES_ROOT}/src/services" "${PANGU_SERVICES_ROOT}/deps/yyjson")
  target_link_libraries(pangu_services_vertex_identity_test PRIVATE PanGu::services_deepseek)
  add_dependencies(pangu_check_services pangu_services_vertex_identity_test)
  add_test(NAME services_vertex_identity COMMAND pangu_services_vertex_identity_test)
  set_tests_properties(services_vertex_identity PROPERTIES LABELS services TIMEOUT 10)
endif()

# This include precedes the resources and OAuth test targets.
function(pg_vertex_identity_consumers)
  if(TARGET pangu_services_oauth_test AND TARGET pangu_services_available)
    add_test(NAME services_vertex_identity_flow COMMAND ${Python3_EXECUTABLE}
      "${PANGU_SERVICES_ROOT}/tests/services/vertex-identity.py"
      $<TARGET_FILE:pangu_services_oauth_test> $<TARGET_FILE:pangu_services_available>
      $<TARGET_FILE:pangu_services_vertex_identity_test>)
    set_tests_properties(services_vertex_identity_flow PROPERTIES LABELS services TIMEOUT 40)
  endif()
endfunction()
if(BUILD_TESTING)
  cmake_language(DEFER CALL pg_vertex_identity_consumers)
endif()
