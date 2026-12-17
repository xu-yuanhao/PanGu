# This test uses the optional resource plugin and its actual discovery CLI.
function(pg_test_bedrock_profile)
  if(BUILD_TESTING AND NOT CMAKE_CROSSCOMPILING AND TARGET pangu_services_available)
    add_executable(pangu_services_bedrock_profile_test "${PANGU_SERVICES_ROOT}/tests/services/bedrock-profile.c")
    target_include_directories(pangu_services_bedrock_profile_test PRIVATE "${PANGU_SERVICES_ROOT}/deps/yyjson")
    target_link_libraries(pangu_services_bedrock_profile_test PRIVATE PanGu::services_resources PanGu::services_deepseek)
    target_compile_definitions(pangu_services_bedrock_profile_test PRIVATE _POSIX_C_SOURCE=200809L)
    add_dependencies(pangu_check_services pangu_services_bedrock_profile_test)
    add_test(NAME services_bedrock_profile COMMAND ${Python3_EXECUTABLE}
      "${PANGU_SERVICES_ROOT}/tests/services/bedrock-profile.py"
      $<TARGET_FILE:pangu_services_bedrock_profile_test> $<TARGET_FILE:pangu_services_available>)
    set_tests_properties(services_bedrock_profile PROPERTIES LABELS services TIMEOUT 40)
  endif()
endfunction()
cmake_language(DEFER CALL pg_test_bedrock_profile)
