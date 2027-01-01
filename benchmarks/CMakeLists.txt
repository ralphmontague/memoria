
# Copyright 2018-2025 Victor Smirnov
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

add_executable(fibers_bench)
target_link_libraries(fibers_bench PRIVATE FibersLib)
target_sources(fibers_bench PRIVATE fibers_bench.cpp)

add_executable(heaps_bench)
target_link_libraries(heaps_bench PRIVATE Core)
target_sources(heaps_bench PRIVATE heaps_bench.cpp)

add_executable(heap_stack_bench)
target_link_libraries(heap_stack_bench PRIVATE Core)
target_sources(heap_stack_bench PRIVATE heap_stack_bench.cpp)

add_executable(packed_bench)
target_link_libraries(packed_bench PRIVATE Containers)
target_sources(packed_bench PRIVATE packed_bench.cpp)
set_target_properties(packed_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

add_executable(reactor_bench)
target_link_libraries(reactor_bench PRIVATE ReactorLib)
target_sources(reactor_bench PRIVATE reactor_bench.cpp)

# The cost of a block's seal (docs/merkle-design.md, section 3).
add_executable(block_hash_bench)
target_link_libraries(block_hash_bench PRIVATE Core)
target_sources(block_hash_bench PRIVATE block_hash_bench.cpp)
set_target_properties(block_hash_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

add_executable(block_read_bench)
target_link_libraries(block_read_bench PRIVATE AppInit Stores Containers)
target_sources(block_read_bench PRIVATE block_read_bench.cpp)
set_target_properties(block_read_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

# The memory store's commits (docs/merkle-design.md 2.6, the M1 probe).
add_executable(memory_commit_bench)
target_link_libraries(memory_commit_bench PRIVATE AppInit Stores Containers)
target_sources(memory_commit_bench PRIVATE memory_commit_bench.cpp)
set_target_properties(memory_commit_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

# The SWMR store's I/O costs on a real disk (docs/swmr-aio-design.md, S6).
add_executable(swmr_io_bench)
target_link_libraries(swmr_io_bench PRIVATE AppInit Stores Containers)
target_sources(swmr_io_bench PRIVATE swmr_io_bench.cpp)
set_target_properties(swmr_io_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

add_executable(session_spill_bench)
target_link_libraries(session_spill_bench PRIVATE AppInit Stores Containers)
target_sources(session_spill_bench PRIVATE session_spill_bench.cpp)
set_target_properties(session_spill_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

# Commits of an OLTP store that are confirmed later (docs/confirmed-points-design.md).
add_executable(confirmed_bench)
target_link_libraries(confirmed_bench PRIVATE AppInit Stores Containers)
target_sources(confirmed_bench PRIVATE confirmed_bench.cpp)
set_target_properties(confirmed_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

add_executable(log_bench)
target_link_libraries(log_bench PRIVATE AppInit Stores Containers)
target_sources(log_bench PRIVATE log_bench.cpp)
set_target_properties(log_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

add_executable(io_queue_bench)
target_link_libraries(io_queue_bench PRIVATE Stores)
target_sources(io_queue_bench PRIVATE io_queue_bench.cpp)
set_target_properties(io_queue_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

add_executable(hrpc_bench)
target_link_libraries(hrpc_bench PRIVATE ReactorLib RuntimeApi)
target_sources(hrpc_bench PRIVATE hrpc_bench.cpp)
# HTTP/2 and HTTP/3 with the HTTP library; the HTTP tests' certificates.
if (TARGET HRPCHttpLib)
  target_link_libraries(hrpc_bench PRIVATE HRPCHttpLib)
  target_sources(hrpc_bench PRIVATE ${CMAKE_SOURCE_DIR}/tests/http/http_test_support.cpp)
  target_compile_definitions(hrpc_bench PRIVATE MEMORIA_HRPC_BENCH_HTTP=1)
endif()
# HRPC directly over QUIC, with the same certificates.
if (TARGET HRPCQuicLib AND TARGET HRPCHttpLib)
  target_link_libraries(hrpc_bench PRIVATE HRPCQuicLib)
  target_compile_definitions(hrpc_bench PRIVATE MEMORIA_HRPC_BENCH_QUIC=1)
endif()

if (TARGET HttpLib)
  add_executable(http_bench)
  target_link_libraries(http_bench PRIVATE HttpLib)
  target_sources(http_bench PRIVATE http_bench.cpp)
endif()

add_executable(cross_cpu_bench)
target_link_libraries(cross_cpu_bench PRIVATE ReactorLib)
target_sources(cross_cpu_bench PRIVATE cross_cpu_bench.cpp)

# A worker pool on reactors (docs/reactor-queues.md, kind 3): shared queues
# through the reactor's API. -DPOOL_BENCH_MESSAGE_QUEUE builds the same source
# against the MessageQueue that step 5 replaced (dev before step 5).
add_executable(pool_bench)
target_link_libraries(pool_bench PRIVATE ReactorLib)
target_sources(pool_bench PRIVATE pool_bench.cpp)

# Frames against chunks (docs/ctr-api-design.md, section 11, step F4).
add_executable(frames_bench)
target_link_libraries(frames_bench PRIVATE AppInit Stores Containers)
target_sources(frames_bench PRIVATE frames_bench.cpp)
set_target_properties(frames_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

# The write side of frames (docs/ctr-api-design.md, section 11, step F5).
add_executable(frames_write_bench)
target_link_libraries(frames_write_bench PRIVATE AppInit Stores Containers)
target_sources(frames_write_bench PRIVATE frames_write_bench.cpp)
set_target_properties(frames_write_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

# Batches as Writ documents against Q2's words (docs/sql-engine-design.md, 5.4).
add_executable(batch_bench)
target_link_libraries(batch_bench PRIVATE MemoriaEE)
target_sources(batch_bench PRIVATE batch_bench.cpp)

# The dataflow's operators, instructions a row (docs/flow-design.md, 7).
add_executable(flow_bench)
target_link_libraries(flow_bench PRIVATE MemoriaFlow MemoriaEE)
target_sources(flow_bench PRIVATE flow_bench.cpp)

add_executable(sql_bench)
target_link_libraries(sql_bench PRIVATE MemoriaSql)
target_sources(sql_bench PRIVATE sql_bench.cpp)

add_executable(json_bench)
target_link_libraries(json_bench PRIVATE MemoriaSql)
target_sources(json_bench PRIVATE json_bench.cpp)

# A Datalog program as a view: computed, refreshed, kept by the circuit (docs/sql-datalog-views-design.md, 12).
add_executable(views_bench)
target_link_libraries(views_bench PRIVATE MemoriaSql)
target_sources(views_bench PRIVATE views_bench.cpp)

# changes_of: what a writer pays for those who listen, and they (docs/sql-changes-design.md, 10).
add_executable(changes_bench)
target_link_libraries(changes_bench PRIVATE MemoriaSql)
target_sources(changes_bench PRIVATE changes_bench.cpp)

# A database's transactions as commands: what telling them costs, and following (docs/replication-ddl-design.md, 3, 4).
add_executable(commands_bench)
target_link_libraries(commands_bench PRIVATE MemoriaSql)
target_sources(commands_bench PRIVATE commands_bench.cpp)

add_executable(datalog_bench)
target_link_libraries(datalog_bench PRIVATE MemoriaSql)
target_sources(datalog_bench PRIVATE datalog_bench.cpp)

# The CEP benchmark (docs/sql-engine-design.md, 8.2, I6): alerts.dl stepped per
# event; the Drools side is cep/drools.
add_executable(cep_bench)
target_link_libraries(cep_bench PRIVATE MemoriaSql)
target_sources(cep_bench PRIVATE cep_bench.cpp)
target_compile_definitions(cep_bench PRIVATE MEMORIA_CEP_RULES="${CMAKE_CURRENT_SOURCE_DIR}/cep/alerts.dl")

# Many rules (docs/datalog-reasoning-design.md, K0): a load and an event among N rules.
add_executable(rules_bench)
target_link_libraries(rules_bench PRIVATE MemoriaSql MemoriaCircuit)
target_sources(rules_bench PRIVATE rules_bench.cpp)

add_executable(recursion_bench)
target_link_libraries(recursion_bench PRIVATE MemoriaSql MemoriaCircuit)
target_sources(recursion_bench PRIVATE recursion_bench.cpp)

add_executable(machine_bench)
target_link_libraries(machine_bench PRIVATE MemoriaSql MemoriaCircuit)
target_sources(machine_bench PRIVATE machine_bench.cpp)

add_executable(exceptions_bench)
target_link_libraries(exceptions_bench PRIVATE MemoriaSql MemoriaCircuit)
target_sources(exceptions_bench PRIVATE exceptions_bench.cpp)

# What a circle through a negation costs a step.
add_executable(circles_bench)
target_link_libraries(circles_bench PRIVATE MemoriaSql MemoriaCircuit)
target_sources(circles_bench PRIVATE circles_bench.cpp)

add_executable(reasons_bench)
target_link_libraries(reasons_bench PRIVATE MemoriaSql MemoriaCircuit)
target_sources(reasons_bench PRIVATE reasons_bench.cpp)

add_executable(library_bench)
target_link_libraries(library_bench PRIVATE MemoriaSql MemoriaCircuit MemoriaDeemLib)
target_sources(library_bench PRIVATE library_bench.cpp)

add_executable(machine_store_bench)
target_link_libraries(machine_store_bench PRIVATE MemoriaSql MemoriaMachine)
target_sources(machine_store_bench PRIVATE machine_store_bench.cpp)

add_executable(actors_bench)
target_link_libraries(actors_bench PRIVATE MemoriaSql MemoriaActors)
target_sources(actors_bench PRIVATE actors_bench.cpp)
set_target_properties(actors_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

add_executable(copies_bench)
target_link_libraries(copies_bench PRIVATE MemoriaActorsLinks)
target_sources(copies_bench PRIVATE copies_bench.cpp)
set_target_properties(copies_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

add_executable(reeve_actor_bench)
target_link_libraries(reeve_actor_bench PRIVATE MemoriaSql MemoriaActors)
target_sources(reeve_actor_bench PRIVATE reeve_actor_bench.cpp)
set_target_properties(reeve_actor_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

add_executable(reeve_rules_bench)
target_link_libraries(reeve_rules_bench PRIVATE MemoriaSql)
target_sources(reeve_rules_bench PRIVATE reeve_rules_bench.cpp)
set_target_properties(reeve_rules_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

add_executable(machine_memory_bench)
target_link_libraries(machine_memory_bench PRIVATE MemoriaSql MemoriaMachine)
target_sources(machine_memory_bench PRIVATE machine_memory_bench.cpp)

add_executable(demand_bench)
target_link_libraries(demand_bench PRIVATE MemoriaSql MemoriaCircuit)
target_sources(demand_bench PRIVATE demand_bench.cpp)

add_executable(writ_upsert_bench)
target_link_libraries(writ_upsert_bench PRIVATE AppInit Stores Containers)
target_sources(writ_upsert_bench PRIVATE writ_upsert_bench.cpp)

# Short write transactions over 10M counters, OLTPStore against LMDB's C API.
find_package(PkgConfig REQUIRED)
pkg_check_modules(COUNTERS_LMDB REQUIRED IMPORTED_TARGET lmdb)
add_executable(counters_bench)
target_link_libraries(counters_bench PRIVATE AppInit Stores Containers PkgConfig::COUNTERS_LMDB)
target_sources(counters_bench PRIVATE counters_bench.cpp)
set_target_properties(counters_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")
