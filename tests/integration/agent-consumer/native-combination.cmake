file(REMOVE "${session}" "${session}.journal" "${session}.journal.tmp")
function(run operation)
  execute_process(COMMAND "${cli}" "${operation}" "${session}" --storage-plugin "${storage}"
    --compaction-plugin "${window}" ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  if(NOT rc EQUAL 0 OR EXISTS "${session}" OR NOT EXISTS "${session}.journal"
      OR NOT err MATCHES "journal closed" OR NOT out MATCHES "window closed releases=0")
    message(FATAL_ERROR "Combination lifecycle failed: ${rc} ${out} ${err}")
  endif()
  set(history "${out}" PARENT_SCOPE)
endfunction()
run(create --driver-plugin "${driver}" --view-plugin "${view}" --tui-demo)
if(NOT history MATCHES "native view cancelled" OR NOT history MATCHES "native view committed"
    OR NOT history MATCHES "native view stopped")
  message(FATAL_ERROR "Cancel or reuse failed: ${history}")
endif()
run(open --model-plugin "${model}" --tools-plugin "${tools}" --approval never --prompt guarded)
if(NOT history MATCHES "assistant: native driver" OR NOT history MATCHES "Tool approval rejected"
    OR history MATCHES "external tool" OR NOT history MATCHES "installed native reply")
  message(FATAL_ERROR "Approval or driver selection failed: ${history}")
endif()
run(open --model-plugin "${model}" --tools-plugin "${tools}" --prompt allowed)
run(open)
if(NOT history MATCHES "view prompt" OR NOT history MATCHES "Tool approval rejected"
    OR NOT history MATCHES "external tool" OR history MATCHES "deterministic demo")
  message(FATAL_ERROR "Incorrect persisted history: ${history}")
endif()
file(REMOVE "${session}.journal" "${session}.journal.lock")
