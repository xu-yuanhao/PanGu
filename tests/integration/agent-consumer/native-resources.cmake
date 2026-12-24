file(REMOVE "${session}")
execute_process(COMMAND "${cli}" create "${session}" --resources-plugin "${plugin}"
  --demo /custom --reload --demo /custom RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0 OR NOT out MATCHES "resources released")
  message(FATAL_ERROR "Resource plugin lifecycle failed: ${out} ${err}")
endif()
execute_process(COMMAND "${cli}" open "${session}" --resources-plugin "${plugin}"
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0 OR NOT out MATCHES "user: first prompt" OR NOT out MATCHES "user: after reload"
    OR NOT out MATCHES "resources released")
  message(FATAL_ERROR "Resource provider did not expand both prompts: ${out} ${err}")
endif()
file(REMOVE "${session}")
