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
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::msqld {

// The system database's number in the group; the others have their OIDs, which are larger.
constexpr uint32_t SystemDatabase = 1;

// A data directory is one process's: to be asked for before anything in it is changed, also by what was cut short there. It is held as long as somebody here has
// what this returns. None: there is no such directory yet.
Expected<std::shared_ptr<void>> hold_directory(const std::string& data);

struct GroupSettings {
    using Address = actors::HrpcLinks::Address;
    std::map<uint64_t, Address> servers;                        // --copies; the group's list counts when it has one
    uint64_t self{};                                            // 0: it is no group's. --copy, or what the directory says
    std::string join;                                           // --join: the group that a server with an empty directory comes to
    // How they know each other (docs/group-links-design.md): by certificates, or `plain`, whoever reaches a port is believed.
    struct Ways {
        bool plain{};
        std::string certificate, key, authority;                // files
        std::string listen;                                     // an IPv4 address; none: HrpcLinks::Settings::listen
        bool any() const noexcept { return plain || !certificate.empty() || !key.empty() || !authority.empty() || !listen.empty(); }
    };
    Ways ways;
    bool ends{};                                                // the group is given up, and all that this server has of it goes into the databases
    double compare_days{7};                                     // how often the copies of each database are compared; 0: never by themselves
    uint64_t log_mb{1024};                                      // how much of the log is kept for servers that are away

    bool there() const noexcept { return self; }
    // "1=HOST:PORT,2=NAME@HOST:PORT", IPv4 addresses or names of hosts, NAME what the server's certificate is of if it is not HOST, and the one of them that this
    // server is. None and 0: the directory knows them.
    static Expected<GroupSettings> of(const std::string& servers, uint64_t self, Ways ways);
    static Expected<std::map<uint64_t, Address>> list(const std::string& servers, std::string_view option);
    // Whether this server can talk to these, and to those that come.
    Expected<void> fits(const std::map<uint64_t, Address>& all) const;
};
bool is_group(std::string_view text);           // as GroupID::group is
// HOST:PORT or NAME@HOST:PORT; an error says what is wrong.
Expected<GroupSettings::Address> address_of(std::string_view text);
std::string shown(const sql::GroupServers::One& at);

// What the file says.
struct GroupID {
    std::string group;                          // a UUID
    uint64_t server{};                          // that began with it here; 0: none yet
    bool joins{};                               // it came with nothing, and has not begun yet
    bool ends{};                                // --make-group gives the group up, and was not done with it
};
// `data`: the data directory. None: it is no group's.
Expected<std::optional<GroupID>> group_id(const std::string& data);
Expected<void> write_group_id(const std::string& data, const GroupID& id);
// The directory `data` is to be, or is, of a server of a group: before anything in it is opened. None: of none, and nobody asks for that. What another server gave
// is in its place after that. `settings` has the server's number then.
struct Begins {
    GroupID id;
    sql::Copies::At at;
};
Expected<std::optional<Begins>> begins_in_group(GroupSettings& settings, const std::string& data, const std::function<std::string (uint32_t, const std::string&)>& file);
// --make-group in a directory of a group: it is given up, and no other start takes the directory from now on. With what it is to be opened once more; none: there
// is nothing to take from its log.
Expected<std::optional<GroupSettings>> gives_up_group(const std::string& data);
// --move: the servers of `to` are at other addresses now. A server that is stopped. What it says to whoever asked.
Expected<std::string> move_in_group(const std::string& data, const std::map<uint64_t, GroupSettings::Address>& to);
// It is no group's any more: the log and the state go too.
Expected<void> leave_group(const std::string& data);

// The group's part of a server.
struct GroupPart {
    GroupSettings settings;
    std::shared_ptr<actors::HrpcLinks> links;   // none: a group of one server, which was told of no way to others
    std::unique_ptr<sql::Copies> copies;

    // `cpu`: the reactor's thread that has the connections.
    static Expected<std::unique_ptr<GroupPart>> open(const GroupSettings& settings, const Begins& begins, const std::string& data, int cpu,
                                                     std::function<void (uint32_t)> makes_room);
    std::vector<sql::GroupRow> rows() const;
    // ServerHooks::change_group.
    Expected<std::string> change(std::optional<int64_t> goes, const std::optional<std::string>& comes, bool moves);
    // The certificates' files are read again. What is wrong with them is said in the log, and the old ones stay. Any reactor's thread.
    void new_certificates();
    // Each second, in one thread: what ends soon is said once a day, and when it ends.
    void look_at_certificates();

private:
    std::string group_;
    struct Said {
        std::chrono::system_clock::time_point until;
        bool ended{};
        std::chrono::steady_clock::time_point at;
    };
    std::map<uint64_t, Said> said_;
};

}
