// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

// `deem --mcp`: a machine for a model, a server of the Model Context Protocol on the standard input and output
// (docs/datalog-why-design.md, 8; the protocol is memoria/mcp/server.hpp).

#include <memoria/sql/datalog.hpp>

#include <string>

namespace memoria::deem {

// `program`: added first, if it is not empty; `file` names it in the places of rules. `store`: the machine's file, or nothing; one that has a machine takes no
// program. `library`: what `.use` brings in. Returns the process' exit code.
int run_mcp(const std::string& program, const std::string& file, const std::string& store, const sql::DatalogLibrary& library);

}
