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

// Functions that whoever holds the circuit gives it (docs/sql-datalog-views-design.md, 13).

#pragma once

#include <memoria/flow/batch.hpp>

#include <memoria/core/error.hpp>

#include <cstdint>
#include <functional>
#include <span>
#include <string>

namespace memoria::circuit {

// Equal arguments give an equal value, or none, each time: a step finds the rows made with it again by that.
struct OutsideFunction {
    std::string name;                  // as `why_not` tells it
    // false: no value, and the match gives nothing. A condition is one that has the value 1 or none: the calls after it
    // are not made then. An error is the step's.
    std::function<Expected<bool>(std::span<const flow::Word> args, flow::Word& value)> call;
};

}
