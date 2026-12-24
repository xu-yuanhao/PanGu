file(REMOVE "${session}")
execute_process(COMMAND "${cli}" create "${session}" --compaction-plugin "${wrong}" --demo prompt
  RESULT_VARIABLE rc ERROR_VARIABLE err)
if(rc EQUAL 0 OR EXISTS "${session}" OR NOT err MATCHES "pangu.compaction")
  message(FATAL_ERROR "Missing compaction service should fail before creation: ${err}")
endif()
execute_process(COMMAND "${cli}" create "${session}" --compaction-plugin "${window}"
  --demo discarded --demo retained --compact 7
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0 OR NOT out MATCHES "window closed releases=1")
  message(FATAL_ERROR "Window generation or cleanup failed: ${out} ${err}")
endif()
execute_process(COMMAND "${cli}" open "${session}" --compaction-plugin "${window}" --demo continued
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0 OR NOT out MATCHES "native window summary" OR out MATCHES "user: discarded"
   OR NOT out MATCHES "user: retained" OR NOT out MATCHES "user: continued"
   OR NOT out MATCHES "window closed releases=0")
  message(FATAL_ERROR "Incorrect reopened context: ${out} ${err}")
endif()
