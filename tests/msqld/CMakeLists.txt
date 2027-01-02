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

# msqld (docs/msql-design.md, M-c), label `msqld`:
#  - msqld.protocol: a client of the protocol in Python, message by message;
#  - msqld.protocol_threads: the same, msqld on four threads (P3.2);
#  - msqld.stress: mixed load with cancels and terminates (X-R3);
#  - msqld.crash: SIGKILL under writers and DDL, recovery checked (X-R5);
#  - msqld.views: incremental views under sessions, cancels, SIGKILL (R8 of docs/datalog-views-review.md);
#  - msqld.names: the names of databases' files, flushed, and SIGKILL after each change of one;
#  - msqld.clock: the incremental views' clock, with a writer in its way, errors, SIGKILL (docs/sql-views-time-design.md);
#  - msqld.changes: changes_of, its listeners' replicas of relations, cancels, SIGKILL (docs/sql-changes-design.md);
#  - msqld.actors: modules' actors in shards, over restarts, SIGKILL and DDL of databases;
#  - msqld.services: calls of services over HRPC, good ones and bad ones (msqld_test_service);
#  - msqld.modules: modules as services, two msqld that call each other (msqld_test_client);
#  - msqld.fuzz: malformed clients, binary parameters of every type (X-R6);
#  - msqld.resources: descriptors, max_connections, file size limits (X-R7);
#  - msqld.session_store: sessions' stores' files, crash cleanup, no barriers;
#  - msqld.msql_remote: msql's remote connections (msql_remote_test.py);
#  - msqld.psql: psql against msqld on tests/msql/formats.sql, its output
#    compared with PostgreSQL's (tests/msql/formats.expected), when psql is here;
#  - msqld.pg_dump: pg_dump, pg_restore and pg_dumpall (pg_dump_test.py), and
#    PostgreSQL's dump restored into msqld when a PostgreSQL server is installed.

if (NOT TARGET msqld)
  return()
