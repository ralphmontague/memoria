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


# The dataflow: batches, nodes, their contract (docs/flow-design.md). It knows Writ and
# nothing of the DBMS.

add_library(MemoriaFlow STATIC)

file(GLOB MEMORIA_FLOW_SOURCES CONFIGURE_DEPENDS lib/*.cpp)
target_sources(MemoriaFlow PRIVATE ${MEMORIA_FLOW_SOURCES})
target_include_directories(MemoriaFlow PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(MemoriaFlow PUBLIC Core Logos::writ)
set_target_properties(MemoriaFlow PROPERTIES OUTPUT_NAME memoria_flow)

# The nodes' schema (ir/flow.logos) and its C++ views, as the SQL engine's IRs have them.
find_program(MEMORIA_LOGOSC logosc HINTS "${LogosWrit_DIR}/bin" "${LogosWrit_DIR}/../../../bin" ENV LOGOSC)
if(MEMORIA_LOGOSC)
  add_custom_target(flow-ir-update
    COMMAND ${CMAKE_COMMAND} -DLOGOSC=${MEMORIA_LOGOSC} -DIR_DIR=${CMAKE_CURRENT_SOURCE_DIR}/ir -DNAMES=flow
            -DOUT_DIR=${CMAKE_CURRENT_SOURCE_DIR}/ir -P ${PROJECT_SOURCE_DIR}/cmake/SqlIrGenerate.cmake
    COMMENT "Generating the dataflow's views (ir/flow_ir.hpp)"
    VERBATIM)
endif()
