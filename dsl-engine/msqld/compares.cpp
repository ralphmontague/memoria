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

// A database whose disk failed is opened again when the disk works (docs/self-healing-design.md, 4).

// The copies of a group's databases are compared (docs/copies-compared-design.md, 6).

#include "server.hpp"

#include <memoria/reactor/reactor.hpp>

#include <algorithm>
#include <format>

namespace memoria::msqld {

namespace {

using Steady = std::chrono::steady_clock;

int64_t now_tstz()
{
    constexpr int64_t since_1970 = 946'684'800'000'000;
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count() - since_1970;
}

template <typename Fn>
auto on(int cpu, Fn&& fn) -> decltype(fn())
{
    if (reactor::engine().cpu() == cpu) return fn();
    return reactor::engine().run_at(cpu, std::forward<Fn>(fn));
}

}

Expected<uint64_t> Server::compare_copy(const std::string& name, int home, const std::shared_ptr<sql::Copy>& copy)
{
    return on(home, [&]() -> Expected<uint64_t> {
        // On its thread alone: with the state of another server it goes, and comes anew.
        const auto c = copy;
        if (!c || !c->status().leads) {
            return sql::sql_error_detail("25006", std::format("cannot compare the copies of {} here: this server does not lead them", name.empty() ? "the system database" : "database " + name), "");
        }
        return c->compare(now_tstz());
    });
}

Expected<std::string> Server::compare_copies(const std::optional<std::string>& database)
{
    std::string said;
    const auto one = [&](const std::string& name, int home, const std::shared_ptr<sql::Copy>& copy) -> Expected<void> {
        LOGOS_TRY(const uint64_t n, compare_copy(name, home, copy));
        said += std::format("{}{} as after transaction {}", said.empty() ? "" : ", ", name.empty() ? "the system database" : "database " + name, n);
        return {};
    };
    if (!database) { LOGOS_TRY_VOID(one({}, main_, cluster_copy_)); }
    bool there = false;
    for (const auto& h: hosts()) {
        if (database && h->name != *database) continue;
        there = true;
        LOGOS_TRY_VOID(one(h->name, h->home, h->copy));
    }
    if (database && !there) return sql::sql_error_detail("3D000", std::format("database \"{}\" does not exist", *database), "");
    return std::format("each server adds up {}: msql_copies shows how many have the same", said);
}

// The server that leads asks for the next comparison, one database at a time: the one that has waited longest, if that is long enough.
void Server::look_after_copies()
{
    const auto now = Steady::now();
    const double days = options_.group.compare_days;
    if (!group_ || !days || stopping_) return;
    if (!group_->copies->status().settled) {
        led_from_ = {};
        return;
    }
    const auto every = std::chrono::duration_cast<Steady::duration>(std::chrono::duration<double, std::ratio<86400>>(days));
    const auto soon = std::min<Steady::duration>(every, std::chrono::hours(1));
    if (led_from_ == Steady::time_point()) led_from_ = now, compare_next_ = now + soon;         // a server that has just begun to lead has other things to do
    if (now < compare_next_ || compares_.exchange(true)) return;
    if (comparer_.joinable()) (void)comparer_.join();
    comparer_ = fibers::fiber(fibers::attributes{"msqld compares copies", 8u << 20}, [this, every, soon] {
        const int64_t due = now_tstz() - std::chrono::duration_cast<std::chrono::microseconds>(every).count();
        std::optional<int64_t> first;
        std::string name;
        int home = main_;
        std::shared_ptr<sql::Copy> copy;
        const auto look = [&](const std::string& n, int at, const std::shared_ptr<sql::Copy>& c) {
            const auto last = on(at, [&]() -> std::optional<std::pair<int64_t, std::shared_ptr<sql::Copy>>> {
                const auto own = c;
                if (!own || !own->status().leads) return std::nullopt;
                auto r = own->compared_at();
                return r ? std::optional(std::pair(*r, own)) : std::nullopt;
            });
            if (last && last->first <= due && (!first || last->first < *first)) first = last->first, name = n, home = at, copy = last->second;
        };
        look({}, main_, cluster_copy_);
        for (const auto& h: hosts()) look(h->name, h->home, h->copy);
        if (first) {
            if (auto r = compare_copy(name, home, copy); !r && !stopping_) {
                std::fprintf(stderr, "msqld: the copies of %s are not compared now: %s\n", called(name.empty() ? SystemDatabase : 1, name).c_str(), sql::sql_message(r.error()).c_str());
            }
        }
        // The next one when this may be done, and not all at once.
        compare_next_ = Steady::now() + std::min<Steady::duration>(soon, std::chrono::minutes(1));
        compares_ = false;
    });
}

}   // namespace memoria::msqld
