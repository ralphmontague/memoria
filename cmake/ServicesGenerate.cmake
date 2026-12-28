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

# Interfaces of Logos's (docs/reeve-services-design.md, SV2): of DIR/NAME.logos what `logosc
# --emit-idl` says of them (NAME.desc) and a client in C++ (NAME_client.hpp), kept in the tree so that a
# build needs no logosc. FILES names those that are kept, of desc,client. cmake -P with LOGOSC, DIR,
# NAME, FILES, OUT_DIR; CHECK=1 compares with DIR's instead (sql.services.fresh_NAME).
string(REPLACE "," ";" FILES "${FILES}")
foreach(kind ${FILES})
    set(file "${NAME}.desc")
    set(flags)
    if(kind STREQUAL "client")
        set(file "${NAME}_client.hpp")
        set(flags --cxx)
    endif()
    execute_process(COMMAND "${LOGOSC}" ${NAME}.logos --emit-idl ${flags} -o "${OUT_DIR}/${file}"
        WORKING_DIRECTORY "${DIR}" RESULT_VARIABLE rc ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "${DIR}/${NAME}.logos: logosc --emit-idl ${flags} failed:\n${err}")
    endif()
    if(CHECK)
        execute_process(COMMAND ${CMAKE_COMMAND} -E compare_files "${OUT_DIR}/${file}" "${DIR}/${file}" RESULT_VARIABLE diff)
        if(NOT diff EQUAL 0)
            message(FATAL_ERROR "${DIR}/${file} is not what ${NAME}.logos generates: cmake --build --preset dev --target services-update, then commit both")
        endif()
    endif()
endforeach()
