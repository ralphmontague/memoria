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

# The laws of a group's core (docs/raft-core-design.md, 6): label `replication`.
add_executable(memoria_replication_tests core_test.cpp log_test.cpp group_test.cpp group_states_test.cpp)
target_include_directories(memoria_replication_tests PRIVATE ${CMAKE_SOURCE_DIR}/tests/circuit ${CMAKE_SOURCE_DIR}/tests/unit)     # seeds.hpp, power_cut_disk.hpp
target_link_libraries(memoria_replication_tests PRIVATE MemoriaReplication IntrospectStore Catch2::Catch2WithMain)
include(Catch)
catch_discover_tests(memoria_replication_tests TEST_PREFIX "replication." PROPERTIES LABELS "replication" TIMEOUT 120)
