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

// A server that is one of a group with the same databases (docs/msqld-copies-design.md, 13): what it is told of the group, and
// DIR/global/group.id, which says which group a data directory is of.

#include <memoria/actors/hrpc_links.hpp>
#include <memoria/core/error.hpp>
#include <memoria/sql/copies.hpp>

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace memoria::msqld {

// The system database's number in the group; the others have their OIDs, which are larger.
constexpr uint32_t SystemDatabase = 1;

struct GroupSettings {
    std::map<uint64_t, actors::HrpcLinks::Address> servers;     // none: it is no group's
    uint64_t self{};
    // How they know each other (docs/group-links-design.md): by certificates, or `plain`, whoever reaches a port is believed.
    struct Ways {
        bool plain{};
        std::string certificate, key, authority;                // files
        std::string listen;                                     // an IPv4 address; none: HrpcLinks::Settings::listen
    };
    Ways ways;
    uint64_t log_mb{1024};                                      // how much of the log is kept for servers that are away

    bool there() const noexcept { return !servers.empty(); }
    // "1=HOST:PORT,2=NAME@HOST:PORT", IPv4 addresses or names of hosts, NAME what the server's certificate is of if it is not HOST, and the one of them that this
    // server is.
    static Expected<GroupSettings> of(const std::string& servers, uint64_t self, Ways ways);
};

// What the file says.
struct GroupID {
    std::string group;                          // a UUID
    uint64_t server{};                          // that began with it here; 0: none yet
};
// `data`: the data directory. None: it is no group's.
Expected<std::optional<GroupID>> group_id(const std::string& data);
Expected<void> write_group_id(const std::string& data, const GroupID& id);
// It is no group's any more: the log and the state go too.
Expected<void> leave_group(const std::string& data);

// The group's part of a server.
struct GroupPart {
    GroupSettings settings;
    std::shared_ptr<actors::HrpcLinks> links;   // none: a group of one server
    std::unique_ptr<sql::Copies> copies;

    // `cpu`: the reactor's thread that has the connections.
    static Expected<std::unique_ptr<GroupPart>> open(const GroupSettings& settings, const GroupID& id, const std::string& data, int cpu,
                                                     std::function<void (uint32_t)> makes_room);
    std::vector<sql::GroupRow> rows() const;
    // The certificates' files are read again. What is wrong with them is said in the log, and the old ones stay. Any reactor's thread.
    void new_certificates();
    // Each second, in one thread: what ends soon is said once a day, and when it ends.
    void look_at_certificates();

private:
    struct Said {
        std::chrono::system_clock::time_point until;
        bool ended{};
        std::chrono::steady_clock::time_point at;
    };
    std::map<uint64_t, Said> said_;
};

}
