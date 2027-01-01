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


# Actors in a store (docs/actors-shard-design.md): their queues and states, and rule machines as actors. Without the SQL engine.

add_library(MemoriaActors STATIC)

file(GLOB MEMORIA_ACTORS_SOURCES CONFIGURE_DEPENDS lib/*.cpp)
target_sources(MemoriaActors PRIVATE ${MEMORIA_ACTORS_SOURCES})
target_include_directories(MemoriaActors PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(MemoriaActors PUBLIC MemoriaMachine MemoriaCircuit MemoriaReplication AppInit Stores Containers)
set_target_properties(MemoriaActors PROPERTIES OUTPUT_NAME memoria_actors)

# The way between servers over HRPC (docs/shard-copies-design.md, SC-b). Apart, so that a shard needs no reactor.
add_library(MemoriaActorsLinks STATIC links/hrpc_links.cpp)
target_link_libraries(MemoriaActorsLinks PUBLIC MemoriaActors ReactorLib $<$<TARGET_EXISTS:HRPCQuicLib>:HRPCQuicLib>)
# Certificates (docs/group-links-design.md). The runtimes are configured after this, so it is asked when the build files are written.
target_compile_definitions(MemoriaActorsLinks PUBLIC $<$<TARGET_EXISTS:HRPCQuicLib>:MEMORIA_LINKS_QUIC>)
set_target_properties(MemoriaActorsLinks PROPERTIES OUTPUT_NAME memoria_actors_links)
