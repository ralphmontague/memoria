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


# The circuit's laws (docs/datalog-circuit-design.md, 8) and a machine's (docs/datalog-events-design.md, 7), against DatalogEngine: label `circuit`.
add_executable(memoria_circuit_tests circuit_test.cpp machine_test.cpp)
target_include_directories(memoria_circuit_tests PRIVATE ${CMAKE_SOURCE_DIR}/dsl-engine/circuit/lib)    # ranks.hpp
target_link_libraries(memoria_circuit_tests PRIVATE MemoriaCircuit MemoriaSql Catch2::Catch2WithMain)
include(Catch)
catch_discover_tests(memoria_circuit_tests TEST_PREFIX "circuit." PROPERTIES LABELS "circuit")

# Soufflé's corpus on the circuit: corpus.txt says which programs it takes.
find_program(CIRCUIT_PYTHON python3)
if(CIRCUIT_PYTHON)
  add_test(NAME circuit.corpus
           COMMAND ${CIRCUIT_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/corpus.py --mdatalog $<TARGET_FILE:mdatalog>)
  set_tests_properties(circuit.corpus PROPERTIES LABELS circuit TIMEOUT 300)
endif()

# Programs with events, by scripts: steps/<name>.dl, .steps, .out (what mdatalog --steps prints).
file(GLOB CIRCUIT_SCRIPTS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/steps/*.steps)
foreach(script ${CIRCUIT_SCRIPTS})
  get_filename_component(name ${script} NAME_WE)
  add_test(NAME circuit.steps.${name}
           COMMAND ${CMAKE_COMMAND} -DMDATALOG=$<TARGET_FILE:mdatalog> -DNAME=${CMAKE_CURRENT_SOURCE_DIR}/steps/${name}
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/steps/run.cmake)
  set_tests_properties(circuit.steps.${name} PROPERTIES LABELS circuit TIMEOUT 60)
endforeach()

# A model's session with a machine (docs/datalog-why-design.md, 8): mcp.jsonl is what it sends.
add_test(NAME circuit.mcp_session
  COMMAND ${CMAKE_COMMAND}
    -DDATASCOPE=$<TARGET_FILE:mdatalog>
    -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/mcp.jsonl
    -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/mcp.expected.jsonl
    -DARGS=--mcp
    -P ${CMAKE_SOURCE_DIR}/tools/datascope/tests/run_session.cmake)
set_tests_properties(circuit.mcp_session PROPERTIES LABELS circuit TIMEOUT 60)
