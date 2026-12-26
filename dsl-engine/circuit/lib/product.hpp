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

#include <memoria/ee/ir.hpp>

#include <string>

namespace memoria::circuit {

// Two atoms of a body that nothing joins, not even by way of others: each match of the one meets
// each of the other. An atom without variables is a condition, and multiplies nothing. The note's
// text, or nothing. The rule is checked.
std::string product(const ee::Program& program, const ee::Rule& rule);

// As a program writes it; what is computed as `..`.
std::string text_of(const ee::Atom& atom);

}
