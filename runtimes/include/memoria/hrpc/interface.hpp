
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
#pragma once

// Logos's interfaces (ADR 0064) over HRPC (docs/reeve-services-design.md, 4): an interface's root object is
// the endpoint of its name, a command's document the request's `parameters`, the reply's the response's
// `result`. Documents are images of Writ (8-aligned), as `logos-idl`'s clients and Reeve make them.

#include <memoria/hrpc/hrpc.hpp>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::hrpc {

using InterfaceImage = std::vector<uint8_t>;

// Logos's endpoint_id_from_name(): FNV-1a of 64 bits, four times with other seeds.
EndpointID endpoint_id_of_name(std::string_view name) noexcept;

// What the caller tells of itself in the request's `metadata`.
struct CallerInfo {
    static constexpr NamedCode ACTION     = NamedCode(1, "action");
    static constexpr NamedCode TIMEOUT_MS = NamedCode(2, "timeout_ms");
    static constexpr uint64_t  FIELDS     = 2;

    std::string action;                              // the same for all tries of one thing; empty: none
    std::optional<std::chrono::milliseconds> left;   // till it gives up

    static CallerInfo of(const Request& rq);
};

// PARSE_ERROR when `command` is no image of a record.
Expected<Request> interface_request(std::span<const uint8_t> command, const CallerInfo& from = {});
// The reply in a response of StatusCode::OK.
Expected<InterfaceImage> interface_reply(const Response& response);

// An interface's root object. `answer` runs in the call's fiber, as a RequestHandlerFn; an error it returns
// says that the command has not been done. UNSUPPORTED for a command that it does not know.
struct ServedInterface {
    std::string name;
    InterfaceImage description;                      // `logosc --emit-idl`'s
    std::function<Expected<InterfaceImage>(std::span<const uint8_t> command, const PoolSharedPtr<st::Context>& ctx)> answer;
};
// These, and `logos.idl.Describe` that tells of them.
void serve_interfaces(st::EndpointRepository& at, std::vector<ServedInterface> all);

// The client's side of `logos.idl.Describe`: its name, the commands, and what a reply to them has.
inline constexpr std::string_view DESCRIBE_INTERFACE = "logos.idl.Describe";
InterfaceImage describe_command(std::string_view interface);
InterfaceImage digest_command(std::string_view interface);
Expected<std::optional<InterfaceImage>> described(std::span<const uint8_t> reply);

}
