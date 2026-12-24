file(REMOVE "${session}")
foreach(action create open)
  execute_process(COMMAND "${cli}" ${action} "${session}" --model-plugin "${model}"
    --tools-plugin "${tools}" --codemode-plugin "${provider}" --prompt "${action}"
    RESULT_VARIABLE rc OUTPUT_VARIABLE output ERROR_VARIABLE diag)
  if(NOT rc EQUAL 0 OR NOT output MATCHES "external tool" OR NOT output MATCHES "installed native reply")
    message(FATAL_ERROR "External Code Mode failed on ${action}: ${output} ${diag}")
  endif()
endforeach()
execute_process(COMMAND "${cli}" open "${session}" --model-plugin "${model}"
  --tools-plugin "${tools}" --codemode-plugin "${tools}" --prompt invalid
  RESULT_VARIABLE rc)
if(rc EQUAL 0)
  message(FATAL_ERROR "Invalid Code Mode provider accepted")
endif()
file(REMOVE "${session}")
