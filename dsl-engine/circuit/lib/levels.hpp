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

// The two forms of a rule (docs/datalog-recursion-design.md, section 4): plain, and with levels,
// as a rule of a group has it. Each is made from the other's steps.

#include "pattern.hpp"

#include <functional>
#include <optional>
#include <vector>

namespace memoria::circuit {

// The steps, their relations known, with levels: a match of a relation that `level_of` gives
// another for reads that one, which has a level as its last column, and the head puts out one more
// than the highest level read, 1 without any.
std::vector<PlanStep> with_levels(std::vector<PlanStep> steps, const std::function<std::optional<size_t>(size_t)>& level_of);

// The way back; `without` gives the relation of one with levels.
std::vector<PlanStep> without_levels(std::vector<PlanStep> steps, const std::function<std::optional<size_t>(size_t)>& without);

}