endif()
find_program(MSQLD_PYTHON python3)
if (MSQLD_PYTHON)
  add_test(NAME msqld.protocol
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/msqld_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/protocol)
  set_tests_properties(msqld.protocol PROPERTIES LABELS msqld TIMEOUT 300)
  # The same with the sessions spread over four threads (P3.2,
  # docs/msqld-parallelism-design.md): reads on their sessions' threads,
  # the rest on the database's.
  add_test(NAME msqld.protocol_threads
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/msqld_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/protocol_threads)
  set_tests_properties(msqld.protocol_threads PROPERTIES LABELS msqld TIMEOUT 300 ENVIRONMENT "MSQLD_ARGS=--threads 4")
  # The same on stores of branches (docs/sql-branches-design.md, BR1), on
  # four threads: a SWMR database's statements run on its own thread.
  add_test(NAME msqld.protocol_swmr
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/msqld_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/protocol_swmr)
  set_tests_properties(msqld.protocol_swmr PROPERTIES LABELS "msqld;branches" TIMEOUT 300 ENVIRONMENT "MSQLD_ARGS=--threads 4;MSQLD_STORE=swmr")
  # Branches (docs/sql-branches-design.md, BR2): db/branch, memoria_checkout,
  # BR-L6 to L8 with sessions on four threads.
  add_test(NAME msqld.branches
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/branches_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/branches)
  set_tests_properties(msqld.branches PROPERTIES LABELS "msqld;branches" TIMEOUT 300)
  # The cluster's system database (docs/msqld-cluster-design.md, CL4):
  # roles across databases, logins, CONNECT, DROP ROLE's references.
  add_test(NAME msqld.cluster
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/cluster_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/cluster)
  set_tests_properties(msqld.cluster PROPERTIES LABELS msqld TIMEOUT 300)
  # Series 13 H-R13: the cluster under concurrent role statements, DROP ROLE
  # races, login bursts past CONNECTION LIMIT, SIGKILL under two-phase commits.
  add_test(NAME msqld.cluster_hostile
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/cluster_hostile_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/cluster_hostile)
  set_tests_properties(msqld.cluster_hostile PROPERTIES LABELS msqld TIMEOUT 600)
  # Concurrent transactions as PostgreSQL's clients expect them
  # (docs/msqld-concurrency-design.md): a COMMIT never waits for another
  # session's open transaction (CC1), on the OLTP, SWMR and memory stores.
  add_test(NAME msqld.concurrency
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/concurrency_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/concurrency)
  set_tests_properties(msqld.concurrency PROPERTIES LABELS msqld TIMEOUT 600)
  # Mixed load: spills, streams, cancels and terminates on six threads
  # (docs/system-review.md, X-R3); on build/tsan, no data race.
  add_test(NAME msqld.stress
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/stress_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/stress 20)
  set_tests_properties(msqld.stress PROPERTIES LABELS msqld TIMEOUT 600)
  # SIGKILL under writers and DDL, restarted: acknowledged commits kept
  # (docs/system-review.md, X-R5).
  add_test(NAME msqld.crash
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/crash_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/crash 6)
  set_tests_properties(msqld.crash PROPERTIES LABELS msqld TIMEOUT 600)
  # Incremental views under writers, cancels, DDL and SIGKILL: in every
  # snapshot a view is what its query gives (docs/datalog-views-review.md, R8).
  foreach (store oltp swmr memory)
    add_test(NAME msqld.views_${store}
      COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/views_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/views_${store} 12 2 ${store})
    set_tests_properties(msqld.views_${store} PROPERTIES LABELS "msqld;views" TIMEOUT 600)
  endforeach()
  # The last commit damaged: left and told, or an error (docs/oltp-single-flush-design.md, 4).
  add_executable(memoria_last_point last_point.cpp)
  set_target_properties(memoria_last_point PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")
  target_link_libraries(memoria_last_point PRIVATE AppInit Stores)
  # The C library with a sanitizer's runtime is no library for Python.
  set(FLUSHES_LIBMSQL $<TARGET_FILE:MemoriaSqlC>)
  if (USE_ASAN OR USE_USAN OR USE_TSAN)
    set(FLUSHES_LIBMSQL "none")
  endif()
  add_test(NAME msqld.flushes
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/flushes_test.py $<TARGET_FILE:msqld> $<TARGET_FILE:msql> $<TARGET_FILE:deem>
            $<TARGET_FILE:memoria_last_point> ${FLUSHES_LIBMSQL} ${CMAKE_CURRENT_BINARY_DIR}/flushes)
  set_tests_properties(msqld.flushes PROPERTIES LABELS "msqld;actors" TIMEOUT 300)
  # The names of databases' files after a power cut, and SIGKILL after each change of one. A sanitizer's runtime is to be the first library.
  if (NOT (USE_ASAN OR USE_USAN OR USE_TSAN))
    add_library(msqld_names_shim MODULE names_shim.cpp)
    target_link_libraries(msqld_names_shim PRIVATE ${CMAKE_DL_LIBS})
    add_test(NAME msqld.names
      COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/names_test.py $<TARGET_FILE:msqld> $<TARGET_FILE:msqld_names_shim> ${CMAKE_CURRENT_BINARY_DIR}/names)
    set_tests_properties(msqld.names PROPERTIES LABELS "msqld;actors" TIMEOUT 300)
  endif()
  # changes_of: what listeners are told, under writers, cancels, clients that go and SIGKILL (docs/sql-changes-design.md).
  foreach (store oltp swmr memory)
    add_test(NAME msqld.changes_${store}
      COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/changes_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/changes_${store} ${store})
    set_tests_properties(msqld.changes_${store} PROPERTIES LABELS "msqld;changes" TIMEOUT 300)
  endforeach()
  # The same with a follower, whose commit comes between the writers' (docs/replication-ddl-design.md, 9).
  add_test(NAME msqld.changes_mirror
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/changes_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/changes_mirror oltp)
  set_tests_properties(msqld.changes_mirror PROPERTIES LABELS "msqld;changes;mirror" TIMEOUT 300 ENVIRONMENT "MEMORIA_SQL_MIRROR=1")
  # The clock of the incremental views: rows that go and come with nobody writing (docs/sql-views-time-design.md).
  foreach (store oltp swmr memory)
    add_test(NAME msqld.clock_${store}
      COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/clock_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/clock_${store} ${store})
    set_tests_properties(msqld.clock_${store} PROPERTIES LABELS "msqld;views" TIMEOUT 300)
  endforeach()
  # Actors (docs/reeve-actors-design.md, 8).
  add_test(NAME msqld.actors
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/actors_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/actors)
  set_tests_properties(msqld.actors PROPERTIES LABELS "msqld;actors" TIMEOUT 300)
  # Calls of services over HRPC (docs/reeve-services-design.md, SV3), those of ../unit/data/services.
  if(TARGET HRPCHttpLib)
    add_executable(msqld_test_service service.cpp ${PROJECT_SOURCE_DIR}/tests/http/http_test_support.cpp)
    target_include_directories(msqld_test_service PRIVATE ${PROJECT_SOURCE_DIR}/runtimes)
    target_compile_definitions(msqld_test_service PRIVATE ACME_DIR="${PROJECT_SOURCE_DIR}/tests/unit/data/services")
    target_link_libraries(msqld_test_service PRIVATE HRPCHttpLib AppInit)
    if(TARGET HRPCQuicLib)
      target_link_libraries(msqld_test_service PRIVATE HRPCQuicLib)
      target_compile_definitions(msqld_test_service PRIVATE MSQLD_HRPC_QUIC)
    endif()
    add_test(NAME msqld.services
      COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/services_test.py $<TARGET_FILE:msqld> $<TARGET_FILE:msqld_test_service> ${CMAKE_CURRENT_BINARY_DIR}/services)
    # Alone: it measures how long calls and streams take beside one another, and twenty other tests at once double that.
    set_tests_properties(msqld.services PROPERTIES LABELS "msqld;actors" TIMEOUT 300 RUN_SERIAL TRUE)
    # Modules as services (SV5): two msqld that call each other, and a client that has their descriptions alone.
    add_executable(msqld_test_client client.cpp)
    target_include_directories(msqld_test_client PRIVATE ${PROJECT_SOURCE_DIR}/runtimes)
    target_link_libraries(msqld_test_client PRIVATE MemoriaSql HRPCHttpLib AppInit)
    if(TARGET HRPCQuicLib)
      target_link_libraries(msqld_test_client PRIVATE HRPCQuicLib)
      target_compile_definitions(msqld_test_client PRIVATE MSQLD_HRPC_QUIC)
    endif()
    add_test(NAME msqld.modules
      COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/modules_test.py $<TARGET_FILE:msqld> $<TARGET_FILE:msqld_test_service> $<TARGET_FILE:msqld_test_client> ${CMAKE_CURRENT_BINARY_DIR}/modules)
    set_tests_properties(msqld.modules PROPERTIES LABELS "msqld;actors" TIMEOUT 300)
  endif()
  # Three servers with the same databases (docs/msqld-copies-design.md, 13).
  add_test(NAME msqld.copies
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/copies_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/copies)
  set_tests_properties(msqld.copies PROPERTIES LABELS msqld TIMEOUT 300)
  # Servers that come to a group and go (docs/group-servers-design.md).
  set(MSQLD_SERVERS_TESTS replaced grows moves)
  if(TARGET HRPCQuicLib)
    list(APPEND MSQLD_SERVERS_TESTS certificates)
  endif()
  foreach(kind ${MSQLD_SERVERS_TESTS})
    add_test(NAME msqld.servers.${kind}
      COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/group_servers_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/servers_${kind} ${kind}
              $<$<AND:$<TARGET_EXISTS:msqld_names_shim>,$<STREQUAL:${kind},moves>>:$<TARGET_FILE:$<IF:$<TARGET_EXISTS:msqld_names_shim>,msqld_names_shim,msqld>>>)
    set_tests_properties(msqld.servers.${kind} PROPERTIES LABELS msqld TIMEOUT 300)
  endforeach()
  if(TARGET HRPCQuicLib)
    # The same over connections with certificates, and the certificates by themselves (docs/group-links-design.md, GL-b).
    foreach(kind certificates renewed)
      add_test(NAME msqld.copies.${kind}
        COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/copies_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/copies_${kind} ${kind})
      set_tests_properties(msqld.copies.${kind} PROPERTIES LABELS msqld TIMEOUT 300)
    endforeach()
    # Servers that are known by names, which a library looks up in a file (GL-c). A sanitizer's runtime is to be the first library.
    if(NOT (USE_ASAN OR USE_USAN OR USE_TSAN))
      add_library(msqld_hosts_shim MODULE hosts_shim.cpp)
      target_link_libraries(msqld_hosts_shim PRIVATE ${CMAKE_DL_LIBS})
      add_test(NAME msqld.copies.named
        COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/copies_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/copies_named named
          $<TARGET_FILE:msqld_hosts_shim>)
      set_tests_properties(msqld.copies.named PROPERTIES LABELS msqld TIMEOUT 300)
    endif()
  endif()
  # Databases whose disk fails for a while, under a library that stands for it (docs/self-healing-design.md). A sanitizer's runtime is to be the first library.
  if(NOT (USE_ASAN OR USE_USAN OR USE_TSAN))
    add_library(msqld_disk_shim MODULE disk_shim.cpp)
    target_link_libraries(msqld_disk_shim PRIVATE ${CMAKE_DL_LIBS})
    foreach(kind alone swmr group files damage starts)
      add_test(NAME msqld.healing.${kind}
        COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/healing_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/healing_${kind} $<TARGET_FILE:msqld_disk_shim> ${kind})
      set_tests_properties(msqld.healing.${kind} PROPERTIES LABELS msqld TIMEOUT 300)
    endforeach()
  endif()
  # Malformed clients and binary parameters (docs/system-review.md, X-R6).
  add_test(NAME msqld.fuzz
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/fuzz_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/fuzz 80)
  set_tests_properties(msqld.fuzz PROPERTIES LABELS msqld TIMEOUT 900)
  # At the process's limits: descriptors, max_connections, file size
  # (docs/system-review.md, X-R7).
  add_test(NAME msqld.resources
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/resources_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/resources)
  set_tests_properties(msqld.resources PROPERTIES LABELS msqld TIMEOUT 600)
  # Sessions' stores: their files, a crash's left removed at the restart, no
  # barrier on them (docs/session-store-design.md, SS-L1, SS-L5).
  add_test(NAME msqld.session_store
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/session_store_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/session_store
            $<TARGET_FILE:msql>)
  set_tests_properties(msqld.session_store PROPERTIES LABELS msqld TIMEOUT 300)
endif()
find_program(MSQLD_PSQL psql)
if (MSQLD_PYTHON)
  # msql's remote connections: against msqld, and against a temporary
  # PostgreSQL cluster when its server is installed.
  add_test(NAME msqld.msql_remote
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/msql_remote_test.py $<TARGET_FILE:msqld> $<TARGET_FILE:msql>
            "${MSQLD_PSQL}" ${CMAKE_CURRENT_BINARY_DIR}/msql_remote)
  set_tests_properties(msqld.msql_remote PROPERTIES LABELS "msqld;msql" TIMEOUT 300)
endif()
if (MSQLD_PYTHON)
  # PostgreSQL's pg_dump (17 or later), pg_restore and pg_dumpall against
  # msqld: a dump restored into a new database dumps the same, and a temporary
  # PostgreSQL cluster's dump restores into msqld (docs/sql-pg-dump-design.md);
  # skipped without them.
  add_test(NAME msqld.pg_dump
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/pg_dump_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/pg_dump
            ${CMAKE_CURRENT_SOURCE_DIR}/pg_dump_schema.sql)
  set_tests_properties(msqld.pg_dump PROPERTIES LABELS msqld TIMEOUT 600 SKIP_RETURN_CODE 77)
endif()
if (MSQLD_PSQL AND MSQLD_PYTHON)
  add_test(NAME msqld.psql
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/psql_test.py $<TARGET_FILE:msqld> ${MSQLD_PSQL}
            ${CMAKE_SOURCE_DIR}/tests/msql/formats.sql ${CMAKE_SOURCE_DIR}/tests/msql/formats.expected)
  set_tests_properties(msqld.psql PROPERTIES LABELS msqld TIMEOUT 300)
endif()
