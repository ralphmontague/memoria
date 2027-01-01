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
#include "../storage/storage.hpp"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace memoria::sql { struct DatalogLibrary; }

namespace memoria::sql::reeve {

struct Diag;
struct Module;
struct Trace;

// What a module's text makes in its schema.
struct Definition {
    struct Fn {
        std::string name;
        char kind{'f'};                       // 'p': a task, a procedure
        std::string args, returns;            // SQL's: "id integer, msg jsonb", "jsonb"
        std::string types;                    // the arguments' types: "integer, jsonb"
        std::string body{};                   // of an actor's: "clerk.placed"; empty: the name
    };
    struct Event {                            // an actor's `pub event`: a view that takes INSERTs
        std::string name;
        std::vector<std::pair<std::string, std::string>> cols;     // the actor first
    };
    std::string name;
    std::vector<Fn> fns;
    std::vector<Event> events;
    std::vector<std::pair<std::string, uint32_t>> uses;            // the modules it names, and where
    std::vector<std::string> services;                             // `use service`: foreign servers, there or not yet
    std::shared_ptr<const Module> module;                          // the text parsed
    std::vector<std::pair<std::string, uint32_t>> sql_functions;   // the functions of SQL's it calls
};

// Errors of a text as one of SQL's, and an error's frames as JSON.
Unexpected told(std::string_view text, const std::vector<Diag>& errors);
std::string error_frames(const Trace& t);
// Its errors come together: the first in the message and the position, all in the DETAIL.
// `library`: the server's, whose texts the module's rules may bring in.
Expected<Definition> define(std::string_view text, const DatalogLibrary* library = nullptr);
// The texts of Deem's library that are kept with a module: of the function `library` in its schema, whose body has them; null: it has none.
std::shared_ptr<const std::map<std::string, std::string, std::less<>>> library_kept(const SessionCatalog& c, uint64_t schema);
bool is_library(const Function& f) noexcept;
// Its functions made, those that are gone dropped, by SQL of the session's. `place`: the
// statement's byte of a byte of the text.
// `check`: the tables that its rules read are looked at (check_function_bodies).
Expected<void> define_module(const Definition& d, std::string_view text, bool or_replace, bool check, Ctx& ctx);
Expected<void> drop_module(const std::string& name, bool cascade, Ctx& ctx);
bool is_module(const SessionCatalog& c, std::string_view name);
// SV2 (docs/reeve-services-design.md): its calls of services against what these say of themselves, where it is known.
Expected<void> check_service_calls(const Definition& d, std::string_view text, const Session& session, const SessionCatalog& cat);
std::string description_json(const ForeignServer& s);
// Of a module, as a service has it.
std::string description_json(std::string_view module, const ServiceDescription& d);

// For models (11): a piece of code run and undone, its report, a JSON text; one run and kept (DO);
// the report of the session's last run; the runs' relations.
Expected<std::string> try_piece(std::string_view code, Storage& st, Ctx& ctx);
// Why the relation of rules that a piece's value is has the row, a JSON document of columns, or has none (11.8).
Expected<std::string> why_piece(std::string_view code, std::string_view row, Storage& st, Ctx& ctx);
Expected<void> do_piece(std::string_view code, Storage& st, Ctx& ctx);
// The text of a module of the database with a piece put into it.
Expected<std::string> module_with(const SessionCatalog& c, std::string_view name, std::string_view piece);
std::optional<std::string> last_report(Session& s);
// The program as relations (11.6): `which` from modules on.
std::vector<std::vector<SessionCell>> program_rows(const SessionCatalog& cat, std::unordered_map<const void*, std::shared_ptr<void>>& caches, const Session& session, SessionRelation which);
// The rows under a number, while the statement they were given to runs; null: none.
SqlRows held_rows(std::unordered_map<const void*, std::shared_ptr<void>>& caches, int64_t number);
// Those of a `pub state` of actors, where they run.
// `reeve_actor_why`, `reeve_actor_would`, of the actors that the session sees now.
Expected<std::string> examine_actor(const std::string& id, bool would, const std::string& facts, const std::function<Expected<void>(const std::string& module)>& may, Ctx& ctx);
Expected<SqlRows> state_rows(std::string_view state, const std::optional<std::string>& actor, Ctx& ctx);
std::vector<std::vector<SessionCell>> run_rows(const std::unordered_map<const void*, std::shared_ptr<void>>& caches, SessionRelation which);

// Whether an open function may write, by its module's text (writes.cpp).
bool module_function_may_write(const StoreAccess& st, const Function& f, int depth);

Expected<Value> call_function(const Function& f, std::span<const Value> args, Ctx& ctx);
Expected<std::vector<std::vector<Value>>> call_function_rows(const Function& f, std::span<const Value> args, Ctx& ctx);

}
