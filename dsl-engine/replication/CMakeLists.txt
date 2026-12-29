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

# One server's part in a Raft group (docs/raft-core-design.md): the core, a function without I/O, and the log it writes.

add_library(MemoriaReplication STATIC)

file(GLOB MEMORIA_REPLICATION_SOURCES CONFIGURE_DEPENDS lib/*.cpp)
target_sources(MemoriaReplication PRIVATE ${MEMORIA_REPLICATION_SOURCES})
target_include_directories(MemoriaReplication PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(MemoriaReplication PUBLIC Core AppInit Stores Containers)
set_target_properties(MemoriaReplication PROPERTIES OUTPUT_NAME memoria_replication)
