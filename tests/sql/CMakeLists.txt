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

# The SQL engine's sqllogictest records (README.md): a test per file, label `sql`.

file(GLOB MEMORIA_SLT_FILES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/slt/*.test)
foreach(file ${MEMORIA_SLT_FILES})
  get_filename_component(name ${file} NAME_WE)
  add_test(NAME sql.slt.${name} COMMAND sqllogictest -v ${file})
  set_tests_properties(sql.slt.${name} PROPERTIES LABELS sql TIMEOUT 600)
  if(MEMORIA_SQL_JIT)
    add_test(NAME sql-jit.slt.${name} COMMAND sqllogictest -v ${file})
    set_tests_properties(sql-jit.slt.${name} PROPERTIES LABELS sql-jit TIMEOUT 600 ENVIRONMENT MEMORIA_SQL_JIT=on)
  endif()
endforeach()

# The statements' handler table (lib/session/handlers.cpp): a statement kind left
# without a handler fails to compile, by its name.
add_test(NAME sql.handlers.missing
    COMMAND ${CMAKE_CXX_COMPILER} -std=c++26 -fsyntax-only -freflection -DSQL_HANDLER_ERROR
        "$<LIST:TRANSFORM,$<TARGET_PROPERTY:MemoriaSql,INCLUDE_DIRECTORIES>,PREPEND,-I>"
        "$<LIST:TRANSFORM,$<TARGET_PROPERTY:Logos::writ,INTERFACE_INCLUDE_DIRECTORIES>,PREPEND,-I>"
        "$<LIST:TRANSFORM,$<TARGET_PROPERTY:MemoriaSql,COMPILE_DEFINITIONS>,PREPEND,-D>"
        -DMMA_ICU_CXX_NS=icu
        ${PROJECT_SOURCE_DIR}/dsl-engine/sql/lib/session/handlers.cpp
    COMMAND_EXPAND_LISTS)
# Matched against the whole output.
set_tests_properties(sql.handlers.missing PROPERTIES TIMEOUT 180 LABELS "unit;sql"
    PASS_REGULAR_EXPRESSION "SK::rename has no handler in make_handlers\\(\\) \\(lib/session/handlers.cpp\\)")

