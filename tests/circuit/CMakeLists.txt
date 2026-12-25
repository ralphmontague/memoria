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


# The circuit's laws (docs/datalog-circuit-design.md, 8), against DatalogEngine: label `circuit`.
add_executable(memoria_circuit_tests circuit_test.cpp)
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
