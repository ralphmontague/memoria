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

// A Datalog rule as L4 (docs/sql-l4-design.md, L5, P6): its body a Datalog block (a `Join`
// with `dl`), its head a `Map` over it. The row engine's planner orders the body when the
// document is lowered, once per plan of the rule (a delta literal, a counting term's).

#pragma once

#include "../analyze/l4_row.hpp"
#include "../front/dl_state.hpp"

#include <memoria/ee/analysis.hpp>
#include <memoria/sql/datalog_engine.hpp>
#include <memoria/sql/text_pool.hpp>

#include <atomic>
#include <optional>
#include <string>

namespace memoria::sql {

// Tests (M5's law L5): each rule's document verified (l4::verify) before it is lowered; a
// violation is the rule's error, "L4: ...".
inline std::atomic<bool> dl_check_l4{false};

// The rule `r` of `prog` as an L4 document; its relations the environment's `relations` by
// their ids, its constants' strings kept in `consts` (their symbols numbered in `dl`). On
// a rule that cannot be evaluated, none, and `error` Datalog's message
// ("file:line:column: variable X is not bound here", ...).
std::optional<logos::writ::WritCtr> rule_l4(const ee::Program& prog, const ee::Rule& r, TextPool& consts, DlState& dl, RowEnv& env,
                                            std::string& error);

}   // namespace memoria::sql
