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


# The laws of a shard of actors (docs/actors-shard-design.md, 9): label `actors`.
add_executable(memoria_actors_tests shard_test.cpp shard_log_test.cpp shard_copies_test.cpp shards_copies_test.cpp machine_body_test.cpp shards_test.cpp shard_damage_test.cpp)
target_include_directories(memoria_actors_tests PRIVATE ${CMAKE_SOURCE_DIR}/tests/circuit ${CMAKE_SOURCE_DIR}/tests/unit)     # seeds.hpp, power_cut_disk.hpp, last_point.hpp
target_link_libraries(memoria_actors_tests PRIVATE MemoriaActors MemoriaSql Catch2::Catch2WithMain)
include(Catch)
catch_discover_tests(memoria_actors_tests TEST_PREFIX "actors." PROPERTIES LABELS "actors" TIMEOUT 120)

# Shards on several servers over HRPC (docs/shard-copies-design.md, SC-b): processes on real ports.
add_executable(memoria_actors_links_tests links_test.cpp)
target_link_libraries(memoria_actors_links_tests PRIVATE MemoriaActorsLinks Catch2::Catch2WithMain)
catch_discover_tests(memoria_actors_links_tests TEST_PREFIX "actors.links." PROPERTIES LABELS "actors" TIMEOUT 120)
