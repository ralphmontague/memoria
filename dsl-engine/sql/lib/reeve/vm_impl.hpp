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

// What the machine's files share (vm.cpp, vm_types.cpp, vm_sql.cpp).

#include "vm.hpp"

namespace memoria::sql::reeve {

// A `for`'s place in its sequence, on the machine's stack; a statement's rows.
struct Run::Iter: Obj {
    enum K : uint8_t { list, range, rows, doc, stream } k{};
    TypeId t{TypeId::int4};
    Val of;
    int64_t i{}, lo{}, hi{};
    SessionState& state;
    std::shared_ptr<NestedStmt> stmt;   // its rows are the result's; given back at the end
    std::string key;
    NestedResult r;
    TextPool params;                   // a row of a simple expression refers to them
    ShapeP shape;

    explicit Iter(SessionState& s): state(s) {}
    ~Iter() override
    {
        if (stmt) state.put(std::move(key), std::move(stmt));
        if (k == stream) of.as<StreamO>().leave();       // `break`, `return`, an error
    }
    Expected<Val> row(size_t i) const;
};

}
