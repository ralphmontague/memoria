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


# Rules kept up to date step by step (docs/datalog-circuit-design.md): on the dataflow
# (flow) and the analysed programs of ee, without the SQL engine.

add_library(MemoriaCircuit STATIC)

file(GLOB MEMORIA_CIRCUIT_SOURCES CONFIGURE_DEPENDS lib/*.cpp)
target_sources(MemoriaCircuit PRIVATE ${MEMORIA_CIRCUIT_SOURCES})
target_include_directories(MemoriaCircuit PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(MemoriaCircuit PUBLIC MemoriaFlow MemoriaEE)
set_target_properties(MemoriaCircuit PROPERTIES OUTPUT_NAME memoria_circuit)
