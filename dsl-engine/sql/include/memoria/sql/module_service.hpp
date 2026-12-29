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

// The modules of a database as services (docs/reeve-services-design.md, "SV5 in detail"): what a session's role may
// call, and a call. It is the other side of ServicePeer: who has the network, msqld, or a test in one process, puts the two together.

#include <memoria/core/error.hpp>
#include <memoria/sql/service_peer.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql {

class Database;

struct ModuleCall {
    std::string_view interface;                              // "DATABASE.MODULE"; empty: the actor's
    std::span<const uint8_t> actor;                          // who is called, the 32 bytes of a `Ref`; empty: the module
    std::optional<ServicePeer::Digest> digest;               // of the description that the command was made by, if the caller says it
    std::span<const uint8_t> command;                        // 8-aligned
    std::function<void(std::string_view)> begins;            // told the method, `shop.order`, before it runs
    bool takes_rows{true};                                   // the caller has a stream for the method's `Out<T>`; it is an error, and nothing done, if the method has one and he does not
};
struct ModuleAnswer {
    std::vector<uint8_t> reply;
    ServiceMessages rows;                                    // of the method's `Out<T>`, before the reply
    bool streams{};                                          // it has one
    // The reply is the error 57014, as the session's interrupt() was asked for; `partly`: something of the call stays.
    bool cancelled{}, partly{};
};

// The interfaces of the modules that there are, in the order of their names; `open`: of those alone that the session's role may use.
std::vector<std::string> module_interfaces(const Database& session, bool open = false);
// The mark in the 32 bytes of a `Ref` of an actor (ActorHost::mark()); none: they are of no actor.
std::optional<uint64_t> actor_mark(std::span<const uint8_t> ref);
// What a service says of itself to the session's role: the functions that this one may call. 3F000: there is no such module; 42501: it is
// closed to the role.
Expected<std::vector<uint8_t>> describe_module(Database& session, std::string_view interface);
// A statement of the session, or several, of a task; not in a transaction. What a function fails with is an answer too, `Err(reeve.Error)`. An
// error here: there is no such module, method or actor, and nothing was done. None: the interface is another one by now, and nothing was done.
Expected<std::optional<ModuleAnswer>> call_module(Database& session, const ModuleCall& call);

}
