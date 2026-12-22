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

# M3 Q7 (docs/sql-stored-queries-design.md): the stored queries' printed texts against
# PostgreSQL's (pg_views, pg_matviews, pg_policies, pg_get_function_sqlbody), label
# `viewdiff`: each inputs/<name>.sql through msql and a temporary PostgreSQL cluster
# (the newest installed); a unit that differs and is not listed in
# expected/<name>.sql.diffs fails, as one listed that is now equal. msql only: it runs
# where msqld is not built.

if (NOT TARGET msql)
  return()
endif()
find_program(VIEWDIFF_PYTHON python3)
find_program(VIEWDIFF_PSQL psql)
file(GLOB VIEWDIFF_INITDBS /usr/lib/postgresql/*/bin/initdb)
if (NOT VIEWDIFF_PYTHON OR NOT VIEWDIFF_PSQL OR NOT VIEWDIFF_INITDBS)
  message(STATUS "viewdiff: not run (it needs python3, psql and PostgreSQL's initdb)")
  return()
endif()
list(SORT VIEWDIFF_INITDBS COMPARE NATURAL ORDER DESCENDING)
list(GET VIEWDIFF_INITDBS 0 _initdb)
get_filename_component(VIEWDIFF_PGBIN ${_initdb} DIRECTORY)
file(GLOB VIEWDIFF_INPUTS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/inputs/*.sql)
add_test(NAME viewdiff
  COMMAND ${VIEWDIFF_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/viewdiff.py --msql $<TARGET_FILE:msql> --psql ${VIEWDIFF_PSQL}
          --pgbin ${VIEWDIFF_PGBIN} --expect ${CMAKE_CURRENT_SOURCE_DIR}/expected ${VIEWDIFF_INPUTS})
set_tests_properties(viewdiff PROPERTIES LABELS viewdiff TIMEOUT 600)
