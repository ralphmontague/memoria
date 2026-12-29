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

// Values of a program as the documents of a service, and back (docs/reeve-services-design.md, 5),
// by the types that the service's description has.

#include "value.hpp"

#include "../catalog/interface.hpp"

#include <memoria/sql/service_peer.hpp>

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql::reeve {

using Image = std::vector<uint8_t>;       // a document of Writ
using WireShapes = std::map<const service::Schema*, ShapeP>;     // one for all messages of a stream

// An actor as a `Ref` (docs/reeve-services-design.md, "SV5 in detail"): its uuid, the mark of its database's actors, and that it is one of
// Reeve's. `mark`: 0 where there are none but a test's.
using Ref = std::array<uint8_t, 32>;
Ref ref_of(std::string_view actor, uint64_t mark);
struct ActorRef {
    std::string id;
    uint64_t mark{};
};
std::optional<ActorRef> actor_in(std::span<const uint8_t> ref);
// The mark of the actors here, asked for when a value has a `Ref`.
using MarkHere = std::function<Expected<uint64_t>()>;

// What stands here for the objects of a service, other than the actors of this database.
class WireObjects {
public:
    virtual ~WireObjects() = default;
    // The object that a `Ref` of this interface is; `where` begins a message: "store.snapshot: ".
    virtual Expected<Val> taken(const Ref& ref, const std::string& interface, const std::string& where) = 0;
    // The `Ref` that a value is; none: it is no object.
    virtual Expected<std::optional<Ref>> given(const Val& v, const std::string& interface, const std::string& where) = 0;
};
// The interface of any actor of Reeve's.
inline constexpr std::string_view AnyActor = "reeve.Actor";

// What a module that is a service answers with when it fails: any kind, and whether something of the call stays.
inline constexpr std::string_view ErrorSchema = "reeve.Error";

class Wire {
public:
    // `service`: its name, for messages. `objects`: null, if it has none; it outlives this.
    Wire(const service::Description& d, std::string_view service, const service::Method& m, MarkHere mark = {}, WireObjects* objects = nullptr):
        d_(d), m_(m), who_(std::string(service) + "." + m.name), mark_(std::move(mark)), objects_(objects) {}

    // The command that the argument is; an error of the program's (42804, 42703, 22003) if it does not fit.
    // The method's `In<T>`s are fields of it too, arrays, and are not in the command: inputs() has them.
    Expected<Image> command(const Val& argument) const;
    // `poll` is asked now and then whether to go on.
    Expected<std::vector<ServiceMessages>> inputs(const Val& argument, const std::function<Expected<void>()>& poll) const;
    // An answer read: `bad_answer` if it is not what the description says, `Err(e)` raised; `refused` is set if that says that nothing was done.
    Expected<Val> answer(std::span<const uint8_t> image, bool* refused = nullptr) const;
    // Message `n` of the method's `Out<T>`, likewise.
    Expected<Val> message(std::span<const uint8_t> image, size_t n, WireShapes& shapes, size_t& took) const;

    // The side of a service, or of a stub: the argument as it sees it (22023 if it is none of the method's), and the messages and the answer
    // that it gives.
    Expected<Val> argument(std::span<const uint8_t> image, const std::vector<ServiceMessages>& inputs = {}) const;
    Expected<Image> message(const Val& v, size_t n) const;
    Expected<Image> reply(const Val& v) const;
    // An error that a stub has raised, `fail("Variant", .., data)`: as the service's `Err`, if it can be one.
    Expected<Image> refusal(const std::string& kind, const Val& data) const;
    // Whether the method's answer has an `Err`.
    bool refuses() const noexcept { return m_.result.kind == service::Type::result; }
    // Whether that is a module's, which has any error; and the answer that has this one.
    bool fails() const noexcept;
    Expected<Image> failure(const Error& e, bool partly) const;

private:
    const service::Description& d_;
    const service::Method& m_;
    std::string who_;
    MarkHere mark_;
    WireObjects* objects_;
};

}
