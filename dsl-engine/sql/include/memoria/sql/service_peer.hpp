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

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace memoria::sql {

// Where a service is and who calls it: the options of the foreign server and of the user mapping.
struct ServiceTarget {
    std::string server;
    std::vector<std::pair<std::string, std::string>> options, mapping;
};

// Its errors: those that service_unavailable() makes say that the service has not begun to work,
// service_failed() that it answered with an error and did nothing; after any other error nobody knows.
class ServicePeer {
public:
    virtual ~ServicePeer() = default;
    // The image that `logos-idl` makes of the interface.
    virtual Expected<std::vector<uint8_t>> describe(std::string_view interface) = 0;
    // The calling fiber waits. `command` is 8-aligned.
    virtual Expected<std::vector<uint8_t>> call(std::string_view interface, std::span<const uint8_t> command) = 0;
};
using ServicePeers = std::function<Expected<std::shared_ptr<ServicePeer>>(const ServiceTarget& to)>;

Unexpected service_unavailable(std::string message);
Unexpected service_failed(std::string message);
Unexpected service_no_answer(std::string message);

}
