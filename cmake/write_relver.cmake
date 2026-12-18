# Write LuaJIT's source revision timestamp without requiring a git checkout.
# Prefer git metadata when present; otherwise fall back to current epoch time
# (source snapshots/tarballs and stripped build trees have no .git directory).
execute_process(
  COMMAND git -C "${LUAJIT_DIR}" show -s --format=%ct
  OUTPUT_VARIABLE _relver
  ERROR_QUIET
  RESULT_VARIABLE _rc
  OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT _rc EQUAL 0 OR NOT _relver MATCHES "^[0-9]+$")
  execute_process(
    COMMAND date +%s
    OUTPUT_VARIABLE _relver
    ERROR_QUIET
    RESULT_VARIABLE _date_rc
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(NOT _date_rc EQUAL 0 OR NOT _relver MATCHES "^[0-9]+$")
    set(_relver "0")
  endif()
endif()
file(WRITE "${OUT}" "${_relver}\n")
