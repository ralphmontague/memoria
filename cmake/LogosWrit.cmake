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

# Writ/C++ from Logos (ADR 0063 C2), included by the top level and by mbt.
# Memoria goes with Logos's current development: older ones are not supported, and
# nothing is kept for them. The version says little between two releases, so what
# Memoria needs last is looked for by name (MEMORIA_LOGOS_WRIT_HEADER: the heap frames
# of peg_gen_cpp's parsers, Logos's ADR 0070, 2027-01-01).
#
# Where: LogosWrit_DIR, or CMAKE_PREFIX_PATH, or else the tree of the logosc
# that LOGOSC names (or logosc on PATH): `logosc --print-prefix` is a Logos
# build directory (LogosWritConfig.cmake at its root) or an installed version
# tree (lib/cmake/LogosWrit).

set(MEMORIA_LOGOS_WRIT_VERSION 0.199.0)
set(MEMORIA_LOGOS_WRIT_HEADER logos/writ/peg_frames.hpp)

find_package(LogosWrit CONFIG QUIET)
if(NOT LogosWrit_FOUND)
    if(DEFINED ENV{LOGOSC})
        set(_memoria_logosc "$ENV{LOGOSC}")
    else()
        find_program(_memoria_logosc logosc)
    endif()
    if(_memoria_logosc)
        execute_process(COMMAND "${_memoria_logosc}" --print-prefix
            OUTPUT_VARIABLE _memoria_logos_prefix OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        foreach(_dir "${_memoria_logos_prefix}" "${_memoria_logos_prefix}/lib/cmake/LogosWrit")
            if(_memoria_logos_prefix AND EXISTS "${_dir}/LogosWritConfig.cmake")
                set(LogosWrit_DIR "${_dir}" CACHE PATH "Writ/C++ package (from logosc --print-prefix)" FORCE)
                break()
            endif()
        endforeach()
        find_package(LogosWrit CONFIG QUIET)
    endif()
endif()
if(NOT LogosWrit_FOUND)
    message(FATAL_ERROR "Writ/C++ (Logos ${MEMORIA_LOGOS_WRIT_VERSION} or newer) not found: pass -DLogosWrit_DIR=<logos-build>, "
        "or CMAKE_PREFIX_PATH=<prefix>/lib/logos/<slot>, or put logosc on PATH (or LOGOSC=<path to logosc>)")
endif()
if(LogosWrit_VERSION VERSION_LESS MEMORIA_LOGOS_WRIT_VERSION)
    message(FATAL_ERROR "Memoria needs Writ/C++ (Logos) ${MEMORIA_LOGOS_WRIT_VERSION} or newer; found ${LogosWrit_VERSION} at ${LogosWrit_DIR}")
endif()
get_target_property(_memoria_logos_includes Logos::writ INTERFACE_INCLUDE_DIRECTORIES)
set(_memoria_logos_new NO)
foreach(_dir ${_memoria_logos_includes})
    if(EXISTS "${_dir}/${MEMORIA_LOGOS_WRIT_HEADER}")
        set(_memoria_logos_new YES)
    endif()
endforeach()
if(NOT _memoria_logos_new)
    message(FATAL_ERROR "Writ/C++ at ${LogosWrit_DIR} is older than what Memoria needs (it has no ${MEMORIA_LOGOS_WRIT_HEADER}): build Logos's current dev")
endif()
message(STATUS "Writ/C++ ${LogosWrit_VERSION} from ${LogosWrit_DIR}")
