# Copyright 2026 Ralph Montague
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# The sql-ir items checked against the grammars whose trees they describe
# (docs/sql-ir-design.md, I2, R2): `peg_gen_cpp GRAMMAR --check-schema ITEMS` for each
# pair. A peg_gen_cpp without --check-schema (a Logos before it, the same version
# number) skips: exit 77, the test's SKIP_RETURN_CODE.
#   PEG_GEN  peg_gen_cpp
#   PAIRS    grammar=items|grammar=items... (absolute paths)
#   OUT_DIR  where peg_gen_cpp may write

execute_process(COMMAND ${PEG_GEN} --help OUTPUT_VARIABLE _help ERROR_VARIABLE _help)
if(NOT _help MATCHES "--check-schema")
  message(STATUS "peg_gen_cpp has no --check-schema: skipped")
  cmake_language(EXIT 77)
endif()
set(_failed 0)
string(REPLACE "|" ";" _pairs "${PAIRS}")
foreach(_pair IN LISTS _pairs)
  string(REPLACE "=" ";" _p "${_pair}")
  list(GET _p 0 _grammar)
  list(GET _p 1 _items)
  execute_process(COMMAND ${PEG_GEN} ${_grammar} --check-schema ${_items} --out-dir ${OUT_DIR}
      RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
  if(NOT _rc EQUAL 0)
    message("${_grammar} against ${_items}:\n${_out}")
    set(_failed 1)
  else()
    message(STATUS "${_grammar}: its items at ${_items}")
  endif()
endforeach()
if(_failed)
  message(FATAL_ERROR "the sql-ir items do not describe the grammars' trees (docs/sql-ir-design.md, I2)")
endif()
