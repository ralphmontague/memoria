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

// The modules of msqld's databases as services over HRPC (docs/reeve-services-design.md, "SV5 in detail"): who calls,
// whether they may, and the sessions that calls run in. What a module says and does is the engine's (memoria/sql/module_service.hpp).

#include <memoria/core/error.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace memoria::msqld {

struct Hosted;
class Server;
struct ModulePool;                                     // the sessions of a database that calls run in

struct HrpcAddress {
    bool quic{};
    std::string host;                                  // an IPv4 address
    uint16_t port{};                                   // 0: a free one
    std::string shown() const;
    // "tcp://HOST:PORT", "quic://HOST:PORT".
    static Expected<HrpcAddress> of(const std::string& text);
};

struct ServedSettings {
    std::vector<HrpcAddress> listen;                   // --hrpc-listen; none: modules are no services
    std::string certificate, key, client_ca;           // of quic: --tls-cert, --tls-key, --tls-ca
    int calls{32};                                     // --hrpc-calls: at once in a database
    int waiting{1000};                                 // and beside them those that wait for a service or for an actor
    std::chrono::milliseconds idle{300'000};           // a session without a call is ended after it
    std::chrono::milliseconds login{60'000};           // --hrpc-login: a connection nobody has logged in over is closed after it
};

class ServedModules {
public:
    ServedModules(Server& server, ServedSettings settings);
    ~ServedModules();

    // On the main thread, as stop(): the sessions with callers are that thread's.
    Expected<void> listen();
    std::vector<HrpcAddress> addresses() const;        // with the ports that there are
    // No more calls are taken, and those that run are ended.
    void stop();

    // Of a database, on its home thread: the sessions that nobody used for long; all of them, when nobody calls any more.
    void drop_idle(Hosted& h);
    // On the main thread: the connections of those who do not say who they are.
    void drop_strangers();
    void drop_all(Hosted& h);
    // pg_cancel_backend and pg_terminate_backend, on any thread; false: it is no session of ours.
    bool signal(int32_t pid, bool terminate);

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}
