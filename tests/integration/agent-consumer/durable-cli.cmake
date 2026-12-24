set(db "${session}.db")
file(REMOVE "${session}" "${db}" "${db}-shm" "${db}-wal" "${db}-journal")
execute_process(COMMAND "${cli}" create "${session}" --durable-driver --demo missing
  RESULT_VARIABLE rc ERROR_VARIABLE err)
if(rc EQUAL 0 OR EXISTS "${session}" OR NOT err MATCHES "tasks-db")
  message(FATAL_ERROR "Missing task database must fail before session creation: ${err}")
endif()
foreach(action create open)
  execute_process(COMMAND "${cli}" "${action}" "${session}" --tasks-db "${db}"
    --durable-driver --demo "durable-${action}"
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  if(NOT rc EQUAL 0 OR NOT out MATCHES "user: durable-create" OR NOT out MATCHES "user: durable-${action}")
    message(FATAL_ERROR "${action} failed: ${out} ${err}")
  endif()
endforeach()
execute_process(COMMAND "${cli}" open "${session}" --tasks-db "${db}" --durable-driver
  RESULT_VARIABLE rc OUTPUT_VARIABLE history)
if(NOT rc EQUAL 0 OR NOT history MATCHES "user: durable-create" OR NOT history MATCHES "user: durable-open")
  message(FATAL_ERROR "Incomplete durable history: ${history}")
endif()
# The presence of a task database alone would also pass with the default driver.
execute_process(COMMAND "${python}" -c [=[
import json, sqlite3, sys
from pathlib import Path
db = sqlite3.connect(Path(sys.argv[1]).as_uri() + '?mode=ro', uri=True)
snapshot, = db.execute('SELECT snapshot FROM pangu_durable WHERE id=1').fetchone()
tasks = json.loads(snapshot)['tasks']
if len(tasks) != 2 or any(t['kind'] != 'pi.generation' or t['in_flight'] for t in tasks):
    sys.exit('Expected two completed generation tasks')
entries = [json.loads(t['result_json'])['entryId'] for t in tasks]
if not 0 < entries[0] < entries[1]:
    sys.exit('Expected distinct committed session entries')
]=] "${db}" RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "Durable generation proof failed")
endif()
