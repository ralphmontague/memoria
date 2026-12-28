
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

// msqld's calls of services (docs/reeve-services-design.md, "SV3 in detail"): a ServicePeer over HRPC.
// A session with a service belongs to its reactor thread; there is one for each address and certificate.

#include <memoria/sql/service_peer.hpp>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace memoria::msqld {

struct ServiceSettings {
    std::string keys;                                  // --service-keys; empty: none
    std::chrono::milliseconds opening{10'000};         // a session's, and a question about descriptions
    std::chrono::milliseconds idle{300'000};           // a session without a call is closed after it
    std::chrono::milliseconds cancelled{10'000};       // till a service has to have answered a cancel
};

class ServiceThread;

class Services {
public:
    Services(ServiceSettings settings, int threads);
    ~Services();
    // For Database::set_service_peers; called on a reactor thread, in a fiber. Not after this object.
    sql::ServicePeers peers();
    // On each thread, in a fiber, when nobody calls any more: its sessions are closed.
    void close_here();

private:
    const ServiceSettings settings_;
    std::vector<std::unique_ptr<ServiceThread>> threads_;
};

}
