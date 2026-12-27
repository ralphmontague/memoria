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

// msql --mcp: a database for a model (docs/reeve-design.md, 11): four tools over the connection
// that the shell would have, a file's, one in memory, or a server's.

#include "connection.hpp"

namespace memoria::msql {

int run_mcp(Connection& c);

}
