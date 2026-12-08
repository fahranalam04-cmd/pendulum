# Runs one scripted debugger session and compares the transcript with the
# expected one, byte for byte (line endings aside).
#
#   cmake [-DRUNNER=<node>] -DPENDULUM=<exe> -DENGINE=<name> -DPROGRAM=<wasm> -DSCRIPT=<file>
#         -DEXPECTED=<file> -DACTUAL=<file to write on a mismatch> -P run.cmake
execute_process(
  COMMAND ${RUNNER} ${PENDULUM} debug --engine ${ENGINE} --deterministic --checkpoint-interval 64 --script ${SCRIPT} ${PROGRAM}
  OUTPUT_VARIABLE out ERROR_VARIABLE err RESULT_VARIABLE rc)
string(REPLACE "\r\n" "\n" out "${out}")
file(READ ${EXPECTED} expected)
string(REPLACE "\r\n" "\n" expected "${expected}")
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "the debugger exited with ${rc}\n${err}\n${out}")
endif()
if(NOT out STREQUAL expected)
  file(WRITE ${ACTUAL} "${out}")
  message(FATAL_ERROR "the transcript differs from ${EXPECTED}; what was printed is in ${ACTUAL}")
endif()
