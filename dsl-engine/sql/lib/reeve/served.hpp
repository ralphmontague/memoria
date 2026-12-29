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

// A module of this database as a service (docs/reeve-services-design.md, "SV5 in detail"): what it has open as an
// interface, and a command answered. Who carries both over a network is msqld's (msqld/served.cpp).

#include "vm.hpp"
#include "wire.hpp"

#include "../catalog/services.hpp"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace memoria::sql::reeve {

// How a method is run: a function; a task; what SQL has for an actor (`clerk_new`, `clerk_go(actor, ..)`); and, asked of the
// actor itself, an event that is waited for, and a function.
enum class ServedBy : uint8_t { function, task, sql, event, ask };

struct ServedMethod {
    const service::Method* is{};
    FunctionP sql;                            // SQL's function, whose rights are asked
    ServedBy by{};
    int code{-1};                             // of a function or a task
    int actor{-1};
    std::string what;                         // its event or function
    const std::vector<Param>* params{};
    const Type* ret{};                        // null: it gives nothing
    bool texts{};                             // an argument, or a part of one, comes as SQL's text of it
};

struct Served {
    std::string interface;                    // "DATABASE.MODULE"
    std::shared_ptr<const Program> program;
    ServiceDescriptionP all, told;            // of all that is open; of what the asker may call
    std::unordered_map<uint64_t, ServedMethod> methods;      // of `all`, by the codes of their commands
};
using ServedP = std::shared_ptr<const Served>;

// Kept by a session, for its role, while the catalog stays what it is.
struct ServedAll {
    uint64_t version{}, who{};
    std::map<std::string, ServedP, std::less<>> modules;
    std::unordered_map<uint64_t, std::string> actors;        // the modules of actors' own commands
    bool all_actors{};
};

// A database's name as an interface's has it: `%XX` for a byte that is none of a name's.
std::string interface_prefix(std::string_view database);

// `may`: whether the asker may run a function. 3F000: there is no such module.
Expected<ServedP> serve_module(const SessionCatalog& cat, SessionState& st, std::string_view database, std::string_view module, const std::function<bool(const Function&)>& may);

// What a client that knows the one would misread in the other: a field, or an argument, whose place something else has taken. A line for each
// schema and each method.
std::vector<std::string> misread(const service::Description& was, const service::Description& is);

struct ServedAnswer {
    Image reply;
    ServiceMessages rows;                     // of the method's `Out<T>`
    bool streams{};                           // it has one
};
// In a statement of the asker's, who may do it. An error is one of the call, for `Wire::failure`; `run` knows what stays of it.
// `self`: the actor that is asked, of a method that is its own.
Expected<ServedAnswer> serve(const Served& s, const ServedMethod& m, const std::string& self, std::span<const uint8_t> command, Ctx& ctx, ActionRun& run);
Expected<Image> serve_failure(const Served& s, const ServedMethod& m, const Error& e, const ActionRun& run);

// The mark of the actors here, for Wire; 0: there are none.
MarkHere mark_here(Session& session, bool testing = false);

}
