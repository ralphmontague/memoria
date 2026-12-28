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

#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql::reeve {

using Image = std::vector<uint8_t>;       // a document of Writ
using WireShapes = std::map<const service::Schema*, ShapeP>;     // one for all messages of a stream

class Wire {
public:
    // `service`: its name, for messages.
    Wire(const service::Description& d, std::string_view service, const service::Method& m): d_(d), m_(m), who_(std::string(service) + "." + m.name) {}

    // The command that the argument is; an error of the program's (42804, 42703, 22003) if it does not fit.
    // The method's `In<T>`s are fields of it too, arrays, and are not in the command: inputs() has them.
    Expected<Image> command(const Val& argument) const;
    // `poll` is asked now and then whether to go on.
    Expected<std::vector<ServiceMessages>> inputs(const Val& argument, const std::function<Expected<void>()>& poll) const;
    // An answer read: `bad_answer` if it is not what the description says, `Err(e)` raised.
    Expected<Val> answer(std::span<const uint8_t> image) const;
    // Message `n` of the method's `Out<T>`, likewise.
    Expected<Val> message(std::span<const uint8_t> image, size_t n, WireShapes& shapes) const;

    // A stub's side: the argument as the service sees it, and the messages and the answer that it gives.
    Expected<Val> argument(std::span<const uint8_t> image, const std::vector<ServiceMessages>& inputs) const;
    Expected<Image> message(const Val& v, size_t n) const;
    Expected<Image> reply(const Val& v) const;
    // An error that a stub has raised, `fail("Variant", .., data)`: as the service's `Err`, if it can be one.
    Expected<Image> refusal(const std::string& kind, const Val& data) const;
    // Whether the method's answer has an `Err`.
    bool refuses() const noexcept { return m_.result.kind == service::Type::result; }

private:
    const service::Description& d_;
    const service::Method& m_;
    std::string who_;
};

}
