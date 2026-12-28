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

// What is behind a call of a service (docs/reeve-services-design.md, "SV2 in detail"): it takes a
// command and gives the answer, documents of Writ as bytes. msqld's go over HRPC; a program that has
// the database in itself gives its own (Database::set_service_peers).

#include <memoria/core/error.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace memoria::sql {

class Interrupt;

struct ServiceAddress {
    enum class Kind: uint8_t { tcp, h2c, h2, h3, quic };
    Kind kind{};
    std::string host;   // without an IPv6 address's brackets
    uint16_t port{};
    // The peer proves by a certificate who it is.
    bool secure() const noexcept { return kind >= Kind::h2; }
};

// Where a service is and who calls it: the options of the foreign server and of the user mapping, and what
// those say that a peer over the network needs.
struct ServiceTarget {
    std::string server;
    std::vector<std::pair<std::string, std::string>> options, mapping;
    ServiceAddress address;
    std::chrono::milliseconds timeout{};           // of a call, its connection with it
    std::string ca, certificate;                   // names in the directory of the keys; empty: none
};

// Whose call it is, and how long that one waits.
struct ServiceCaller {
    const Interrupt* interrupt{};                  // asked for looks alone: who calls takes it; null: none
    std::chrono::steady_clock::time_point until{std::chrono::steady_clock::time_point::max()};
    std::string action;                            // its `action.id`; empty: no action calls
};

// Its errors: those that service_unavailable() makes say that the service has not begun to work,
// service_failed() that it answered with an error and did nothing; after any other error nobody knows. The
// messages may be what the service says, any bytes: they are made UTF-8 and cut to 2000 bytes.
class ServicePeer {
public:
    using Bytes = std::vector<uint8_t>;
    using Digest = std::array<uint8_t, 32>;
    virtual ~ServicePeer() = default;
    // The image that `logos-idl` makes of the interface.
    virtual Expected<Bytes> describe(std::string_view interface, const ServiceCaller& by) = 0;
    // The calling fiber waits, to its end or to `by`'s. `command` is 8-aligned, made by the description of
    // this SHA-256. None: the service has another one by now, and was asked for nothing.
    virtual Expected<std::optional<Bytes>> call(std::string_view interface, const Digest& digest, std::span<const uint8_t> command,
                                                const ServiceCaller& by) = 0;
};
using ServicePeers = std::function<Expected<std::shared_ptr<ServicePeer>>(const ServiceTarget& to)>;

Unexpected service_unavailable(std::string message);
Unexpected service_failed(std::string message);
Unexpected service_no_answer(std::string message);

}
