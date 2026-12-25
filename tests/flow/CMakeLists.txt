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


# The dataflow's laws (docs/flow-design.md, 5): label `flow`. flow_stranger is the
# executor of L5: another program, which gets images and numbers only.
add_executable(flow_stranger stranger.cpp)
target_link_libraries(flow_stranger PRIVATE MemoriaFlow)

add_executable(memoria_flow_tests flow_test.cpp)
target_link_libraries(memoria_flow_tests PRIVATE MemoriaFlow Catch2::Catch2WithMain)
add_dependencies(memoria_flow_tests flow_stranger)
target_compile_definitions(memoria_flow_tests PRIVATE FLOW_STRANGER="$<TARGET_FILE:flow_stranger>")
include(Catch)
catch_discover_tests(memoria_flow_tests TEST_PREFIX "flow." PROPERTIES LABELS "flow")

if(MEMORIA_LOGOSC)
  add_test(NAME flow.ir.fresh
      COMMAND ${CMAKE_COMMAND} -DLOGOSC=${MEMORIA_LOGOSC} -DIR_DIR=${PROJECT_SOURCE_DIR}/dsl-engine/flow/ir
          -DNAMES=flow -DOUT_DIR=${CMAKE_CURRENT_BINARY_DIR} -DCHECK=1
          -P ${PROJECT_SOURCE_DIR}/cmake/SqlIrGenerate.cmake)
  set_tests_properties(flow.ir.fresh PROPERTIES TIMEOUT 120 LABELS "flow")
endif()
