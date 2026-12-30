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

# The differential tests against PostgreSQL (docs/sql-testing-plan.md, V1),
# label `pgdiff`: each inputs/<name>.sql runs through psql against msqld and
# against a temporary PostgreSQL cluster; a unit that differs and is not listed
# in expected/<name>.sql.diffs fails, as one listed that is now equal. They
# need psql and PostgreSQL's server binaries (initdb, pg_ctl).

if (NOT TARGET msqld)
  return()
endif()
find_program(PGDIFF_PYTHON python3)
find_program(PGDIFF_PSQL psql)
file(GLOB PGDIFF_PGBINS /usr/lib/postgresql/*/bin/initdb)

# T-R7 (docs/session-store-review.md): generated queries of the spilling
# operators, msql at work_mem 64kB against 1GB; long runs by hand
# (tests/sqldiff/spilldiff.py --msql PATH --seeds A:B).
if (PGDIFF_PYTHON AND TARGET msql)
  add_test(NAME spilldiff
    COMMAND ${PGDIFF_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/../sqldiff/spilldiff.py --msql $<TARGET_FILE:msql> --seeds 1:3)
  set_tests_properties(spilldiff PROPERTIES LABELS "sqldiff;work-mem" TIMEOUT 900)
endif()
# Series 14, R9 (docs/datalog-views-review.md): a query run in many ways, msqld against
# itself; long runs by hand (tests/sqldiff/waysdiff.py --msqld PATH --seeds A:B [--deep]).
if (PGDIFF_PYTHON)
  add_test(NAME waysdiff
    COMMAND ${PGDIFF_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/../sqldiff/waysdiff.py --msqld $<TARGET_FILE:msqld> --seeds 1:4 --queries 40)
  add_test(NAME waysdiff.deep
    COMMAND ${PGDIFF_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/../sqldiff/waysdiff.py --msqld $<TARGET_FILE:msqld> --seeds 1:4 --queries 40 --deep --store oltp)
  set_tests_properties(waysdiff waysdiff.deep PROPERTIES LABELS "sqldiff" TIMEOUT 900)
endif()
# The inputs on a database and its follower (docs/replication-ddl-design.md, 9): needs no PostgreSQL.
if (PGDIFF_PYTHON AND TARGET msql)
  foreach (mode 1 swap)
    foreach (shard RANGE 7)
      add_test(NAME mirrored.${mode}.${shard}
        COMMAND ${PGDIFF_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/mirrored.py $<TARGET_FILE:msql> ${mode} ${shard}/8)
      set_tests_properties(mirrored.${mode}.${shard} PROPERTIES LABELS "pgdiff;mirror" TIMEOUT 900)
    endforeach()
  endforeach()
endif()
if (NOT PGDIFF_PYTHON OR NOT PGDIFF_PSQL OR NOT PGDIFF_PGBINS)
  message(STATUS "pgdiff: not run (it needs python3, psql and PostgreSQL's initdb)")
  return()
endif()
file(GLOB PGDIFF_INPUTS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/inputs/*.sql)
foreach(input ${PGDIFF_INPUTS})
  get_filename_component(name ${input} NAME_WE)
  add_test(NAME pgdiff.${name}
    COMMAND ${PGDIFF_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/pgdiff.py --msqld $<TARGET_FILE:msqld> --psql ${PGDIFF_PSQL}
            --expect ${CMAKE_CURRENT_SOURCE_DIR}/expected ${input})
  set_tests_properties(pgdiff.${name} PROPERTIES LABELS pgdiff TIMEOUT 600)
endforeach()

# V6 (docs/sql-testing-plan.md): random differential queries, a short run; long runs
# by hand (tests/sqldiff/sqldiff.py --seeds A:B).
add_test(NAME sqldiff
  COMMAND ${PGDIFF_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/../sqldiff/sqldiff.py --msqld $<TARGET_FILE:msqld> --psql ${PGDIFF_PSQL}
          --seeds 1:10 --queries 60)
add_test(NAME sqldiff.deep
  COMMAND ${PGDIFF_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/../sqldiff/sqldiff.py --msqld $<TARGET_FILE:msqld> --psql ${PGDIFF_PSQL}
          --seeds 1:6 --queries 60 --deep)
add_test(NAME sqldiff.dml
  COMMAND ${PGDIFF_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/../sqldiff/sqldiff.py --msqld $<TARGET_FILE:msqld> --psql ${PGDIFF_PSQL}
          --seeds 1:6 --queries 60 --dml)
set_tests_properties(sqldiff sqldiff.deep sqldiff.dml PROPERTIES LABELS "pgdiff;sqldiff" TIMEOUT 900)

# Series 13 H-R14 (docs/pg-gaps-cluster-review.md): pg_hba.conf's reading and
# matching against PostgreSQL 19's (pg_hba_file_rules of hostile files, logins
# under random rules with and without TLS) and msqld's reloads under logins.
add_test(NAME hbadiff
  COMMAND ${PGDIFF_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/hbadiff.py $<TARGET_FILE:msqld> ${PGDIFF_PSQL} ${CMAKE_CURRENT_BINARY_DIR}/hbadiff)
set_tests_properties(hbadiff PROPERTIES LABELS "pgdiff;msqld" TIMEOUT 900)
