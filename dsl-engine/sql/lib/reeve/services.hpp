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

// Calls of services (docs/reeve-services-design.md, "SV2 in detail").

#include "vm.hpp"
#include "wire.hpp"

#include "../catalog/services.hpp"

#include <string>
#include <vector>

namespace memoria::sql::reeve {

// A method by its name, in the interface that the server's description has: 42883 with the one meant.
// `of`: "the service `store`".
Expected<const service::Method*> method_of(std::string_view of, const service::Interface& i, std::string_view name);
// The one document that a call has.
Expected<Val> argument_of(const std::string& who, std::vector<Val> args);

// A program waits for `what`, outside of the database, and holds nothing of it: the thread has other fibers, and the place among those that
// run another session.
class Outside {
public:
    // `waits`: else it will not take long, and the place is kept.
    Outside(Session& session, std::string_view what, bool waits = true): session_(session), waits_(waits) { if (waits_) session_.waits_for(what); }
    ~Outside() { if (waits_) session_.waits_for({}); }
    Outside(const Outside&) = delete;
    Outside& operator=(const Outside&) = delete;

private:
    StackSuspend suspend_;            // first made, last ended: the place is waited for without it too
    Session& session_;
    const bool waits_;
};

// What the service says of itself, asked now: the calling fiber waits, and no transaction is to be held meanwhile.
Expected<ServiceDescriptionP> ask_description(Session& session, Ctx& ctx, const ForeignServer& s);
// Whose method a call in a text is, "store" or "store.Snapshot"; none: that is known at the run alone, or it is no object's.
std::optional<std::string> called_of(const ForeignServer& s, const Reference& call);
// Where a call in a text does not fit what the service says of itself; nothing is told of what is known at the run alone.
std::vector<Diag> call_problems(const ForeignServer& s, const Reference& call);
// `reeve_methods`: of the services that the session may use.
std::vector<std::vector<SessionCell>> method_rows(const SessionCatalog& cat, const Session& session);

// Whose method is called: a service's, or an object's that it gave.
struct Callee {
    std::string service;
    Val object;                       // null: the service itself
    std::string shown() const;        // "store", "store.Snapshot"
};
Unexpected gone_object(const ObjectO& o);
// The database's service called by a task, or by an action's try, between its transactions. A method with an `Out<T>`
// gives a stream.
Expected<Val> call_service(Run& by, const Callee& of, const std::string& fn, std::vector<Val> args);
// A stub in its place: what it is given and what it gives goes through the interface's types, if they are known.
struct Stubbed {
    Expected<Val> value;
    bool wrong{};                     // the stub does what the service cannot
};
Stubbed call_stub(Run& by, const Callee& of, const std::string& fn, const Val& with, std::vector<Val> args);

}
