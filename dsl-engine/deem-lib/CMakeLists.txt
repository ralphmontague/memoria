
# Copyright 2023 Victor Smirnov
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

# The library of Deem (docs/deem-library-design.md): texts of components, *.dl here, which programs bring in by `.use`.
file(GLOB DEEM_TEXTS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*.dl)
add_library(MemoriaDeemLib STATIC lib/library.cpp)
target_include_directories(MemoriaDeemLib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(MemoriaDeemLib PUBLIC MemoriaSql)
set_source_files_properties(lib/library.cpp PROPERTIES OBJECT_DEPENDS "${DEEM_TEXTS}")
