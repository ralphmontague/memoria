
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
// `result`. `Out<T>` number k is the call's stream k from the service, `In<T>` number k the one to it, each
// message's `data` a `T`. Documents are images of Writ (8-aligned), as `logos-idl`'s clients and Reeve make them.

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
    static constexpr NamedCode USER       = NamedCode(3, "user");
    static constexpr NamedCode DIGEST     = NamedCode(4, "digest");
    static constexpr uint64_t  FIELDS     = 4;

    std::string action;                              // the same for all tries of one thing; empty: none
    std::optional<std::chrono::milliseconds> left;   // till it gives up
    std::string user;                                // who it says it is; empty: it does not say
    std::optional<std::array<uint8_t, 32>> digest;   // SHA-256 of the description that the command was made by

    static CallerInfo of(const Request& rq);
};

// How many streams a method has: `Out<T>`s and `In<T>`s.
struct InterfaceStreams {
    ChannelCode out{}, in{};
};

// PARSE_ERROR when `command` is no image of a record.
Expected<Request> interface_request(std::span<const uint8_t> command, const CallerInfo& from = {}, InterfaceStreams streams = {});
// The reply in a response of StatusCode::OK.
Expected<InterfaceImage> interface_reply(const Response& response);
// A stream's message of a document, and the document of one.
Expected<Message> interface_message(std::span<const uint8_t> image);
Expected<InterfaceImage> interface_image(const Message& message);

// An interface's root object. `answer` runs in the call's fiber, as a RequestHandlerFn; an error it returns
// says that the command has not been done. UNSUPPORTED for a command that it does not know.
struct ServedInterface {
    std::string name;
    InterfaceImage description;                      // `logosc --emit-idl`'s
    std::function<Expected<InterfaceImage>(std::span<const uint8_t> command, const PoolSharedPtr<st::Context>& ctx)> answer;
};
// In `answer`: a message into the method's `Out<T>` number k; the next one of its `In<T>` number k, none after
// the last. CLOSED when the caller has left or its connection broke, so none means that all has come.
// UNSUPPORTED when the caller has opened no such stream. The streams end with `answer`.
Expected<void> put_out(st::Context& ctx, size_t k, std::span<const uint8_t> image);
Expected<std::optional<InterfaceImage>> take_in(st::Context& ctx, size_t k);
// These, and `logos.idl.Describe` that tells of them.
void serve_interfaces(st::EndpointRepository& at, std::vector<ServedInterface> all);

// The same in parts, for a server whose interfaces come and go. A call's command, a response with the reply, and
// one that says that the call has not been run, and why.
Expected<InterfaceImage> interface_command(const Request& rq);
// ADR 0064, I6: the command, sent to an object itself, that takes back `count` of the times that it was given. And how many a
// command takes back; none: it is another one.
InterfaceImage release_command(uint64_t count = 1);
std::optional<uint64_t> released(std::span<const uint8_t> command);

Expected<Response> interface_response(std::span<const uint8_t> reply);
Response interface_refusal(HrpcErrors code, std::string_view why);
// What is asked of `logos.idl.Describe`: its answers are described_as() and interfaces_are(). UNSUPPORTED for what it does not have.
struct DescribeQuestion {
    enum class Of : uint8_t { description, digest, interfaces } of{};
    std::string name;                                // of the interface; `interfaces` has none
};
Expected<DescribeQuestion> describe_question(std::span<const uint8_t> command);
Expected<InterfaceImage> described_as(const std::optional<std::span<const uint8_t>>& bytes);      // the description, or its SHA-256; none: there is no such interface
Expected<InterfaceImage> interfaces_are(std::span<const std::string> names);

// The client's side of `logos.idl.Describe`: its name, the commands, and what a reply to them has.
inline constexpr std::string_view DESCRIBE_INTERFACE = "logos.idl.Describe";
InterfaceImage describe_command(std::string_view interface);
InterfaceImage digest_command(std::string_view interface);
Expected<std::optional<InterfaceImage>> described(std::span<const uint8_t> reply);

}
