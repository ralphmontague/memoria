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


# The circuit's laws (docs/datalog-circuit-design.md, 8), a machine's (docs/datalog-events-design.md, 7), against DatalogEngine, and those of its
# state on a shelf (docs/datalog-state-design.md, 9): label `circuit`.
add_executable(memoria_circuit_tests circuit_test.cpp machine_test.cpp state_test.cpp programs_test.cpp memory_test.cpp over_test.cpp packed_test.cpp components_test.cpp traces_test.cpp values_test.cpp measure_test.cpp pick_test.cpp program_test.cpp circles_test.cpp best_test.cpp)
target_include_directories(memoria_circuit_tests PRIVATE ${CMAKE_SOURCE_DIR}/dsl-engine/circuit/lib      # ranks.hpp
                                                         ${CMAKE_SOURCE_DIR}/dsl-engine/sql/lib          # exec/exec.hpp
                                                         ${CMAKE_SOURCE_DIR}/dsl-engine/tools)           # tell.hpp
target_compile_definitions(memoria_circuit_tests PRIVATE MEMORIA_DATALOG_CORPUS="${CMAKE_SOURCE_DIR}/tests/datalog/souffle"
                                                         MEMORIA_CIRCUIT_STEPS="${CMAKE_CURRENT_SOURCE_DIR}/steps")
target_link_libraries(memoria_circuit_tests PRIVATE MemoriaMachine MemoriaDeemLib MemoriaSql Catch2::Catch2WithMain)
include(Catch)
catch_discover_tests(memoria_circuit_tests TEST_PREFIX "circuit." PROPERTIES LABELS "circuit")
# The machines of these tests are of types, one with the rules of each (docs/datalog-memory-design.md, T1).
add_test(NAME circuit.machines_typed COMMAND memoria_circuit_tests "[machine]~[state]~[memory]~[typed]")
set_tests_properties(circuit.machines_typed PROPERTIES LABELS circuit TIMEOUT 300 ENVIRONMENT MEMORIA_TEST_TYPED=1)

# Soufflé's corpus on the circuit: corpus.txt says which programs it takes.
find_program(CIRCUIT_PYTHON python3)
if(CIRCUIT_PYTHON)
  add_test(NAME circuit.corpus
           COMMAND ${CIRCUIT_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/corpus.py --deem $<TARGET_FILE:deem>)
  set_tests_properties(circuit.corpus PROPERTIES LABELS circuit TIMEOUT 300)
endif()

# Programs with events, by scripts: steps/<name>.dl, .steps, .out (what deem --steps prints). And each line of them a process over one store
# (docs/datalog-state-design.md, S1).
file(GLOB CIRCUIT_SCRIPTS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/steps/*.steps)
foreach(script ${CIRCUIT_SCRIPTS})
  get_filename_component(name ${script} NAME_WE)
  add_test(NAME circuit.steps.${name}
           COMMAND ${CMAKE_COMMAND} -DDEEM=$<TARGET_FILE:deem> -DNAME=${CMAKE_CURRENT_SOURCE_DIR}/steps/${name}
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/steps/run.cmake)
  # The same on a machine of a type (docs/datalog-memory-design.md, T1).
  add_test(NAME circuit.typed.${name}
           COMMAND ${CMAKE_COMMAND} -DDEEM=$<TARGET_FILE:deem> -DNAME=${CMAKE_CURRENT_SOURCE_DIR}/steps/${name} -DARGS=--typed
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/steps/run.cmake)
  set_tests_properties(circuit.steps.${name} circuit.typed.${name} PROPERTIES LABELS circuit TIMEOUT 60)
  if(CIRCUIT_PYTHON)
    add_test(NAME circuit.reopened.${name}
             COMMAND ${CIRCUIT_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/reopened.py --deem $<TARGET_FILE:deem> ${CMAKE_CURRENT_SOURCE_DIR}/steps/${name})
    add_test(NAME circuit.reopened_typed.${name}
             COMMAND ${CIRCUIT_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/reopened.py --deem $<TARGET_FILE:deem> --typed ${CMAKE_CURRENT_SOURCE_DIR}/steps/${name})
    set_tests_properties(circuit.reopened.${name} circuit.reopened_typed.${name} PROPERTIES LABELS circuit TIMEOUT 120)
  endif()
endforeach()

# A model's session with a machine (docs/datalog-why-design.md, 8): mcp.jsonl is what it sends.
add_test(NAME circuit.mcp_session
  COMMAND ${CMAKE_COMMAND}
    -DDATASCOPE=$<TARGET_FILE:deem>
    -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/mcp.jsonl
    -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/mcp.expected.jsonl
    -DARGS=--mcp
    -P ${CMAKE_SOURCE_DIR}/tools/datascope/tests/run_session.cmake)
set_tests_properties(circuit.mcp_session PROPERTIES LABELS circuit TIMEOUT 60)
if(CIRCUIT_PYTHON)
  # The same, each call a server that is killed when it has answered (docs/datalog-state-design.md, S2).
  add_test(NAME circuit.mcp_killed
           COMMAND ${CIRCUIT_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/mcp_killed.py --deem $<TARGET_FILE:deem>)
  set_tests_properties(circuit.mcp_killed PROPERTIES LABELS circuit TIMEOUT 60)
  # Sessions by chance: what why and why_not say checked against another evaluation, what goes back, and what is wrong in any way.
  add_test(NAME circuit.mcp_talk
           COMMAND ${CIRCUIT_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/mcp_talk.py --deem $<TARGET_FILE:deem> --seeds 1:60 --jobs 4)
  set_tests_properties(circuit.mcp_talk PROPERTIES LABELS circuit TIMEOUT 300)
endif()
