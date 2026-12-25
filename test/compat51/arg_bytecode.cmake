# Use a separate process for each direction so no VM state is shared.
function(run_arg_test vm phase)
  execute_process(COMMAND "${vm}" ${JIT_FLAG} "${SCRIPT}" "${phase}" "${PREFIX}"
                  RESULT_VARIABLE result)
  if(NOT "${result}" STREQUAL "0")
    message(FATAL_ERROR "arg bytecode phase ${phase} failed in ${vm}")
  endif()
endfunction()
run_arg_test("${VM}" write)
run_arg_test("${PEER}" peer)
run_arg_test("${VM}" verify)
foreach(name new back old)
  file(REMOVE "${PREFIX}${name}.debug" "${PREFIX}${name}.stripped")
endforeach()
