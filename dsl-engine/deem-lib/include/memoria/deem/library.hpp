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

// The library of Deem: texts of components, brought in by `.use` (docs/deem-components-design.md, 5).

#include <memoria/sql/datalog.hpp>

#include <functional>
#include <string>
#include <string_view>

namespace memoria::deem {

// kb-anchor: deem.library
// The texts that are built in; with a directory, its `NAME.dl` before them.
sql::DatalogLibrary library(const std::string& directory = {});

// What reads the texts that a machine's rules give it (circuit::Machine::set_reader): the language, with these texts to `.use`.
std::function<Expected<ee::Program>(std::string_view, const std::string&, const ee::Program&)> reader(sql::DatalogLibrary library = deem::library());

// The first line of a text's first comment: what it is for.
std::string about(std::string_view text);

}
