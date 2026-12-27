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

# The Datalog corpus (souffle/README.md): a test per directory.

file(GLOB MEMORIA_DATALOG_CASES CONFIGURE_DEPENDS LIST_DIRECTORIES true ${CMAKE_CURRENT_SOURCE_DIR}/souffle/*)
foreach(dir ${MEMORIA_DATALOG_CASES})
  if(NOT IS_DIRECTORY ${dir})
    continue()
  endif()
  get_filename_component(name ${dir} NAME)
  set(facts ${dir})
  if(IS_DIRECTORY ${dir}/facts)
    set(facts ${dir}/facts)
  endif()
  add_test(NAME datalog.souffle.${name}
           COMMAND mdatalog ${dir}/${name}.dl -F ${facts} --expect ${dir})
  set_tests_properties(datalog.souffle.${name} PROPERTIES LABELS datalog TIMEOUT 300)
  # The incremental mode's law on the program (docs/sql-engine-design.md, 8.2, I5).
  add_test(NAME datalog-dbsp.souffle.${name} COMMAND mdatalog ${dir}/${name}.dl -F ${facts} --dbsp-check 1)
  set_tests_properties(datalog-dbsp.souffle.${name} PROPERTIES LABELS datalog-dbsp TIMEOUT 300)
  # Every rule folded into its shape (docs/datalog-reasoning-design.md, D2): the same
  # relations, in batch and in steps.
  add_test(NAME datalog-fold.souffle.${name}
           COMMAND mdatalog ${dir}/${name}.dl -F ${facts} --expect ${dir} --fold 1)
  add_test(NAME datalog-fold-dbsp.souffle.${name}
           COMMAND mdatalog ${dir}/${name}.dl -F ${facts} --dbsp-check 1 --fold 1)
  set_tests_properties(datalog-fold.souffle.${name} datalog-fold-dbsp.souffle.${name}
                       PROPERTIES LABELS datalog-fold TIMEOUT 300)
  if(MEMORIA_SQL_JIT)
    # The same program with every rule compiled (docs/sql-engine-design.md, 9.1, J6).
    add_test(NAME datalog-jit.souffle.${name}
             COMMAND mdatalog ${dir}/${name}.dl -F ${facts} --expect ${dir})
    set_tests_properties(datalog-jit.souffle.${name} PROPERTIES LABELS datalog-jit TIMEOUT 300
                         ENVIRONMENT MEMORIA_SQL_JIT=on)
  endif()
endforeach()

# --expect sees a tuple whose text is empty: it passes with the empty line and
# fails without it (M-R20).
set(dir ${CMAKE_CURRENT_SOURCE_DIR}/expect_empty)
add_test(NAME datalog.expect.empty_line COMMAND mdatalog ${dir}/empty.dl -F ${dir} --expect ${dir})
add_test(NAME datalog.expect.empty_line_missing COMMAND mdatalog ${dir}/empty.dl -F ${dir} --expect ${dir}/missing)
set_tests_properties(datalog.expect.empty_line datalog.expect.empty_line_missing PROPERTIES LABELS datalog TIMEOUT 60)
set_tests_properties(datalog.expect.empty_line_missing PROPERTIES WILL_FAIL TRUE)

# V7 (docs/sql-engine-design.md, 5.2.1): random programs against Soufflé and the
# DBSP law on each, a short run; long runs by hand (dldiff.py --seeds A:B).
# -D-: the outputs and .printsize's counts to stdout, as -D dir prints the counts.
set(dir ${CMAKE_CURRENT_SOURCE_DIR}/souffle/eqrel_inc)
add_test(NAME datalog.stdout.printsize COMMAND mdatalog ${dir}/eqrel_inc.dl -F ${dir} -D-)
set_tests_properties(datalog.stdout.printsize PROPERTIES LABELS datalog TIMEOUT 60
                     PASS_REGULAR_EXPRESSION "(^|\n)e\t10201\n")

find_program(DLDIFF_PYTHON python3)
find_program(DLDIFF_SOUFFLE souffle)
if(DLDIFF_PYTHON AND DLDIFF_SOUFFLE)
  add_test(NAME dldiff
           COMMAND ${DLDIFF_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/dldiff.py --mdatalog $<TARGET_FILE:mdatalog>
                   --souffle ${DLDIFF_SOUFFLE} --seeds 1:200)
  set_tests_properties(dldiff PROPERTIES LABELS "datalog;dldiff" TIMEOUT 900)
endif()

# Random programs against an evaluation that shares nothing with the engines: as SQL's views, computed, asked and incremental,
# in batch and as a machine (series 14, R6). Long runs by hand (oracle.py --seeds A:B).
if(DLDIFF_PYTHON)
  add_test(NAME datalog.oracle
           COMMAND ${DLDIFF_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/oracle.py --msql $<TARGET_FILE:msql> --mdatalog $<TARGET_FILE:mdatalog>
                   --seeds 1:300 --jobs 4)
  set_tests_properties(datalog.oracle PROPERTIES LABELS "datalog;sql" TIMEOUT 600 PROCESSORS 4)
endif()

# The corpus as SQL's views (docs/sql-datalog-views-design.md, V1): as_views.txt says which programs a view takes.
find_program(DATALOG_VIEWS_PYTHON python3)
if(DATALOG_VIEWS_PYTHON)
  add_test(NAME datalog.as_views
           COMMAND ${DATALOG_VIEWS_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/as_views.py --mdatalog $<TARGET_FILE:mdatalog> --msql $<TARGET_FILE:msql>)
  set_tests_properties(datalog.as_views PROPERTIES LABELS "datalog;sql" TIMEOUT 300)
  # Incremental views over every type and values that are hard to compare (series 14, R4).
  add_test(NAME datalog.view_values COMMAND ${DATALOG_VIEWS_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/view_values.py $<TARGET_FILE:msql>)
  set_tests_properties(datalog.view_values PROPERTIES LABELS "datalog;sql" TIMEOUT 300)
  if(MEMORIA_SQL_JIT)
    add_test(NAME datalog-jit.as_views
             COMMAND ${DATALOG_VIEWS_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/as_views.py --mdatalog $<TARGET_FILE:mdatalog> --msql $<TARGET_FILE:msql>)
    set_tests_properties(datalog-jit.as_views PROPERTIES LABELS datalog-jit TIMEOUT 300 ENVIRONMENT MEMORIA_SQL_JIT=on)
    add_test(NAME datalog-jit.view_values COMMAND ${DATALOG_VIEWS_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/view_values.py $<TARGET_FILE:msql>)
    set_tests_properties(datalog-jit.view_values PROPERTIES LABELS datalog-jit TIMEOUT 300 ENVIRONMENT MEMORIA_SQL_JIT=on)
  endif()
endif()
