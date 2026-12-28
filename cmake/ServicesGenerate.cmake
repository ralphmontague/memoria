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

# The services of Reeve's tests (docs/reeve-services-design.md, SV2): of DIR/acme.logos what
# `logosc --emit-idl` says of its interfaces (acme.desc) and a client in C++ (acme_client.hpp), kept in
# the tree so that a build needs no logosc. cmake -P with LOGOSC, DIR, OUT_DIR; CHECK=1 compares with
# DIR's instead (sql.services.fresh).
foreach(kind desc client.hpp)
    set(file "acme.desc")
    set(flags)
    if(kind STREQUAL "client.hpp")
        set(file "acme_client.hpp")
        set(flags --cxx)
    endif()
    execute_process(COMMAND "${LOGOSC}" acme.logos --emit-idl ${flags} -o "${OUT_DIR}/${file}"
        WORKING_DIRECTORY "${DIR}" RESULT_VARIABLE rc ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "${DIR}/acme.logos: logosc --emit-idl ${flags} failed:\n${err}")
    endif()
    if(CHECK)
        execute_process(COMMAND ${CMAKE_COMMAND} -E compare_files "${OUT_DIR}/${file}" "${DIR}/${file}" RESULT_VARIABLE diff)
        if(NOT diff EQUAL 0)
            message(FATAL_ERROR "${DIR}/${file} is not what acme.logos generates: cmake --build --preset dev --target services-update, then commit both")
        endif()
    endif()
endforeach()
