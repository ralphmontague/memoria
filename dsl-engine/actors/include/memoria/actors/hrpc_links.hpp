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


// Links over HRPC (docs/shard-copies-design.md, "SC-b in detail"): from each server a connection to each other one, over which it sends. Over QUIC, where both
// show a certificate that is bound to their number (docs/group-links-design.md), or over plain TCP.

#pragma once

#include <memoria/actors/links.hpp>
#include <memoria/reactor/socket.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::actors {

// What has to be the same on all servers for a turn to be: the program, the version of a turn, the C library and what its functions choose by.
std::string build_of_this_program();

class HrpcLinks final: public Links {
public:
    struct Address {
        std::string host;                       // an IPv4 address or the name of a host, which is asked for at each new connection (is_host())
        uint16_t port{};
        std::string name{};                     // what this server's certificate has among its subject alternative names, DNS or IP. None: the host
        bool operator==(const Address&) const = default;
    };
    struct Settings {
        std::string group;                      // Shards::Others::group
        uint64_t self{};
        uint64_t shards{};                      // of the directory
        std::map<uint64_t, Address> servers;    // all of them; this one listens at its own
        // The highest number that the group ever gave a server, each once: whoever has one up to it and is not among `servers` was removed, and is told so.
        // 0: that is not known here.
        uint64_t highest{};
        // The server `by`, which has a certificate of the group if there are any, says that this one was removed. In the reactor's thread, each time.
        std::function<void(uint64_t by)> removed;
        // PEM files: this server's certificate with what is between it and the authority, its key, and the authorities whose certificates are believed, which
        // are the group's own. All three, or `plain`. The program calls quic::init_tls() first.
        std::string certificate, key, authority;
        bool checks{true};                      // this server's certificate is refused here if the others would refuse it. Not: for tests of what they do
        // The address to listen at, 0.0.0.0 for all. None: this server's host, and all if that is a name. With `plain` and a name it has to be said, since
        // whoever reaches the port is believed.
        std::string listen;
        bool plain{};                           // TCP: whoever can reach the port is believed. It has to be said
        std::string build;                      // none: build_of_this_program()
        int cpu{};                              // the reactor's thread that has the connections; the program has started it
        size_t batch{1 << 20};                  // bytes that go at once, about
        size_t waiting{64 << 20};               // bytes for one server; what is more is lost, entries and notes first. One message may be larger if it is the only one
        // The IPv4 addresses of a name, in a thread that may wait. None: the system's (reactor::lookup_ipv4()). For tests
        std::function<Expected<std::vector<reactor::IPAddress>>(const std::string& host)> lookup;
        std::chrono::milliseconds pause{100};   // before a connection is tried again, at first
        std::chrono::milliseconds longest{2000};
        std::chrono::milliseconds silence{3000};    // another one that says nothing for so long is gone. Over TCP its machine is asked, which answers for a
                                                    // process that stands still
    };
    static Expected<std::shared_ptr<HrpcLinks>> make(Settings settings);
    // An error: neither an IPv4 address nor a name that a host can have.
    static Expected<void> is_host(std::string_view host);
    ~HrpcLinks() noexcept override;

    // Not in a fiber of the thread that is to have the connections.
    Expected<void> start(Take take, Hear hear) override;
    void send(uint64_t shard, replication::Message message) override;
    void tell(uint64_t to, uint64_t shard, std::vector<uint8_t> note) override;
    void stop() noexcept override;
    // Other addresses, this server's own as it was. Connections to servers that are not among them, or are elsewhere now, end, and nothing more comes from the
    // former. `highest` as in Settings. In any thread but not in a fiber of the one that has the connections; two calls at once are not for this.
    Expected<void> set_servers(std::map<uint64_t, Address> servers, uint64_t highest = 0);
    // The same for a thread that is not to wait, also one that has the connections: it is done in a moment, each call after those before it. The program has
    // started the reactor's threads.
    Expected<void> set_servers_soon(std::map<uint64_t, Address> servers, uint64_t highest = 0);

    struct Certificate {
        std::chrono::system_clock::time_point from, until;
        // 30 days before its end, or in the last third of its time if that is shorter. Also when it has ended.
        bool ends_soon(std::chrono::system_clock::time_point now = std::chrono::system_clock::now()) const noexcept;
        bool operator==(const Certificate&) const = default;
    };
    // This server's, and those of the servers that it is connected to. None over plain TCP. A server that has a new one goes on with the connections that are
    // there, so it is looked up by a handshake of its own each 10 minutes, and sooner if it ends soon.
    std::map<uint64_t, Certificate> certificates() const;
    // Reads the files again. Connections that are made from now on use them, and those that are there go on. An error: everything is as it was. It reads files,
    // so it is not for a reactor's thread.
    Expected<void> new_certificates();

    struct Stats {
        uint64_t messages{}, batches{}, bytes{}, lost{};        // to others
        uint64_t came{}, refused{};                             // from others; connections that were refused, here or there
        std::string why;                                        // the last of those
        uint64_t connections{};                                 // that are there, both ways
    };
    Stats stats() const;
    bool connected(uint64_t server) const noexcept;             // to it; for a moment also to one that is about to refuse

    struct Impl;

private:
    explicit HrpcLinks(std::shared_ptr<Impl> impl) noexcept;
    std::shared_ptr<Impl> impl_;
};

}
