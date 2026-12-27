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

// Reeve for the session (docs/reeve-design.md, 7): a module's text defined, its functions
// called from SQL, its tests run. In the catalog a module is a schema with a function
// `module` whose body is the text, a function `test`, and one function for each `pub fn`.

#include "../exec/exec.hpp"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace memoria::sql::reeve {

// What a module's text makes in its schema.
struct Definition {
    struct Fn {
        std::string name;
        char kind{'f'};                       // 'p': a task, a procedure
        std::string args, returns;            // SQL's: "id integer, msg jsonb", "jsonb"
        std::string types;                    // the arguments' types: "integer, jsonb"
    };
    std::string name;
    std::vector<Fn> fns;
    std::vector<std::pair<std::string, uint32_t>> uses;            // the modules it names, and where
    std::vector<std::pair<std::string, uint32_t>> sql_functions;   // the functions of SQL's it calls
};

// Its errors come together: the first in the message and the position, all in the DETAIL.
Expected<Definition> define(std::string_view text);
// Its functions made, those that are gone dropped, by SQL of the session's. `place`: the
// statement's byte of a byte of the text.
Expected<void> define_module(const Definition& d, std::string_view text, bool or_replace, Ctx& ctx);
Expected<void> drop_module(const std::string& name, bool cascade, Ctx& ctx);
bool is_module(const SessionCatalog& c, std::string_view name);

// The rows under a number, while the statement they were given to runs; null: none.
SqlRows held_rows(std::unordered_map<const void*, std::shared_ptr<void>>& caches, int64_t number);

Expected<Value> call_function(const Function& f, std::span<const Value> args, Ctx& ctx);
Expected<std::vector<std::vector<Value>>> call_function_rows(const Function& f, std::span<const Value> args, Ctx& ctx);

}
