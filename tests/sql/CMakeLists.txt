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


# The engine's module graph (docs/sql-architecture-design.md, A5): every include and
# every symbol of a module's objects from itself or a module below
# (scripts/sql-modules.py). Its message, in the modules' terms, on a fixture with
# both kinds of use against the graph (modules/).
add_subdirectory(modules)
find_program(SQL_MODULES_PYTHON python3)
if(SQL_MODULES_PYTHON)
  get_property(_targets GLOBAL PROPERTY MEMORIA_SQL_MODULE_TARGETS)
  set(_objects)
  foreach(t IN LISTS _targets)
    list(APPEND _objects "$<TARGET_OBJECTS:${t}>")
  endforeach()
  add_test(NAME sql.modules
      COMMAND ${SQL_MODULES_PYTHON} ${PROJECT_SOURCE_DIR}/scripts/sql-modules.py ${PROJECT_SOURCE_DIR}/dsl-engine/sql
          --objects ${_objects}
      COMMAND_EXPAND_LISTS)
  set_tests_properties(sql.modules PROPERTIES TIMEOUT 300 LABELS "unit;sql")
  add_test(NAME sql.modules.message
      COMMAND ${SQL_MODULES_PYTHON} ${PROJECT_SOURCE_DIR}/scripts/sql-modules.py ${CMAKE_CURRENT_SOURCE_DIR}/modules
          --objects $<TARGET_OBJECTS:MemoriaSqlModulesFixture>
      COMMAND_EXPAND_LISTS)
  # Matched against the whole output; the exit status is 1.
  set_tests_properties(sql.modules.message PROPERTIES TIMEOUT 60 LABELS "unit;sql"
      PASS_REGULAR_EXPRESSION "lib/types/uses_exec.cpp:3: includes lib/exec/exec_fn.hpp: sql-types may not use sql-exec\nlib/types/uses_exec.cpp: uses exec_fn\\(\\), defined in sql-exec: sql-types may not use sql-exec\n")
endif()

# The sql-ir views kept in the tree are what their schemas generate (docs/sql-ir-design.md).
get_property(_irs GLOBAL PROPERTY MEMORIA_SQL_IRS)
if(MEMORIA_LOGOSC)
  add_test(NAME sql.ir.fresh
      COMMAND ${CMAKE_COMMAND} -DLOGOSC=${MEMORIA_LOGOSC} -DIR_DIR=${PROJECT_SOURCE_DIR}/dsl-engine/sql/lib/ir
          "-DNAMES=${_irs}" -DOUT_DIR=${CMAKE_CURRENT_BINARY_DIR} -DCHECK=1
          -P ${PROJECT_SOURCE_DIR}/cmake/SqlIrGenerate.cmake)
  set_tests_properties(sql.ir.fresh PROPERTIES TIMEOUT 120 LABELS "unit;sql")
endif()

# Interfaces as Logos describes them (docs/reeve-services-design.md, SV2): those of Reeve's tests, and
# the one that every server of interfaces has. `files`: of desc,client.
if(MEMORIA_LOGOSC)
  add_custom_target(services-update)
  function(memoria_service name files dir)
    set(args -DLOGOSC=${MEMORIA_LOGOSC} -DDIR=${dir} -DNAME=${name} -DFILES=${files})
    set(script -P ${PROJECT_SOURCE_DIR}/cmake/ServicesGenerate.cmake)
    add_custom_target(services-update-${name}
      COMMAND ${CMAKE_COMMAND} ${args} -DOUT_DIR=${dir} ${script}
      COMMENT "Generating ${files} of ${name}.logos"
      VERBATIM)
    add_dependencies(services-update services-update-${name})
    add_test(NAME sql.services.fresh_${name}
        COMMAND ${CMAKE_COMMAND} ${args} -DOUT_DIR=${CMAKE_CURRENT_BINARY_DIR} -DCHECK=1 ${script})
    set_tests_properties(sql.services.fresh_${name} PROPERTIES TIMEOUT 120 LABELS "unit;sql")
  endfunction()
  memoria_service(acme desc,client ${PROJECT_SOURCE_DIR}/tests/unit/data/services)
  memoria_service(describe client ${PROJECT_SOURCE_DIR}/runtimes/idl)
endif()

# R2: the items describe the trees the grammars build (peg_gen_cpp --check-schema; skipped
# by a peg_gen_cpp without it).
set(_ir_dir ${PROJECT_SOURCE_DIR}/dsl-engine/sql/lib/ir)
set(_grammar_dir ${PROJECT_SOURCE_DIR}/dsl-engine/sql/grammars)
add_test(NAME sql.ir.grammars
    COMMAND ${CMAKE_COMMAND} -DPEG_GEN=$<TARGET_FILE:Logos::peg_gen_cpp>
        "-DPAIRS=${_grammar_dir}/jsonpath.peg=${_ir_dir}/jsonpath.logos|${_grammar_dir}/datalog.peg=${_ir_dir}/datalog.logos|${_grammar_dir}/sql.peg=${_ir_dir}/sql.logos"
        -DOUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/ir-grammars
        -P ${PROJECT_SOURCE_DIR}/cmake/SqlIrCheckGrammars.cmake)
set_tests_properties(sql.ir.grammars PROPERTIES TIMEOUT 120 LABELS "unit;sql" SKIP_RETURN_CODE 77)
