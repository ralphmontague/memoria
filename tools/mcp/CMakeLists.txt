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

# The Model Context Protocol without tools: JSON, the messages, the stdio transport. A
# server is a memoria::mcp::Service: datascope's, and mdatalog's (--mcp).
add_library(McpLib STATIC)
file(GLOB MCP_LIB_SOURCES CONFIGURE_DEPENDS lib/*.cpp)
target_sources(McpLib PRIVATE ${MCP_LIB_SOURCES})
target_include_directories(McpLib PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(McpLib PUBLIC IntrospectCore)
set_target_properties(McpLib PROPERTIES OUTPUT_NAME memoria_mcp)
