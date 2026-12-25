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

# The sql-ir module's C++ views (docs/sql-ir-design.md): `logosc --emit-idl --cxx`
# of each lib/ir/<name>.logos, kept in the tree as lib/ir/<name>_ir.hpp so that a
# build needs no logosc. cmake -P with
#   LOGOSC   the logosc to run
#   IR_DIR   dsl-engine/sql/lib/ir
#   NAMES    the IRs (jsonpath;...)
#   OUT_DIR  where to write; CHECK=1 compares with IR_DIR's instead (sql.ir.fresh).
foreach(name IN LISTS NAMES)
    set(out "${OUT_DIR}/${name}_ir.hpp")
    execute_process(COMMAND "${LOGOSC}" ${name}.logos --emit-idl --cxx -o "${out}"
        WORKING_DIRECTORY "${IR_DIR}" RESULT_VARIABLE rc ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "${IR_DIR}/${name}.logos: logosc --emit-idl --cxx failed:\n${err}")
    endif()
    if(CHECK)
        execute_process(COMMAND ${CMAKE_COMMAND} -E compare_files "${out}" "${IR_DIR}/${name}_ir.hpp" RESULT_VARIABLE diff)
        if(NOT diff EQUAL 0)
            message(FATAL_ERROR "${IR_DIR}/${name}_ir.hpp is not what ${name}.logos generates: cmake --build --preset dev "
                "--target sql-ir-update (the dataflow's: flow-ir-update), then commit both")
        endif()
    endif()
endforeach()
