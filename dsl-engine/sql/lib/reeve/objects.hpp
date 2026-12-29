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

// An object of a service, what a `Ref` in its answer is (docs/reeve-services-design.md, "SV6 in detail").

#include "value.hpp"

#include <memoria/sql/service_peer.hpp>

#include <memory>
#include <string>

namespace memoria::sql::reeve {

class Run;

// One `Ref` received. The same object received twice is two of these, equal, and released twice.
struct ObjectO: Obj {
    std::string service;              // its name here
    std::string interface;            // "store.Snapshot"
    ServiceObjectId id{};
    std::shared_ptr<ServiceHold> by;  // null: an actor of another msqld, which no session's end ends, or a test's
    Val stub;                         // a test's: a document of functions
    Run* run{};                       // it ends with this one
    bool gone{};

    ~ObjectO() override { leave(); }
    void let_go(Gone& to) noexcept override { to.take(stub); }
    // Nobody calls it any more; the service hears it.
    void leave();
};

bool same_object(const ObjectO& a, const ObjectO& b) noexcept;
// "store.Snapshot" of the interface "acme.Snapshot" of the service `store`.
std::string shown_object(std::string_view service, std::string_view interface);

}
