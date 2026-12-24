file(REMOVE "${session}")
execute_process(COMMAND "${cli}" create "${session}" --driver-plugin "${wrong}" --demo prompt
  RESULT_VARIABLE result ERROR_VARIABLE diag)
if(result EQUAL 0 OR EXISTS "${session}" OR NOT diag MATCHES "pangu.execution")
  message(FATAL_ERROR "Missing driver should fail before storage creation: ${diag}")
endif()
foreach(action create open)
  execute_process(COMMAND "${cli}" ${action} "${session}" --driver-plugin "${driver}" --no-compaction --demo prompt
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE diag)
  if(NOT result EQUAL 0 OR NOT output MATCHES "assistant: native driver" OR output MATCHES "deterministic demo")
    message(FATAL_ERROR "Native execution missing on ${action}: ${output} ${diag}")
  endif()
endforeach()
file(REMOVE "${session}")

execute_process(COMMAND "${cli}" create "${session}" --model-plugin "${wrong}"
  --tools-plugin "${tools}" --prompt prompt
  RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE diag)
if(NOT result EQUAL 0 OR NOT output MATCHES "external tool" OR NOT output MATCHES "installed native reply")
  message(FATAL_ERROR "External provider/tool round-trip failed: ${output} ${diag}")
endif()
execute_process(COMMAND "${cli}" open "${session}"
  RESULT_VARIABLE result OUTPUT_VARIABLE history ERROR_VARIABLE diag)
if(NOT result EQUAL 0 OR NOT history MATCHES "external tool" OR NOT history MATCHES "installed native reply")
  message(FATAL_ERROR "Offline reopen failed: ${history} ${diag}")
endif()
file(REMOVE "${session}")
