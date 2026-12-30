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

#include <memoria/actors/shards.hpp>

#include "notes.hpp"

#include <memoria/core/memory/heaps.hpp>
#include <memoria/store/device/shared_device.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <random>
#include <ranges>
#include <set>
#include <thread>
#include <variant>

#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/file.h>
#include <unistd.h>

namespace memoria::actors {

namespace fs = std::filesystem;
using notes::Say;
using notes::What;
using Clock = std::chrono::steady_clock;

std::vector<int> usable_cpus()
{
    std::vector<int> all;
    cpu_set_t set;
    CPU_ZERO(&set);
    if (::sched_getaffinity(0, sizeof(set), &set) == 0) {
        for (int i = 0; i < CPU_SETSIZE; i++) {
            if (CPU_ISSET(i, &set)) {
                all.push_back(i);
            }
        }
    }
    if (all.empty()) {
        all.push_back(0);
    }
    return all;
}

namespace {

std::unexpected<Error> closed() { return make_error(ErrorCode::CLOSED, "the shards are closed"); }

// All shards of a directory, one flush for all of them (docs/shared-device-design.md).
constexpr const char* DATA = "shards.data";
// Their logs, if they have some, likewise. In a file of its own, so that a directory without logs is one without this file.
constexpr const char* LOGS = "shards.log";
// Of a directory that others have too: the group's name and this server's number.
constexpr const char* GROUP = "shards.group";

// What each shard begins with, as a store of its own would.
constexpr uint64_t FIRST_SIZE = 4 << 20;

// The link that carry() is, among those of shards.
constexpr uint64_t CARRIER = (uint64_t{1} << SHARD_BITS) - 1;

// Messages of other servers that wait for a shard's thread. More are lost, as on the way.
constexpr size_t MOST_HEARD = 1024;
// Ticks till a message for another shard goes there again: at first, and at most.
constexpr unsigned FIRST_RESEND = 10, LONGEST_RESEND = 160;
// The same for calls. Whoever waits for one is told something after 100 ticks.
constexpr unsigned LONGEST_CALL_RESEND = 20;
// So many go again at once.
constexpr size_t MOST_RESENT = 1000;
// Notes of other servers that wait for a shard's thread, in bytes. More are lost, as on the way.
constexpr size_t MOST_NOTED = 64 << 20;
// Calls that are under way to the server that leads a shard, and what they have in them.
constexpr size_t MOST_PASSED = 4096, MOST_PASSED_BYTES = 8 << 20;
// What goes in one note, about.
constexpr size_t LARGE_NOTE = 1 << 20;
// Between two tries to open a shard that others have too, at most.
constexpr std::chrono::milliseconds LONGEST_PAUSE{10'000};
// A stop waits so long for others to lead.
constexpr std::chrono::milliseconds LEAVING{1000};
// Between two tries to hand a shard over, at most.
constexpr std::chrono::milliseconds LONGEST_STAY{std::chrono::hours(1)};
// A shard that is to go to another server takes nothing for 10 ticks if that one does not come to lead. So many from one try to the next.
constexpr int FIRST_HANDING = 30, LONGEST_HANDING = 1000;

// The file is these shards' alone while they are open.
struct FileLock {
    int fd{-1};
    FileLock() = default;
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
    ~FileLock() { if (fd >= 0) ::close(fd); }

    Expected<void> take(const fs::path& file)
    {
        const auto failed = [&](const char* what) { return make_error(ErrorCode::IO, "{}: {}: {}", file.string(), what, std::generic_category().message(errno)); };
        fd = ::open(file.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
        if (fd < 0) {
            return failed("open");
        }
        while (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            if (errno == EWOULDBLOCK) {
                return make_error(ErrorCode::CONFLICT, "{} is open already, here or in another process", file.string());
            }
            if (errno != EINTR) {
                return failed("lock");
            }
        }
        return {};
    }
};

}

struct Shards::Impl {
    using Reply = std::function<void(Expected<Bytes>)>;

    struct Make {
        std::string type;
        std::function<void(Expected<uint64_t>)> then;
    };
    struct Reserve {
        uint64_t n;
        std::function<void(Expected<uint64_t>)> then;
    };
    struct MakeAs {
        std::string type;
        uint64_t actor;
        Bytes first;
        std::function<void(Expected<void>)> then;
    };
    struct Send {
        uint64_t actor;
        Bytes bytes;
        std::function<void(Expected<void>)> then;
        bool in_any_case;
    };
    struct Room {
        uint64_t actor;
        std::function<void(Expected<uint64_t>)> then;
    };
    struct Give {
        std::vector<Given> all;
        std::function<void(Expected<void>)> then;
    };
    struct Took {
        uint64_t number;
        std::function<void(Expected<void>)> then;
        bool of_other{};                        // another server asks, and does so again
    };
    struct Lose {
        uint64_t actor;
        std::string why;
        Bytes bytes;
    };
    // From another shard or carry(), and that it was taken there.
    struct Link {
        uint64_t server;                        // that has the shard `from`; 0: this one
        uint64_t from, number, actor;
        uint64_t before;                        // the one from there to this shard before it, 0: that is here for sure. One that lacks it is not taken: it comes again after it
        Bytes bytes;
        std::string type;
        std::function<void()> taken;
        bool received{};                        // the shard has it, for the next turn
    };
    struct Taken {
        uint64_t by;
        std::vector<uint64_t> numbers;
    };
    struct Ask {
        uint64_t actor;
        Bytes question;
        Reply then;
        bool of_other{};                        // as Took's
    };
    struct Kinds {
        bool followed;
        Reply then;
        bool of_other{};
    };
    struct Look {
        uint64_t actor;
        std::function<void(Body&)> fn;
        std::function<void(Expected<void>)> then;
    };
    struct Inside {
        std::function<void(Shard&)> fn;
        std::function<void(Expected<void>)> then;
        bool followed;
    };
    struct Follow {
        std::string type;
        std::function<void(Expected<void>)> then;
    };
    struct Tell {
        std::function<void(Stats)> then;
    };
    // Of all shards, for whoever asked them: `then` when each has answered, with the last error.
    struct All {
        std::atomic<size_t> left;
        std::function<void(Expected<void>)> then;
        std::mutex lock{};
        Expected<void> st{};
        All(size_t n, std::function<void(Expected<void>)> t): left(n), then(std::move(t)) {}
        void one(Expected<void> r)
        {
            if (!r) {
                const std::lock_guard guard(lock);
                st = std::move(r);
            }
            if (--left == 0) {
                then(std::move(st));
            }
        }
    };
    struct SetServers {
        std::vector<uint64_t> servers;
        std::function<void(Expected<void>)> then;
    };
    // From another server, or this one's own that the last leader may not have done: a note, and what is in it.
    struct Note {
        uint64_t server;
        Bytes bytes;
    };
    struct WantsNumber {
        uint64_t server, id;
    };
    struct Called {
        uint64_t server, caller, number, has;
        Bytes body;
    };
    struct Question {
        uint64_t server, caller, after, id;
        Bytes body;
    };
    using Task = std::variant<Make, Reserve, MakeAs, Send, Room, Give, Took, Lose, Link, Taken, Ask, Kinds, Look, Inside, Follow, Tell, SetServers, Note, WantsNumber, Called, Question>;
    using Looks = std::vector<std::variant<Ask, Kinds, Look, Inside>>;

    // What a give() handed on.
    struct Handed {
        size_t left;
        std::function<void(Expected<void>)> then;
    };

    // What is given here for a shard that another server leads.
    struct Passing {
        struct Waits {
            Task task;
            Clock::time_point till;
        };
        struct Sent {
            uint64_t number;                    // of a call; of a question the last call before it that was not answered then, or 0
            bool question;
            Bytes body;
            Reply then;
            Clock::time_point till;             // then nobody waits for it any more
        };
        std::deque<Waits> waits;
        std::map<uint64_t, Sent> sent;          // in their order, not answered
        std::map<uint64_t, uint64_t> calls;     // of those: the numbers, and where they are in `sent`
        size_t bytes{};
        uint64_t ids{};                         // the last one given
        uint64_t caller{}, last{};              // this server's number in the shard, 0: none; the last call's
        uint64_t asked{};                       // for that number, 0: not
        Clock::time_point heard{};              // the last answer
        uint64_t to{};                          // the leader that they went to
        unsigned ticks{}, pause{FIRST_RESEND};
    };

    // A list of servers that was asked for here.
    struct Asked {
        uint64_t id;
        std::vector<uint64_t> servers;
        std::function<void(Expected<void>)> then;
        uint64_t to{};                          // the leader that it went to, 0: none yet
        unsigned ticks{};
        Clock::time_point heard{};
        std::string waits;                      // what the leader said last
    };
    using Asker = std::pair<uint64_t, uint64_t>;    // the server, and Asked::id
    // One that this server brings about, as the leader.
    struct Wanted {
        std::vector<uint64_t> servers;
        std::set<Asker> askers;
        std::string waits;
        int pause{FIRST_HANDING};               // ticks, till another server is told once more to lead
        Clock::time_point hands_at{};
    };
    // What was said to one that is over. It may be lost, and is said again then.
    struct Over {
        Clock::time_point at;
        Bytes answer;
    };

    // For a turn's end.
    struct Waiting {
        std::function<void(const Error*)> then;
        std::unique_ptr<Task> call{};           // with others: what was asked, which goes to the next leader if the turn never is
    };

    struct Worker;
    struct Node {
        uint64_t index;
        std::unique_ptr<Shard> shard;
        Worker* worker{};
        std::vector<Task> inbox;                // under the worker's lock
        std::vector<replication::Message> heard;        // likewise
        size_t noted{};                         // likewise: bytes of notes in the inbox
        std::atomic<uint64_t> leader{};

        // The thread's own.
        std::vector<Link> links;                // till a turn has them
        std::vector<Waiting> waiting;           // for the turn's end
        Looks looks, asking;                    // likewise, and then done, when it is sure that this server led after they came: `asking` wait for `round`
        std::set<uint64_t> away;                // what went out and is not taken there
        uint64_t let_go{};                      // up to here the shard may forget what went out
        std::map<uint64_t, std::shared_ptr<Handed>> handed;         // by the number of what went out
        std::multimap<uint64_t, Took> took;     // to be told when it is forgotten
        uint64_t gone_out{};                    // up to here it was handed on
        bool hands{true};                       // more may have gone out: what the store had at the open, or handing it on failed
        std::chrono::steady_clock::time_point not_before{};         // after a turn that failed
        uint64_t failed{};
        std::string why;
        // A shard with a log is opened again after a turn that failed. Until it is, `shard` is not there, and nobody knows whether that turn was.
        uint64_t tried{};                       // its entry
        uint64_t last{};                        // that the log was known to have then, 0: no shard was open before
        std::vector<Task> held;                 // that came meanwhile and may not be refused; or while a turn is under way
        uint64_t opened_again{};
        std::string loss;
        // With others.
        uint64_t replaced{};
        bool useless{}, asks{};                 // Shard::useless() was seen, and it asks for a state
        bool is_new{};                          // and it is Shard::NEW
        std::optional<std::chrono::steady_clock::time_point> mended;        // when a state last came for that reason
        bool led{true};                         // this server leads it, as this thread last saw
        bool turning{};                         // `waiting` and `links` are of a turn that is under way
        bool handing{};                         // another server is to lead it now: nothing is given to the shard meanwhile
        uint64_t handed_over{};
        std::optional<Clock::time_point> fit;   // since then the one that should lead could
        // After it was handed over: leading it again before the first one means that the other server did not lead for long. No other try before the second.
        Clock::time_point back_till{}, stay_till{};
        std::chrono::milliseconds stay{};       // the last wait, or 0
        bool stays() const noexcept { return turning || handing; }
        bool leaves{}, left{};                  // this server stops: another one is to lead; it does, or none could
        // What went to another shard, since this server leads: it may be lost, and is sent again if nothing is heard of it.
        struct Sent {
            uint64_t last{};
            std::set<uint64_t> away;            // of Node::away
            unsigned ticks{}, pause{FIRST_RESEND};
            uint64_t up_to{};                   // where the last sending again ended before all that is away; the rest goes when that is taken
        };
        std::map<uint64_t, Sent> sent;
        std::set<uint64_t> early;               // went out under another leader, and are said to be taken before this one hands them on; that stays so
        Shard::Round round{};
        std::set<std::pair<uint64_t, uint64_t>> giving;     // calls of others that are done, and what they handed on is not taken: they are answered then
        std::set<std::pair<uint64_t, uint64_t>> numbering;  // whoever has asked for a number, and is told it after the turn
        uint64_t term{};                        // of the last leader that was heard of while the shard was not open
        Passing passing;
        std::vector<Asked> asked;
        std::optional<Wanted> wanted;
        std::map<Asker, Over> over;
        std::map<std::pair<uint64_t, uint64_t>, circuit::PackWriter> says;      // to a server, to a shard there
        uint64_t carried{};                     // the last one that carry() gave, under the worker's lock
        // Those that wait for the last turn of a server that leads no more.
        std::vector<Waiting> unsure;
        std::chrono::steady_clock::time_point unsure_till{};
        std::chrono::milliseconds pause{};      // before the next open
        std::chrono::steady_clock::time_point broke{};
    };
    struct Worker {
        size_t number;
        std::mutex lock;
        std::condition_variable wakes;
        std::vector<Node*> nodes;
        bool leaves{}, stops{}, keeps{};        // under the lock
        std::thread thread;
    };

    Settings settings;
    Out out;
    FileLock lock;                              // let go after the stores, which are closed when the workers have ended
    std::shared_ptr<store::SharedDevice> device, logs;          // `logs`: none if the shards have no logs
    Maker maker;
    bool fresh{};                               // the device has no stores yet
    bool linked{};                              // to the others
    std::vector<std::unique_ptr<Node>> nodes;
    std::vector<std::unique_ptr<Worker>> workers;
    std::atomic<uint64_t> next{}, carried{};
    // Whose copy the directory is. Of a new one that is written down, before the directory is whole.
    Expected<void> is_ours(const fs::path& file) const
    {
        std::string wanted, there;
        if (const auto& o = settings.others) {
            wanted = std::format("group {}\nserver {}\n", o->group, o->self);
        }
        if (!fresh) {
            if (std::ifstream in(file, std::ios::binary); in) {
                there.assign(std::istreambuf_iterator<char>(in), {});
            }
            if (there != wanted) {
                const auto say = [](std::string s) {
                    std::ranges::replace(s, '\n', ' ');
                    return s.empty() ? std::string("of a directory that no other server has") : std::format("of \"{}\"", s.substr(0, s.size() - 1));
                };
                return make_error(ErrorCode::INVALID_ARGUMENT, "{} are the shards {}, and are opened as those {}", file.parent_path().string(), say(there), say(wanted));
            }
            return {};
        }
        std::error_code ec;
        fs::remove(file, ec);
        if (wanted.empty()) {
            return {};
        }
        const int fd = ::open(file.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
        const bool written = fd >= 0 && ::write(fd, wanted.data(), wanted.size()) == ssize_t(wanted.size()) && ::fsync(fd) == 0;
        const int error = errno;
        if (fd >= 0) {
            ::close(fd);
        }
        return written ? Expected<void>() : make_error(ErrorCode::IO, "{}: {}", file.string(), std::generic_category().message(error));
    }

    // Tasks on their way and nodes that have work: rest() waits for none.
    std::mutex rest_lock;
    std::condition_variable rested;
    std::atomic<int64_t> work{};
    bool gone{};                                // under rest_lock: the threads have ended, whatever `work` says
    int64_t leaving{};                          // under rest_lock: nodes that are led here while this server stops
    std::mutex stop_lock;
    std::vector<std::string> stop_errors;       // under rest_lock

    void more_work(int64_t n)
    {
        if (n && work.fetch_add(n) + n == 0) {
            const std::lock_guard guard(rest_lock);     // not between a waiter's look and its sleep
            rested.notify_all();
        }
    }

    // From another server.
    void noted(uint64_t from, uint64_t shard, Bytes bytes)
    {
        if (shard >= nodes.size()) {
            return;
        }
        Node& n = *nodes[size_t(shard)];
        more_work(1);
        {
            const std::lock_guard guard(n.worker->lock);
            if (!n.worker->stops && n.noted <= MOST_NOTED) {
                n.noted += bytes.size();
                n.inbox.push_back(Note{from, std::move(bytes)});
                n.worker->wakes.notify_one();
                return;
            }
        }
        more_work(-1);
    }

    static void refuse(Task& t, const std::function<std::unexpected<Error>()>& why = closed)
    {
        std::visit([&](auto& x) {
            using T = std::remove_cvref_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Tell>) {
                x.then({});
            }
            else if constexpr (requires { x.then(why()); }) {
                if (x.then) {
                    x.then(why());
                }
            }
        }, t);
    }

    // False: it is refused, since the shards are closed.
    void post(uint64_t shard, Task t)
    {
        Node& n = *nodes[size_t(shard)];
        more_work(1);
        {
            const std::lock_guard guard(n.worker->lock);
            if (!n.worker->stops) {
                n.inbox.push_back(std::move(t));
                n.worker->wakes.notify_one();
                return;
            }
        }
        refuse(t);
        more_work(-1);
    }

    void hear(uint64_t shard, replication::Message m)
    {
        if (shard >= nodes.size()) {
            return;
        }
        Node& n = *nodes[size_t(shard)];
        const std::lock_guard guard(n.worker->lock);
        if (!n.worker->stops && n.heard.size() < MOST_HEARD) {
            n.heard.push_back(std::move(m));
            n.worker->wakes.notify_one();
        }
    }

    int64_t now() const
    {
        return settings.clock ? settings.clock()
                              : std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    // ---- In a worker's thread

    // In any thread: whether a call may have so many bytes. Its entry goes to the other servers at once, or not at all.
    Expected<void> has_room_for(size_t bytes) const
    {
        if (settings.others && bytes > settings.others->largest) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "a message of {} bytes: shards with copies on other servers take no more than {} at once", bytes, settings.others->largest);
        }
        return {};
    }

    // What is said when the turn has ended.
    static void wait_for(Node& n, std::function<void(Expected<uint64_t>)> then, uint64_t value)
    {
        n.waiting.push_back({[then = std::move(then), value](const Error* e) {
            then(e ? Expected<uint64_t>(make_error(error_code(*e), "{}", e->message())) : Expected<uint64_t>(value));
        }});
    }
    static void wait_for(Node& n, std::function<void(Expected<void>)> then, Expected<void> st)
    {
        if (!st) {
            then(std::move(st));
            return;
        }
        n.waiting.push_back({[then = std::move(then)](const Error* e) {
            then(e ? Expected<void>(make_error(error_code(*e), "{}", e->message())) : Expected<void>());
        }});
    }

    // The links' messages, in their order.
    static Expected<void> receive(Node& n)
    {
        for (Link& l: n.links) {
            if (!l.received) {
                LOGOS_TRY_VOID(n.shard->receive(l.from, l.number, l.actor, l.bytes, l.type));
                l.received = true;
            }
        }
        return {};
    }

    void take(Node& n, Task& t)
    {
        std::visit([&](auto& x) {
            using T = std::remove_cvref_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Make>) {
                auto actor = n.shard->make(x.type);
                if (!actor) {
                    x.then(std::unexpected(std::move(actor.error())));
                    return;
                }
                wait_for(n, std::move(x.then), *actor);
            }
            else if constexpr (std::is_same_v<T, Reserve>) {
                const uint64_t first = n.shard->reserve(x.n);
                wait_for(n, std::move(x.then), first);
            }
            else if constexpr (std::is_same_v<T, MakeAs>) {
                wait_for(n, std::move(x.then), make_as(n, x.type, x.actor, std::move(x.first)));
            }
            else if constexpr (std::is_same_v<T, Send>) {
                wait_for(n, std::move(x.then), n.shard->send(x.actor, std::move(x.bytes), x.in_any_case));
            }
            else if constexpr (std::is_same_v<T, Room>) {
                x.then(n.shard->room(x.actor));
            }
            else if constexpr (std::is_same_v<T, Give>) {
                std::vector<uint64_t> handed;
                if (auto st = give(n, x.all, handed); !st) {
                    x.then(std::move(st));
                }
                else {
                    n.waiting.push_back({[&n, handed = std::move(handed), then = std::move(x.then)](const Error* e) {
                        if (e) {
                            then(once_more(*e));
                        }
                        else {
                            when_handed(n, handed, then);
                        }
                    }});
                }
            }
            else if constexpr (std::is_same_v<T, Took>) {
                if (settings.others && x.number > std::max(n.gone_out, n.shard->let_go())) {
                    n.early.insert(x.number);
                }
                n.away.erase(x.number);
                let_go(n);
                if (x.then) {
                    n.took.emplace(x.number, std::move(x));
                }
            }
            else if constexpr (std::is_same_v<T, Lose>) {
                n.shard->lose(x.actor, now(), x.why, x.bytes);
                n.waiting.push_back({[](const Error*) {}});
            }
            else if constexpr (std::is_same_v<T, Link>) {
                if (settings.others && x.before > n.shard->received(x.from)) {
                    return;
                }
                n.links.push_back(std::move(x));
                (void)receive(n);               // what comes after it finds it there; an error comes again in the turn
            }
            else if constexpr (std::is_same_v<T, Taken>) {
                const auto sent = n.sent.find(x.by);
                for (const uint64_t i: x.numbers) {
                    n.away.erase(i);
                    if (sent != n.sent.end() && sent->second.away.erase(i)) {
                        sent->second.ticks = 0;
                        sent->second.pause = FIRST_RESEND;
                    }
                    if (const auto it = n.handed.find(i); it != n.handed.end()) {
                        if (--it->second->left == 0) {
                            it->second->then({});
                        }
                        n.handed.erase(it);
                    }
                }
                if (sent != n.sent.end() && sent->second.up_to && !sent->second.away.empty() && *sent->second.away.begin() > sent->second.up_to) {
                    send_again(n, sent->second);
                }
                let_go(n);
            }
            else if constexpr (std::is_same_v<T, Look> || std::is_same_v<T, Ask>) {
                (void)n.shard->bring(x.actor);  // an error comes again with the look
                n.looks.push_back(std::move(x));
            }
            else if constexpr (std::is_same_v<T, Inside> || std::is_same_v<T, Kinds>) {
                n.looks.push_back(std::move(x));
            }
            else if constexpr (std::is_same_v<T, Follow>) {
                n.shard->follow(x.type);
                wait_for(n, std::move(x.then), Expected<void>());
            }
            else if constexpr (std::is_same_v<T, Tell>) {
                x.then({n.shard->stats(), n.failed, n.why, n.opened_again, n.replaced, n.handed_over, n.shard->useless(), n.loss,
                        n.shard->voters(), n.shard->learners(), n.shard->out(), n.wanted ? n.wanted->waits : std::string()});
            }
            else if constexpr (std::is_same_v<T, WantsNumber>) {
                give_number(n, x);
            }
            else if constexpr (std::is_same_v<T, Called>) {
                do_called(n, x);
            }
            else if constexpr (std::is_same_v<T, Question>) {
                take_question(n, x);
            }
            else {
                static_assert(std::is_same_v<T, Note> || std::is_same_v<T, SetServers>);    // deal() has them
            }
        }, t);
    }
    // Calls come one after another, also those that wait for the turn that is under way. With others also those that wait for a pause: what is taken has its
    // turn at once, so that a shard which is lost has nothing but that turn.
    void deal(Node& n, Task& t)
    {
        if (const Note* const note = std::get_if<Note>(&t)) {
            read_note(n, *note);
        }
        else if (auto* const x = std::get_if<SetServers>(&t)) {
            n.asked.push_back({++n.passing.ids, std::move(x->servers), std::move(x->then), 0, 0, Clock::now(), {}});
        }
        else if (settings.others && (!n.shard || !n.led)) {
            elsewhere(n, t);
        }
        else if (n.stays() || is_full(n) || (settings.others && std::chrono::steady_clock::now() < n.not_before)) {
            n.held.push_back(std::move(t));
        }
        else if (settings.others && is_call(t)) {
            auto again = std::make_unique<Task>(t);
            const size_t before = n.waiting.size();
            take(n, t);
            if (n.waiting.size() > before) {
                n.waiting.back().call = std::move(again);
            }
        }
        else {
            take(n, t);
        }
    }
    // Without its shard. What others count on waits for it, the rest is refused.
    static void take_not(Node& n, Task& t)
    {
        std::visit([&](auto& x) {
            using T = std::remove_cvref_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Tell>) {
                x.then({{}, n.failed, n.why, n.opened_again, n.replaced, n.handed_over, {}, n.loss});
            }
            else if constexpr (std::is_same_v<T, Link> || std::is_same_v<T, Taken> || std::is_same_v<T, Took> || std::is_same_v<T, Lose> || std::is_same_v<T, Follow>) {
                n.held.push_back(std::move(x));
            }
            else {
                refuse(t, [&] { return make_error(ErrorCode::CONFLICT, "the shard {} is not open: {}", n.index, n.why); });
            }
        }, t);
    }

    static void let_go(Node& n)
    {
        n.let_go = n.away.empty() ? n.gone_out : *n.away.begin() - 1;
        n.shard->taken(n.let_go);
    }

    static Expected<void> make_as(Node& n, std::string_view type, uint64_t actor, Bytes first)
    {
        LOGOS_TRY_VOID(n.shard->make(type, actor));
        return n.shard->send(actor, std::move(first));
    }
    // In one turn, whose commit has all of it. `out`: the numbers of what goes to other shards.
    static Expected<void> give(Node& n, std::vector<Given>& all, std::vector<uint64_t>& out)
    {
        std::vector<uint64_t> made;
        auto st = [&]() -> Expected<void> {
            for (const Given& x: all) {
                if (shard_of(x.actor) != n.index) {
                    continue;
                }
                if (!x.type.empty()) {
                    LOGOS_TRY_VOID(n.shard->make(x.type, x.actor));
                    made.push_back(x.actor);
                }
                else {
                    LOGOS_TRY(const uint64_t room, n.shard->room(x.actor));
                    if (!room) {
                        return make_error(ErrorCode::OUT_OF_SPACE, "too many messages wait for the actor {}, and no more are taken", x.actor);
                    }
                }
            }
            return {};
        }();
        if (!st) {
            for (const uint64_t a: made) {
                (void)n.shard->unmake(a);
            }
            return st;
        }
        for (Given& x: all) {
            if (shard_of(x.actor) != n.index) {
                out.push_back(n.shard->forward(x.actor, std::move(x.message), x.type));
            }
            else if (auto sent = n.shard->send(x.actor, std::move(x.message), true); !sent) {      // it was there just now
                st = std::move(sent);
            }
        }
        return st;
    }
    // After the turn: `then`, when the others have all that.
    static void when_handed(Node& n, const std::vector<uint64_t>& out, std::function<void(Expected<void>)> then)
    {
        if (out.empty() || !n.led) {            // not led: it is there, and another server hands it on
            then({});
            return;
        }
        const auto h = std::make_shared<Handed>(out.size(), std::move(then));
        for (const uint64_t i: out) {
            n.handed.emplace(i, h);
        }
    }

    // After the turn, if there was something for one: they see what came before them. With others not before it is sure that this server led after they
    // came: `sure`, a lease, or a question to them.
    void look(Node& n, bool sure)
    {
        if (!settings.others || sure || n.shard->leads_surely()) {
            look_all(n, std::exchange(n.asking, {}));
            look_all(n, std::exchange(n.looks, {}));
            return;
        }
        if (!n.asking.empty() && n.shard->is_there(n.round)) {
            look_all(n, std::exchange(n.asking, {}));
        }
        if (!n.asking.empty() || n.looks.empty()) {
            return;
        }
        auto round = n.shard->ask_round();
        n.round = round ? *round : Shard::Round{~uint64_t{0}, 0};       // the second one: the lead is lost or the shard broke, and went() will say so
        n.asking = std::exchange(n.looks, {});
        if (n.shard->is_there(n.round)) {
            look_all(n, std::exchange(n.asking, {}));
        }
    }
    static void look_all(Node& n, Looks all)
    {
        for (auto& l: all) {
            std::visit([&](auto& x) {
                using T = std::remove_cvref_t<decltype(x)>;
                if constexpr (std::is_same_v<T, Look>) {
                    x.then(n.shard->look(x.actor, x.fn));
                }
                else if constexpr (std::is_same_v<T, Ask>) {
                    Expected<Bytes> a{};
                    const auto st = n.shard->look(x.actor, [&](Body& b) { a = b.answer(x.question); });
                    x.then(st ? std::move(a) : Expected<Bytes>(once_more(st.error())));
                }
                else if (x.followed && n.shard->following()) {
                    n.looks.push_back(std::move(x));
                }
                else if constexpr (std::is_same_v<T, Kinds>) {
                    x.then(notes::types({n.shard->types(), n.shard->told()}));
                }
                else {
                    x.fn(*n.shard);
                    n.hands = true;             // a turn puts out those that it loaded
                    x.then({});
                }
            }, l);
        }
    }

    // The next turn's entry has all that it takes. It may be what makes no turn by itself.
    bool is_full(const Node& n) const { return settings.others && n.shard->next_bytes() >= settings.others->turn_bytes; }
    bool wants_turn(const Node& n) const
    {
        return !n.led || n.stays() ? false : n.hands || is_full(n) || !n.links.empty() || !n.waiting.empty() || n.shard->busy() || (!n.took.empty() && n.took.begin()->first <= n.let_go);
    }
    // A look that waits for actors to follow has turns to wait for.
    bool has_work(const Node& n) const
    {
        return !n.shard || !n.asked.empty() || !n.looks.empty() || !n.asking.empty() || n.stays() || !n.held.empty() || wants_turn(n) || !n.passing.waits.empty()
            || std::ranges::any_of(n.passing.sent, [](const auto& x) { return x.second.till > Clock::time_point::min(); });
    }

    static void failed(Node& n, const Error& e)
    {
        n.failed++;
        n.why = std::string(e.message());
        n.not_before = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    }

    void turn(Node& n, int64_t at)
    {
        const uint64_t forgotten = n.let_go;    // if this turn is good
        auto st = receive(n);
        if (st) {
            if (auto r = n.shard->turn(at); !r) {
                st = std::unexpected(std::move(r.error()));
            }
        }
        if (!st && !n.shard->broken().empty() && settings.others) {
            broke(n, st.error());
            return;
        }
        if (!st && !n.shard->broken().empty()) {
            mend(n, st.error());
            return;
        }
        if (st && n.shard->under_way()) {       // went() ends it
            n.turning = true;
            return;
        }
        ended(n, std::move(st), forgotten);
    }

    void mend(Node& n, const Error& e)
    {
        n.why = std::string(e.message());
        n.failed++;
        n.tried = n.shard->tried();
        n.last = n.shard->last();
        if (!n.shard->logged()) {               // that turn has not been, however long it takes till the shard is open
            tell_all(std::exchange(n.waiting, {}), &e);
        }
        for (Link& l: n.links) {
            l.received = false;
        }
        n.shard.reset();
        open_again(n);
    }

    // The turn that failed may be in the log. Whoever waits for it is told when that is known.
    void open_again(Node& n)
    {
        auto s = open_shard(n, false);
        if (!s) {
            failed(n, s.error());
            if (settings.others) {
                wait_longer(n);
                n.not_before = std::chrono::steady_clock::now() + n.pause;
            }
            return;
        }
        n.shard = std::move(*s);
        n.useless = false;
        n.opened_again++;
        if (settings.others) {
            return;                             // nobody waits for it here
        }
        const bool there = n.shard->has(n.tried);
        let_go(n);                              // it does not know what was taken, unless that turn said so
        ended(n, there ? Expected<void>() : make_error(ErrorCode::IO, "{}", n.why), 0);
    }
    Expected<std::unique_ptr<Shard>> open_shard(Node& n, bool fresh)
    {
        Shard::Settings of = settings.shard;
        of.index = n.index;
        of.shards = nodes.size();
        of.log = bool(logs);
        if (const auto& o = settings.others) {
            of.others = Shard::Others{o->self, o->servers, o->joins, [links = o->links, shard = n.index](replication::Message m) { links->send(shard, std::move(m)); }, o->keep, o->keep_bytes};
            of.others->tick = o->tick;
        }
        const auto part = [&](store::SharedDevice& in) { return fresh ? in.make_part(n.index, FIRST_SIZE) : Expected<store::BlockDevicePtr>(in.part(n.index)); };
        LOGOS_TRY(auto data, part(*device));
        store::BlockDevicePtr log;
        if (logs) {
            LOGOS_TRY(log, part(*logs));
        }
        LOGOS_TRY(auto shard, Shard::open(std::move(data), fresh, of, maker, std::move(log)));
        // A log that has what it had when its shard broke has lost nothing that anybody was told of.
        if (!shard->loss().empty() && !(n.last && shard->has(n.last))) {
            n.loss = shard->loss();
        }
        return shard;
    }

    void ended(Node& n, Expected<void> st, uint64_t forgotten)
    {
        n.turning = false;
        tell_all(std::exchange(n.waiting, {}), st ? nullptr : &st.error());
        if (!st) {
            // The links' messages are still here, and nobody was told that they were taken. They are the first of the next turn.
            for (Link& l: n.links) {
                l.received = false;
            }
            (void)receive(n);
            failed(n, st.error());
            return;
        }
        while (!n.took.empty() && n.took.begin()->first <= forgotten) {
            const auto t = std::move(n.took.begin()->second);
            n.took.erase(n.took.begin());
            t.then({});
        }
        std::map<std::pair<uint64_t, uint64_t>, std::vector<uint64_t>> took;
        for (const Link& l: std::exchange(n.links, {})) {
            if (l.from == CARRIER) {
                l.taken();
            }
            else {
                took[{l.server, l.from}].push_back(l.number);
            }
        }
        for (auto& [from, numbers]: took) {
            if (from.first) {
                auto& w = say(n, from.first, from.second, Say::TAKEN);
                w.number(n.index);
                w.number(numbers.size());
                for (const uint64_t i: numbers) {
                    w.number(i);
                }
            }
            else {
                post(from.second, Taken{n.index, std::move(numbers)});
            }
        }
        const auto handed = n.shard->outgoing(n.gone_out, [&](const Shard::Out& o) {
            if (o.to == OUTSIDE) {
                if (!n.early.contains(o.number) && !out(n.index, o)) {
                    n.away.insert(o.number);
                }
            }
            else {
                n.away.insert(o.number);
                uint64_t before = 0;
                if (settings.others) {
                    auto& to = n.sent[shard_of(o.to)];
                    before = std::exchange(to.last, o.number);
                    to.away.insert(o.number);
                }
                pass_on(n, o, before);
            }
            n.gone_out = o.number;
            return true;
        });
        n.gone_out = std::max(n.gone_out, n.shard->let_go());       // after an open, or on a new leader, those are not seen here
        n.early.erase(n.early.begin(), n.early.upper_bound(n.gone_out));
        n.hands = !handed;
        if (!handed) {                          // the next turn goes on with it
            failed(n, handed.error());
        }
        let_go(n);
    }

    void pass_on(Node& n, const Shard::Out& o, uint64_t before)
    {
        const uint64_t shard = shard_of(o.to), leads = settings.others ? nodes[size_t(shard)]->leader.load() : 0;
        if (settings.others && leads != settings.others->self) {
            if (leads) {                        // else it is lost, and goes again
                auto& w = say(n, leads, shard, Say::LINK);
                for (const uint64_t v: {n.index, o.number, o.to, before}) {
                    w.number(v);
                }
                w.text(o.type);
                notes::put(w, o.bytes);
            }
            return;
        }
        post(shard, Link{0, n.index, o.number, o.to, before, Bytes(o.bytes.begin(), o.bytes.end()), std::string(o.type), {}});
    }
    // From the first one on that is not taken there: whatever was before it is.
    void send_again(Node& n, Node::Sent& to)
    {
        to.ticks = 0;
        to.up_to = 0;
        uint64_t before = 0;
        size_t left = std::min(to.away.size(), MOST_RESENT);
        const bool all = left == to.away.size();
        (void)n.shard->outgoing(*to.away.begin() - 1, [&](const Shard::Out& o) {        // what cannot be read now is tried again
            if (to.away.contains(o.number)) {
                pass_on(n, o, std::exchange(before, o.number));
                left--;
            }
            return left > 0;
        });
        if (!all) {
            to.up_to = before;
        }
    }
    void send_again(Node& n)
    {
        for (auto& [shard, to]: n.sent) {
            if (!to.away.empty() && ++to.ticks >= to.pause) {
                to.pause = std::min(to.pause * 2, LONGEST_RESEND);
                send_again(n, to);
            }
        }
    }

    void run(Worker& w)
    {
        std::vector<Task> tasks;
        std::vector<replication::Message> heard;
        auto tick = Clock::now();
        while (true) {
            // The nearest thing to do.
            std::optional<Clock::time_point> until;
            const auto wait_till = [&](Clock::time_point t) { until = until ? std::min(*until, t) : t; };
            const int64_t at = now();
            if (settings.others) {
                wait_till(tick);
            }
            for (Node* const n: w.nodes) {
                if (n->shard ? n->led && !n->stays() && ((!n->looks.empty() && n->asking.empty()) || !n->held.empty() || wants_turn(*n)) : true) {
                    wait_till(n->not_before);
                }
                if (const auto t = n->shard && n->led && !n->stays() ? n->shard->wake() : std::nullopt) {
                    wait_till(std::max(n->not_before, Clock::now() + std::chrono::milliseconds(settings.clock ? 1 : std::clamp<int64_t>(*t - at, 0, 60'000))));
                }
            }
            bool leaves, stops, keeps;
            {
                std::unique_lock guard(w.lock);
                const auto ready = [&] { return w.stops || std::ranges::any_of(w.nodes, [](const Node* n) { return !n->inbox.empty() || !n->heard.empty(); }); };
                if (until) {
                    w.wakes.wait_until(guard, *until, ready);
                }
                else {
                    w.wakes.wait(guard, ready);
                }
                leaves = w.leaves;
                stops = w.stops;
                keeps = w.keeps;
            }
            // A thread that was held up has one tick, and not all that it missed: the others may have been silent for no longer than it was.
            const bool ticks = settings.others && Clock::now() >= tick;
            if (ticks) {
                tick = Clock::now() + settings.others->tick;
            }
            for (Node* const n: w.nodes) {
                {
                    const std::lock_guard guard(w.lock);
                    tasks.swap(n->inbox);
                    heard.swap(n->heard);
                    n->noted = 0;
                }
                const bool had = has_work(*n);
                for (const replication::Message& m: heard) {
                    if (n->shard && !(stops && !keeps)) {
                        went(*n, n->shard->hear(m));
                    }
                    else if (m.kind == replication::Message::Kind::ENTRIES && m.term >= n->term) {      // its calls go there meanwhile
                        n->term = m.term;
                        n->leader = m.from;
                    }
                }
                heard.clear();
                if (ticks && n->shard && !(stops && !keeps)) {
                    went(*n, n->shard->tick());
                    if (n->shard && n->led && !n->turning) {
                        send_again(*n);
                    }
                }
                if (settings.others && !stops) {
                    lead_goes(*n, ticks, leaves);
                    if (n->wanted) {
                        change_servers(*n);
                    }
                }
                if (!n->shard && !(stops && !keeps) && Clock::now() >= n->not_before) {
                    open_again(*n);
                }
                if (n->shard || settings.others) {
                    for (Task& t: std::exchange(n->held, {})) {
                        deal(*n, t);
                    }
                }
                for (Task& t: tasks) {
                    if (stops && !keeps) {
                        refuse(t);
                    }
                    else if (!n->shard && !settings.others) {
                        take_not(*n, t);
                    }
                    else {
                        deal(*n, t);
                    }
                }
                if (n->shard && n->led && !n->stays() && !(stops && !keeps) && Clock::now() >= n->not_before) {
                    const int64_t time = now();
                    const auto wake = n->shard->wake();
                    if (wants_turn(*n) || (wake && *wake <= time)) {
                        turn(*n, time);
                    }
                    if (n->shard && !n->turning) {
                        look(*n, false);
                        if (!settings.others && !n->shard->broken().empty()) {
                            const std::string why = n->shard->broken();
                            mend(*n, Error(std::move(make_error(ErrorCode::IO, "{}", why).error())));
                        }
                    }
                }
                if (settings.others && !(stops && !keeps)) {
                    if (ticks) {
                        tick_passing(*n);
                    }
                    ask_leader(*n, ticks);
                    pass_all(*n);
                    say_all(*n);
                }
                // What a node has to do counts once, whatever it is.
                more_work(int64_t(has_work(*n)) - int64_t(had) - int64_t(tasks.size()));
                tasks.clear();
            }
            if (settings.heaps >= 0) {
                memory::drain_remote_frees();
            }
            if (stops) {
                break;
            }
        }
        end(w);
    }

    // A store is its thread's, from the open to the close.
    Expected<void> begin(Worker& w)
    {
        for (Node* const n: w.nodes) {
            LOGOS_TRY(n->shard, open_shard(*n, fresh));
            n->led = n->shard->leads();
            if (settings.others) {
                know_leader(*n);
            }
            // Those of the process before this one may still be answered.
            std::random_device chance;
            n->passing.ids = uint64_t{chance()} << 31 | chance();
            const uint64_t had = n->shard->received(CARRIER);
            for (uint64_t was = carried; was < had && !carried.compare_exchange_weak(was, had);) {}
            more_work(has_work(*n));
        }
        return {};
    }
    void end(Worker& w)
    {
        std::vector<Task> tasks;
        for (Node* const n: w.nodes) {
            const auto e = Error(std::move(closed().error()));
            tell_all(std::exchange(n->waiting, {}), &e);
            tell_all(std::exchange(n->unsure, {}), &e);
            {
                const std::lock_guard guard(w.lock);
                tasks.swap(n->inbox);
            }
            for (auto* const l: {&n->held, &tasks}) {
                for (Task& t: *l) {
                    refuse(t);
                }
                l->clear();
            }
            for (auto* const all: {&n->looks, &n->asking}) {
                for (auto& l: std::exchange(*all, {})) {
                    std::visit([](auto& x) { x.then(closed()); }, l);
                }
            }
            for (auto& w: std::exchange(n->passing.waits, {})) {
                refuse(w.task);
            }
            for (auto& a: std::exchange(n->asked, {})) {
                a.then(closed());
            }
            for (auto& [id, sent]: std::exchange(n->passing.sent, {})) {
                if (sent.then) {
                    sent.then(closed());
                }
            }
            for (const auto& [number, h]: std::exchange(n->handed, {})) {
                if (h->left > 0) {              // it is written, and will be handed on
                    h->left = 0;
                    h->then({});
                }
            }
            for (const auto& [number, t]: std::exchange(n->took, {})) {
                t.then(closed());
            }
            if (w.keeps && n->shard) {
                if (auto st = n->shard->keep(); !st && error_code(st.error()) != ErrorCode::CONFLICT) {     // that: something came after its last turn
                    const std::lock_guard guard(rest_lock);
                    stop_errors.push_back(std::format("shard {}: {}", n->index, st.error().message()));
                }
            }
            n->shard.reset();
        }
    }

    // The shards that are led here go to other servers.
    void leave()
    {
        {
            const std::lock_guard guard(rest_lock);
            if (gone) {
                return;
            }
            leaving = int64_t(nodes.size());
        }
        for (const auto& w: workers) {
            const std::lock_guard guard(w->lock);
            w->leaves = true;                   // it looks with its next tick
        }
        std::unique_lock guard(rest_lock);
        rested.wait_for(guard, LEAVING, [&] { return leaving == 0; });
    }
    void stop(bool keeps)
    {
        const std::lock_guard one(stop_lock);
        if (linked && keeps) {
            leave();
        }
        if (linked) {
            settings.others->links->stop();
        }
        for (const auto& w: workers) {
            const std::lock_guard guard(w->lock);
            w->stops = true;
            w->keeps = keeps;
            w->wakes.notify_all();
        }
        for (const auto& w: workers) {
            if (w->thread.joinable()) {
                w->thread.join();
            }
        }
        const std::lock_guard guard(rest_lock);
        gone = true;
        rested.notify_all();
    }
    ~Impl() noexcept { stop(false); }

    // ---- With others (docs/shard-copies-design.md, SC-b)

    std::string not_led(const Node& n) const
    {
        const uint64_t l = n.leader;
        if (is_out(n)) {
            return std::format("the server {} is not one of those that have the shard {} any more", settings.others->self, n.index);
        }
        return l ? std::format("the shard {} is led by the server {}", n.index, l) : std::format("the shard {} has no leader that this server knows of", n.index);
    }
    // It was removed, and hears of no leader: nobody will ever pass on what is given here.
    static bool is_out(const Node& n) { return n.shard && !n.leader && n.shard->out(); }
    // For the shard's leader, which is another server, or nobody that this one knows of.
    void elsewhere(Node& n, Task& t)
    {
        std::visit([&](auto& x) {
            using T = std::remove_cvref_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Tell>) {
                if (n.shard) {
                    take(n, t);
                }
                else {
                    take_not(n, t);
                }
            }
            else if constexpr (std::is_same_v<T, Look> || std::is_same_v<T, Inside>) {
                refuse(t, [&] { return make_error(ErrorCode::REFUSED, "{}", not_led(n)); });
            }
            else if constexpr (std::is_same_v<T, Called> || std::is_same_v<T, Question> || std::is_same_v<T, WantsNumber>) {
                // One that is elected will lead soon. Else whoever sent it asks again, and may know better then.
                if (n.shard && n.shard->leader() == settings.others->self) {
                    n.held.push_back(std::move(t));
                }
            }
            else if constexpr (!std::is_same_v<T, Link> && !std::is_same_v<T, Taken>) {        // those stay where they come from
                const auto till = waits_till(x);
                n.passing.waits.push_back({std::move(t), till});
            }
        }, t);
    }
    Clock::time_point waits_till(const auto& x) const
    {
        if constexpr (requires { bool(x.then); }) {
            if (x.then) {
                return Clock::now() + settings.others->unknown;
            }
        }
        return Clock::time_point::max();        // nobody waits, and it is not to be lost
    }

    static std::unexpected<Error> once_more(const Error& e) { return make_error(error_code(e), "{}", e.message()); }
    static void tell_all(std::vector<Waiting> all, const Error* e)
    {
        for (const Waiting& w: all) {
            w.then(e);
        }
    }
    // What this server had to do as the leader is another one's now. `known`: it can say yet what becomes of its last turn.
    void lost(Node& n, bool known)
    {
        const Error refused(std::move(make_error(ErrorCode::REFUSED, "{}", not_led(n)).error()));
        // A turn that failed may be with the others: they get it before it is written here.
        const Error unknown(std::move(make_error(ErrorCode::CLOSED, "the shard {} was lost to another server, and it is not known whether this was done", n.index).error()));
        n.led = n.turning = false;
        if (std::exchange(n.handing, false)) {
            n.back_till = Clock::now() + std::max(n.stay, FIRST_STAY * settings.others->settled);
        }
        n.fit.reset();
        n.wanted.reset();                       // whoever asked for it asks the next leader
        auto waiting = std::exchange(n.waiting, {});
        if (known) {
            n.unsure = std::move(waiting);
            n.unsure_till = std::chrono::steady_clock::now() + settings.others->unknown;
        }
        else {
            tell_all(std::move(waiting), &unknown);
        }
        if (!known) {
            tell_all(std::exchange(n.unsure, {}), &unknown);
        }
        n.links.clear();                        // their shards have them
        for (auto* const all: {&n.asking, &n.looks}) {
            for (auto& l: std::exchange(*all, {})) {
                std::visit([&](auto& x) {
                    if constexpr (requires { x.of_other; }) {
                        if (!x.of_other) {
                            Task t(std::move(x));
                            elsewhere(n, t);
                        }
                    }
                    else {
                        x.then(once_more(refused));
                    }
                }, l);
            }
        }
        for (const auto& [number, h]: std::exchange(n.handed, {})) {
            if (h->left > 0) {                  // it is there, and will be handed on
                h->left = 0;
                h->then({});
            }
        }
        for (auto& [number, took]: std::exchange(n.took, {})) {
            if (!took.of_other) {
                Task t(std::move(took));
                elsewhere(n, t);
            }
        }
        n.numbering.clear();
        n.away.clear();
        n.sent.clear();
        n.gone_out = n.let_go = 0;              // the next leader hands on once more what was not taken
        n.hands = true;
    }
    void settle(Node& n)
    {
        if (n.unsure.empty()) {
            return;
        }
        const auto fate = n.shard->fate();
        if (fate == Shard::Fate::THERE) {
            tell_all(std::exchange(n.unsure, {}), nullptr);
        }
        else if (fate == Shard::Fate::GONE) {
            // They are older than all that waits. What another server asked comes again from there.
            for (Waiting& w: std::exchange(n.unsure, {}) | std::views::reverse) {
                if (w.call) {
                    const auto till = std::visit([&](const auto& x) { return waits_till(x); }, *w.call);
                    n.passing.waits.push_front({std::move(*w.call), till});
                }
            }
        }
        else if (std::chrono::steady_clock::now() >= n.unsure_till) {
            const Error e(std::move(make_error(ErrorCode::CLOSED, "the shard {} lost the other servers, and it is not known whether this was done", n.index).error()));
            tell_all(std::exchange(n.unsure, {}), &e);
        }
    }
    void went(Node& n, Expected<Shard::Went> w)
    {
        if (!w) {
            broke(n, w.error());
            return;
        }
        if (w->replaced) {
            n.replaced++;
            if (n.useless && !n.is_new) {
                n.mended = std::chrono::steady_clock::now();
            }
            lost(n, false);
            n.shard.reset();
            open_again(n);
            return;
        }
        know_leader(n);
        if (w->lost) {
            lost(n, true);
        }
        settle(n);
        if (!n.shard->useless().empty()) {
            useless(n);
            return;
        }
        if (w->turned) {
            ended(n, {}, n.let_go);             // as at its begin: what would change it was held
            look(n, true);
        }
        if (n.handing && !n.shard->hands_to()) {
            n.handing = false;
            stay_longer(n);
        }
        if (!std::exchange(n.led, n.shard->leads()) && n.led) {
            if (Clock::now() < n.back_till) {
                stay_longer(n);
            }
            else {
                n.stay = {};
            }
            take_back(n);
        }
    }
    static constexpr int FIRST_STAY = 10;       // times Others::settled
    void stay_longer(Node& n) const
    {
        n.stay = std::min(std::max(n.stay * 2, FIRST_STAY * settings.others->settled), LONGEST_STAY);
        n.stay_till = Clock::now() + n.stay;
    }
    // The one that should lead, by the shard's number.
    uint64_t preferred(const Node& n) const
    {
        const auto voters = n.shard->voters();
        return voters[n.index % voters.size()];
    }
    // The lead goes to another server, if it is time for that. Before anything is given to the shard for its next turn, which would be gone.
    void lead_goes(Node& n, bool ticks, bool leaves)
    {
        const bool leads = n.shard && n.led;
        if (leaves && !std::exchange(n.leaves, true) && !leads) {
            gone_from(n);
        }
        if (!leads) {
            if (n.leaves && n.leader) {         // the others know it when this server does
                gone_from(n);
            }
            return;
        }
        if (ticks && settings.others->settled.count()) {
            if (!n.shard->lacks(preferred(n), true)) {
                n.fit.reset();
            }
            else if (!n.fit) {
                n.fit = Clock::now();
            }
        }
        uint64_t to = 0;
        if (n.leaves) {
            to = successor(n, true);
            if (!to) {
                to = successor(n, false);
            }
            if (!to) {
                gone_from(n);
            }
        }
        else if (!n.wanted && n.fit && Clock::now() - *n.fit >= settings.others->settled && Clock::now() >= n.stay_till) {
            to = preferred(n);
        }
        if (to && n.shard->hand_over(to)) {     // not while a turn is under way
            n.handing = true;
            n.handed_over++;
        }
    }
    void gone_from(Node& n)
    {
        if (!std::exchange(n.left, true)) {
            const std::lock_guard guard(rest_lock);
            leaving--;
            rested.notify_all();
        }
    }
    // `wanted`: of those that are to stay, if the shard is given other servers.
    uint64_t successor(Node& n, bool wanted) const
    {
        uint64_t best = 0, least = ~uint64_t{};
        for (const uint64_t id: n.shard->voters()) {
            const auto lacks = wanted && n.wanted && !std::ranges::contains(n.wanted->servers, id) ? std::nullopt : n.shard->lacks(id, false);
            if (lacks && *lacks < least) {
                best = id;
                least = *lacks;
            }
        }
        return best;
    }

    // ---- Other servers for a shard (docs/shard-copies-design.md, "SC-e in detail")

    static bool among(const std::vector<uint64_t>& all, uint64_t id) { return std::ranges::contains(all, id); }
    // Where it was asked for: the leader is told of it again and again, till it says that it is over, or nobody has said anything for long.
    void ask_leader(Node& n, bool ticks)
    {
        const uint64_t self = settings.others->self, leader = n.leader;
        std::vector<uint64_t> ids;
        for (const Asked& a: n.asked) {
            ids.push_back(a.id);
        }
        for (const uint64_t id: ids) {
            const auto a = std::ranges::find(n.asked, id, &Asked::id);
            if (a == n.asked.end()) {                       // another one here took its place
                continue;
            }
            a->ticks += ticks;
            if (Clock::now() - a->heard > settings.others->unknown) {
                const auto then = std::move(a->then);
                const bool went = a->to;
                const std::string waits = a->waits.empty() ? std::string() : std::format("; it waited for this: {}", a->waits);
                n.asked.erase(a);
                then(went ? make_error(ErrorCode::CLOSED, "nobody has answered for the shard {}, and it may get the servers that were asked for all the same{}", n.index, waits)
                          : make_error(ErrorCode::REFUSED, "{}, and nothing was done", not_led(n)));
                continue;
            }
            // If nobody is known to lead, the last one that did: a server that was removed hears of no other, and maybe not that this is over.
            const uint64_t to = leader ? leader : a->to == self ? 0 : a->to;
            if (!to || (a->to == to && a->ticks < FIRST_RESEND)) {
                continue;
            }
            a->to = to;
            a->ticks = 0;
            if (to == self) {
                const auto servers = a->servers;            // want() may end others
                const auto [over, answer] = want(n, {self, id}, servers);
                heard_of_servers(n, id, over, answer);
                continue;
            }
            auto& w = say(n, to, n.index, Say::SERVERS);
            w.number(id);
            w.number(a->servers.size());
            for (const uint64_t s: a->servers) {
                w.number(s);
            }
        }
    }
    void heard_of_servers(Node& n, uint64_t id, bool over, const Bytes& answer)
    {
        const auto a = std::ranges::find(n.asked, id, &Asked::id);
        if (a == n.asked.end()) {
            return;
        }
        if (!over) {
            a->heard = Clock::now();
            a->waits.assign(answer.begin(), answer.end());
            return;
        }
        const auto then = std::move(a->then);
        n.asked.erase(a);
        const auto said = notes::read_answer(answer);
        then(said ? Expected<void>() : Expected<void>(once_more(said.error())));
    }
    // At the leader. Whether that is over, and what to say.
    std::pair<bool, Bytes> want(Node& n, const Asker& who, const std::vector<uint64_t>& servers)
    {
        const auto now = Clock::now();
        std::erase_if(n.over, [&](const auto& x) { return now - x.second.at > 2 * settings.others->unknown; });
        if (const auto it = n.over.find(who); it != n.over.end()) {
            it->second.at = now;
            return {true, it->second.answer};
        }
        if (n.wanted && n.wanted->servers != servers) {
            servers_are(n, make_error(ErrorCode::CONFLICT, "another list of servers for the shard {} came after this one", n.index));
        }
        if (!n.wanted) {
            n.wanted.emplace(servers);
        }
        n.wanted->askers.insert(who);
        return {false, Bytes(n.wanted->waits.begin(), n.wanted->waits.end())};
    }
    void say_servers(Node& n, const Asker& to, bool over, const Bytes& answer)
    {
        auto& w = say(n, to.first, n.index, Say::SERVERS_ARE);
        w.number(to.second);
        w.byte(over);
        notes::put(w, answer);
    }
    // It is over, for all that asked for this list.
    void servers_are(Node& n, const Expected<Bytes>& a)
    {
        const Wanted was = std::move(*n.wanted);
        n.wanted.reset();
        const Bytes answer = notes::answer_of(a);
        for (const Asker& who: was.askers) {
            n.over[who] = {Clock::now(), answer};
            if (who.first == settings.others->self) {
                heard_of_servers(n, who.second, true, answer);
            }
            else {
                say_servers(n, who, true, answer);
            }
        }
    }
    // One change at a time, between two turns.
    void change_servers(Node& n)
    {
        if (n.stays() || !n.shard->changed()) {
            return;
        }
        const std::vector<uint64_t> servers = n.wanted->servers, voters = n.shard->voters(), learners = n.shard->learners();
        const uint64_t self = settings.others->self;
        using enum replication::Change;
        // True: the next one is not to be tried now, whether this one was made or the shard broke.
        const auto change = [&](replication::Change what, uint64_t server) {
            auto st = n.shard->change(what, server);
            if (st) {
                n.wanted->waits = std::format("the server {} {}, and that is not confirmed", server, what == REMOVE ? "goes" : what == ADD_LEARNER ? "comes" : "gets a vote");
                return true;
            }
            if (!n.shard->broken().empty()) {
                broke(n, st.error());                       // `wanted` is gone
                return true;
            }
            n.wanted->waits = std::string(st.error().message());
            return false;
        };
        for (const uint64_t id: learners) {
            if (!among(servers, id)) {
                change(REMOVE, id);
                return;
            }
        }
        for (const uint64_t id: servers) {
            if (!among(voters, id) && !among(learners, id)) {
                change(ADD_LEARNER, id);
                return;
            }
        }
        for (const uint64_t id: learners) {
            if (change(MAKE_VOTER, id)) {
                return;
            }
        }
        if (!learners.empty()) {
            return;
        }
        // Before the others go: whoever asked may be one of them, and hears of no other leader after that.
        if (!among(servers, self)) {
            const uint64_t to = successor(n, true);
            n.wanted->waits = to ? std::format("the server {} is to lead, and to remove the server {}", to, self) : "none of the servers that stay could lead now";
            if (to && Clock::now() >= n.wanted->hands_at && n.shard->hand_over(to)) {
                n.handing = true;
                n.handed_over++;
                n.wanted->hands_at = Clock::now() + n.wanted->pause * settings.others->tick;
                n.wanted->pause = std::min(n.wanted->pause * 2, LONGEST_HANDING);
            }
            return;
        }
        // Those that do not answer first: with one of them among the last voters nothing could be confirmed.
        std::optional<uint64_t> goes;
        bool there = true;
        for (const uint64_t id: voters) {
            if (!among(servers, id) && (!goes || (there && !n.shard->lacks(id, false)))) {
                goes = id;
                there = n.shard->lacks(id, false).has_value();
            }
        }
        if (goes) {
            change(REMOVE, *goes);
            return;
        }
        servers_are(n, Bytes());
    }

    // It takes no part until the leader's state comes. What a program does wrong it does again after that.
    void useless(Node& n)
    {
        const bool may = !n.mended || std::chrono::steady_clock::now() - *n.mended >= settings.others->state_again;
        n.is_new = n.shard->useless() == Shard::NEW;
        if (n.is_new) {
            n.useless = n.asks = true;                      // it asks already
            return;
        }
        if (!std::exchange(n.useless, true)) {
            n.why = n.shard->useless();
            n.failed++;
            std::fprintf(stderr, "actors: the shard %" PRIu64 " on the server %" PRIu64 " is of no use, and %s: %s\n", n.index, settings.others->self,
                         may ? "asks for the leader's state" : "was so before: it stays out for a while", n.why.c_str());
        }
        else if (n.asks == may) {
            return;
        }
        n.asks = may;
        n.shard->ask_for_state(may);
    }
    void know_leader(Node& n)
    {
        // One that was elected does not lead before it knows all that there is.
        const uint64_t l = n.shard->leader(), self = settings.others->self;
        n.leader = n.shard->leads() ? self : l == self ? 0 : l;
    }
    // A shard that others have too can do nothing before it is opened again. At once if it was sound for a while.
    void broke(Node& n, const Error& e)
    {
        n.why = std::string(e.message());
        n.failed++;
        n.last = n.shard->last();
        n.leader = 0;
        lost(n, false);
        n.shard.reset();
        const auto now = std::chrono::steady_clock::now();
        if (now - std::exchange(n.broke, now) > 2 * LONGEST_PAUSE) {
            n.pause = {};
            std::fprintf(stderr, "actors: the shard %" PRIu64 " on the server %" PRIu64 " broke, and is opened again: %s\n", n.index, settings.others->self, n.why.c_str());
        }
        else {
            wait_longer(n);
        }
        n.not_before = now + n.pause;
        if (n.pause == n.pause.zero()) {
            open_again(n);
        }
    }
    // ---- What servers say to each other (docs/shard-copies-design.md, "SC-c in detail")

    circuit::PackWriter& say(Node& n, uint64_t server, uint64_t shard, Say what)
    {
        auto& w = n.says[{server, shard}];
        if (w.out.size() >= LARGE_NOTE) {
            settings.others->links->tell(server, shard, std::exchange(w.out, {}));
        }
        w.byte(uint8_t(what));
        return w;
    }
    void say_all(Node& n)
    {
        for (auto& [to, w]: std::exchange(n.says, {})) {
            settings.others->links->tell(to.first, to.second, std::move(w.out));
        }
    }
    void read_note(Node& n, const Note& note)
    {
        circuit::PackReader r(note.bytes);
        while (r.more()) {
            const Say what = Say(r.byte());
            Task t = Tell{};
            switch (what) {
            case Say::NUMBER:
                t = WantsNumber{note.server, r.number()};
                break;
            case Say::CALL: {
                const uint64_t caller = r.number(), number = r.number(), has = r.number();
                t = Called{note.server, caller, number, has, notes::bytes(r)};
                break;
            }
            case Say::QUESTION: {
                const uint64_t caller = r.number(), after = r.number(), id = r.number();
                t = Question{note.server, caller, after, id, notes::bytes(r)};
                break;
            }
            case Say::LINK: {
                const uint64_t from = r.number(), number = r.number(), actor = r.number(), before = r.number();
                std::string type(r.text());
                t = Link{note.server, from, number, actor, before, notes::bytes(r), std::move(type), {}};
                r.ok = r.ok && from < nodes.size() && shard_of(actor) == n.index;
                break;
            }
            case Say::TAKEN: {
                Taken taken{r.number(), {}};
                for (size_t k = r.count(); k && r.ok; k--) {
                    taken.numbers.push_back(r.number());
                }
                t = std::move(taken);
                break;
            }
            case Say::NUMBERED: {
                const uint64_t id = r.number(), caller = r.number();
                if (r.ok && n.passing.asked == id) {
                    n.passing.asked = 0;
                    n.passing.caller = caller;
                    n.passing.last = 0;
                    n.passing.heard = Clock::now();
                }
                continue;
            }
            case Say::ANSWER: {
                const uint64_t caller = r.number(), number = r.number();
                const Bytes answer = notes::bytes(r);
                if (r.ok) {
                    answered_call(n, caller, number, answer);
                }
                continue;
            }
            case Say::ANSWERED: {
                const uint64_t id = r.number();
                const Bytes answer = notes::bytes(r);
                if (r.ok) {
                    answered(n, n.passing.sent.find(id), answer);
                }
                continue;
            }
            case Say::SERVERS: {
                const uint64_t id = r.number();
                std::vector<uint64_t> servers;
                for (size_t k = r.count(); k && r.ok; k--) {
                    servers.push_back(r.number());
                }
                if (r.ok && n.shard && n.led) {             // else it comes again
                    const auto [over, answer] = want(n, {note.server, id}, servers);
                    say_servers(n, {note.server, id}, over, answer);
                }
                continue;
            }
            case Say::SERVERS_ARE: {
                const uint64_t id = r.number();
                const bool over = r.byte();
                const Bytes answer = notes::bytes(r);
                if (r.ok) {
                    heard_of_servers(n, id, over, answer);
                }
                continue;
            }
            case Say::FORGOTTEN: {
                const uint64_t caller = r.number();
                if (r.ok) {
                    forgotten(n, caller);
                }
                continue;
            }
            default:
                r.ok = false;
            }
            if (r.ok) {
                deal(n, t);
            }
        }
        if (!r.ok) {
            std::fprintf(stderr, "actors: a note of the server %" PRIu64 " for the shard %" PRIu64 " cannot be read\n", note.server, n.index);
        }
    }

    // -- At the leader

    void give_number(Node& n, const WantsNumber& x)
    {
        if (!n.numbering.emplace(x.server, x.id).second) {
            return;                             // it is told after the turn
        }
        n.waiting.push_back({[this, &n, x, caller = n.shard->new_caller()](const Error* e) {
            n.numbering.erase({x.server, x.id});
            if (!e) {
                auto& w = say(n, x.server, n.index, Say::NUMBERED);
                w.number(x.id);
                w.number(caller);
            }
        }});
    }
    void answer(Node& n, uint64_t server, uint64_t caller, uint64_t number, const Bytes& a)
    {
        if (server == settings.others->self) {
            answered_call(n, caller, number, a);
            return;
        }
        auto& w = say(n, server, n.index, Say::ANSWER);
        w.number(caller);
        w.number(number);
        notes::put(w, a);
    }
    void forget(Node& n, uint64_t server, uint64_t caller)
    {
        if (server == settings.others->self) {
            forgotten(n, caller);
            return;
        }
        say(n, server, n.index, Say::FORGOTTEN).number(caller);
    }
    void do_called(Node& n, Called& x)
    {
        switch (n.shard->call(x.caller, x.number)) {
        case Shard::Call::UNKNOWN:
            forget(n, x.server, x.caller);
            return;
        case Shard::Call::DONE:
            if (!n.giving.contains({x.caller, x.number})) {
                answer(n, x.server, x.caller, x.number, n.shard->answer(x.caller, x.number));
            }
            return;
        case Shard::Call::EARLY:
        case Shard::Call::WAITS:
            return;
        case Shard::Call::NEXT:
            break;
        }
        std::vector<uint64_t> handed;
        Bytes a = notes::answer_of(call(n, x.body, handed));
        n.shard->called(x.caller, x.number, x.has, a);
        n.waiting.push_back({[this, &n, server = x.server, caller = x.caller, number = x.number, a = std::move(a), handed = std::move(handed)](const Error* e) {
            if (e) {
                return;                         // it comes again
            }
            if (!handed.empty()) {
                n.giving.emplace(caller, number);
            }
            when_handed(n, handed, [this, &n, server, caller, number, a](Expected<void>) {
                n.giving.erase({caller, number});
                answer(n, server, caller, number, a);
            });
        }});
    }
    // An error: nothing was done.
    Expected<Bytes> call(Node& n, std::span<const uint8_t> body, std::vector<uint64_t>& handed)
    {
        circuit::PackReader r(body);
        switch (What(r.byte())) {
        case What::NOTHING:
            return Bytes();
        case What::MAKE: {
            LOGOS_TRY(const uint64_t actor, n.shard->make(r.text()));
            return notes::number(actor);
        }
        case What::MAKE_AS: {
            const uint64_t actor = r.number();
            const std::string_view type = r.text();
            LOGOS_TRY_VOID(make_as(n, type, actor, notes::bytes(r)));
            return Bytes();
        }
        case What::RESERVE:
            return notes::number(n.shard->reserve(r.number()));
        case What::SEND: {
            const uint64_t actor = r.number();
            const bool in_any_case = r.byte();
            LOGOS_TRY_VOID(n.shard->send(actor, notes::bytes(r), in_any_case));
            return Bytes();
        }
        case What::GIVE: {
            std::vector<Given> all;
            for (size_t k = r.count(); k && r.ok; k--) {
                const uint64_t actor = r.number();
                std::string type(r.text());
                all.push_back({actor, notes::bytes(r), std::move(type)});
            }
            LOGOS_TRY_VOID(give(n, all, handed));
            return Bytes();
        }
        case What::FOLLOW:
            n.shard->follow(r.text());
            return Bytes();
        case What::LOSE: {
            const uint64_t actor = r.number();
            const std::string_view why = r.text();
            n.shard->lose(actor, now(), why, notes::bytes(r));
            return Bytes();
        }
        default:
            return make_error(ErrorCode::UNSUPPORTED, "a call of another server that the shard {} does not know", n.index);
        }
    }
    void take_question(Node& n, Question& x)
    {
        if (x.after) {
            const auto is = n.shard->call(x.caller, x.after);
            if (is == Shard::Call::UNKNOWN) {
                forget(n, x.server, x.caller);
            }
            if (is != Shard::Call::DONE && is != Shard::Call::WAITS) {
                return;
            }
        }
        Reply then = [this, &n, server = x.server, id = x.id](Expected<Bytes> a) {
            const Bytes bytes = notes::answer_of(a);
            if (server == settings.others->self) {
                answered(n, n.passing.sent.find(id), bytes);
                return;
            }
            auto& w = say(n, server, n.index, Say::ANSWERED);
            w.number(id);
            notes::put(w, bytes);
        };
        circuit::PackReader r(x.body);
        Task t = Tell{};
        switch (What(r.byte())) {
        case What::ASK: {
            const uint64_t actor = r.number();
            t = Ask{actor, notes::bytes(r), std::move(then), true};
            break;
        }
        case What::TYPES:
            t = Kinds{bool(r.byte()), std::move(then), true};
            break;
        case What::ROOM:
            t = Room{r.number(), [then = std::move(then)](Expected<uint64_t> v) { then(v ? Expected<Bytes>(notes::number(*v)) : Expected<Bytes>(once_more(v.error()))); }};
            break;
        case What::TOOK:
            t = Took{r.number(), [then = std::move(then)](Expected<void> st) { then(st ? Expected<Bytes>(Bytes()) : Expected<Bytes>(once_more(st.error()))); }, true};
            break;
        default:
            then(make_error(ErrorCode::UNSUPPORTED, "a question of another server that the shard {} does not know", n.index));
            return;
        }
        take(n, t);
    }

    // -- Where they are given

    struct Packed {
        Bytes body;
        Reply then;
    };
    static bool is_call(const Task& t)
    {
        return std::visit([]<typename T>(const T&) {
            return std::is_same_v<T, Make> || std::is_same_v<T, Reserve> || std::is_same_v<T, MakeAs> || std::is_same_v<T, Send> || std::is_same_v<T, Give> || std::is_same_v<T, Follow>
                || std::is_same_v<T, Lose>;
        }, t);
    }
    static bool is_question(const Task& t) { return std::holds_alternative<Ask>(t) || std::holds_alternative<Kinds>(t) || std::holds_alternative<Room>(t) || std::holds_alternative<Took>(t); }
    static Reply reply(std::function<void(Expected<void>)>& then)
    {
        if (!then) {
            return {};
        }
        return [then = std::move(then)](Expected<Bytes> a) { then(a ? Expected<void>() : Expected<void>(once_more(a.error()))); };
    }
    static Reply reply(std::function<void(Expected<uint64_t>)>& then)
    {
        return [then = std::move(then)](Expected<Bytes> a) { then(a ? Expected<uint64_t>(circuit::PackReader(*a).number()) : Expected<uint64_t>(once_more(a.error()))); };
    }
    static Packed pack(Task& t)
    {
        Packed p;
        circuit::PackWriter w;
        const auto is = [&](What what) { w.byte(uint8_t(what)); };
        std::visit([&](auto& x) {
            using T = std::remove_cvref_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Make>) {
                is(What::MAKE);
                w.text(x.type);
            }
            else if constexpr (std::is_same_v<T, MakeAs>) {
                is(What::MAKE_AS);
                w.number(x.actor);
                w.text(x.type);
                notes::put(w, x.first);
            }
            else if constexpr (std::is_same_v<T, Reserve>) {
                is(What::RESERVE);
                w.number(x.n);
            }
            else if constexpr (std::is_same_v<T, Send>) {
                is(What::SEND);
                w.number(x.actor);
                w.byte(x.in_any_case);
                notes::put(w, x.bytes);
            }
            else if constexpr (std::is_same_v<T, Give>) {
                is(What::GIVE);
                w.number(x.all.size());
                for (const Given& g: x.all) {
                    w.number(g.actor);
                    w.text(g.type);
                    notes::put(w, g.message);
                }
            }
            else if constexpr (std::is_same_v<T, Follow>) {
                is(What::FOLLOW);
                w.text(x.type);
            }
            else if constexpr (std::is_same_v<T, Lose>) {
                is(What::LOSE);
                w.number(x.actor);
                w.text(x.why);
                notes::put(w, x.bytes);
            }
            else if constexpr (std::is_same_v<T, Ask>) {
                is(What::ASK);
                w.number(x.actor);
                notes::put(w, x.question);
            }
            else if constexpr (std::is_same_v<T, Kinds>) {
                is(What::TYPES);
                w.byte(x.followed);
            }
            else if constexpr (std::is_same_v<T, Room>) {
                is(What::ROOM);
                w.number(x.actor);
            }
            else if constexpr (std::is_same_v<T, Took>) {
                is(What::TOOK);
                w.number(x.number);
            }
            if constexpr (std::is_same_v<T, Ask> || std::is_same_v<T, Kinds>) {
                p.then = std::move(x.then);
            }
            else if constexpr (requires { reply(x.then); }) {
                p.then = reply(x.then);
            }
        }, t);
        p.body = std::move(w.out);
        return p;
    }

    void pass_all(Node& n)
    {
        Passing& p = n.passing;
        const uint64_t to = n.leader;
        if (n.led || !to || to == settings.others->self || !n.unsure.empty()) {     // those may be older
            return;
        }
        if (p.to != to) {
            p.to = to;
            p.pause = FIRST_RESEND;
            pass_again(n);
        }
        while (!p.waits.empty() && p.sent.size() < MOST_PASSED && p.bytes < MOST_PASSED_BYTES) {
            Passing::Waits& w = p.waits.front();
            const bool question = is_question(w.task);
            if (!question) {
                if (p.caller && p.calls.empty() && Clock::now() - p.heard > settings.others->quiet) {
                    no_number(p);
                }
                if (!p.caller) {
                    if (!p.asked) {
                        p.asked = ++p.ids;
                        say(n, to, n.index, Say::NUMBER).number(p.asked);
                    }
                    return;
                }
            }
            Packed x = pack(w.task);
            const uint64_t id = ++p.ids;
            const uint64_t number = !question ? ++p.last : p.calls.empty() ? 0 : p.last;
            if (!question) {
                p.calls.emplace(number, id);
            }
            p.bytes += x.body.size();
            const auto& one = *p.sent.emplace(id, Passing::Sent{number, question, std::move(x.body), std::move(x.then), w.till}).first;
            p.waits.pop_front();
            pass(n, one.first, one.second);
        }
    }
    void pass(Node& n, uint64_t id, const Passing::Sent& x)
    {
        const Passing& p = n.passing;
        auto& w = say(n, p.to, n.index, x.question ? Say::QUESTION : Say::CALL);
        w.number(x.number ? p.caller : 0);
        w.number(x.number);
        w.number(x.question ? id : p.calls.begin()->first - 1);
        notes::put(w, x.body);
    }
    void pass_again(Node& n)
    {
        Passing& p = n.passing;
        p.ticks = 0;
        if (p.asked) {
            say(n, p.to, n.index, Say::NUMBER).number(p.asked);
        }
        for (const auto& [id, x]: p.sent) {
            pass(n, id, x);
        }
    }
    static void no_number(Passing& p)
    {
        p.caller = p.last = 0;
        for (auto& [id, x]: p.sent) {           // questions
            x.number = 0;
        }
    }
    void tick_passing(Node& n)
    {
        Passing& p = n.passing;
        const auto now = Clock::now();
        std::erase_if(p.waits, [&](Passing::Waits& w) {
            if (w.till > now && !is_out(n)) {
                return false;
            }
            refuse(w.task, [&] { return make_error(ErrorCode::REFUSED, "{}, and nothing was done", not_led(n)); });
            return true;
        });
        for (auto it = p.sent.begin(); it != p.sent.end();) {
            Passing::Sent& x = it->second;
            if (!x.then || x.till > now) {
                ++it;
                continue;
            }
            const Reply then = std::move(x.then);
            if (x.question) {
                p.bytes -= x.body.size();
                it = p.sent.erase(it);
            }
            else {
                p.bytes -= x.body.size() - 1;
                x.body = {uint8_t(What::NOTHING)};
                x.then = {};
                x.till = Clock::time_point::min();
                ++it;
            }
            then(make_error(ErrorCode::CLOSED, "the shard {} did not answer, and it is not known whether this was done", n.index));
        }
        if (!n.led && p.to && n.leader == p.to && (p.asked || !p.sent.empty()) && ++p.ticks >= p.pause) {
            p.pause = std::min(p.pause * 2, LONGEST_CALL_RESEND);
            pass_again(n);
        }
    }
    void answered_call(Node& n, uint64_t caller, uint64_t number, const Bytes& answer)
    {
        Passing& p = n.passing;
        const auto it = caller == p.caller ? p.calls.find(number) : p.calls.end();
        if (it != p.calls.end()) {
            const uint64_t id = it->second;
            p.calls.erase(it);
            answered(n, p.sent.find(id), answer);
        }
    }
    static void answered(Node& n, std::map<uint64_t, Passing::Sent>::iterator it, const Bytes& answer)
    {
        if (it == n.passing.sent.end()) {
            return;                             // it was answered before
        }
        n.passing.heard = Clock::now();
        if (it == n.passing.sent.begin()) {     // else the one that has waited longest may be lost
            n.passing.ticks = 0;
            n.passing.pause = FIRST_RESEND;
        }
        n.passing.bytes -= it->second.body.size();
        const Reply then = std::move(it->second.then);
        n.passing.sent.erase(it);
        if (then) {
            then(notes::read_answer(answer));
        }
    }
    void forgotten(Node& n, uint64_t caller)
    {
        Passing& p = n.passing;
        if (caller != p.caller || !caller) {
            return;
        }
        std::vector<Reply> all;
        for (const auto& [number, id]: std::exchange(p.calls, {})) {
            const auto it = p.sent.find(id);
            p.bytes -= it->second.body.size();
            all.push_back(std::move(it->second.then));
            p.sent.erase(it);
        }
        no_number(p);
        for (const Reply& then: all) {
            if (then) {
                then(make_error(ErrorCode::CLOSED, "the shard {} has forgotten this server's calls, and it is not known whether this was done", n.index));
            }
        }
    }
    // This server leads now: what the last leader may not have done comes first, then what waited, and then what is new. `held` has only what others asked
    // since this one was elected. None of it is given to the shard before all that was heard is read: the lead may be over by then, and the shard is to have
    // nothing that has no turn (settle() asks for the fate of the last one).
    void take_back(Node& n)
    {
        Passing& p = n.passing;
        const uint64_t self = settings.others->self;
        p.to = self;
        for (const auto& [id, x]: p.sent) {
            if (x.question) {
                n.held.push_back(Question{self, x.number ? p.caller : 0, x.number, id, x.body});
            }
            else {
                n.held.push_back(Called{self, p.caller, x.number, p.calls.begin()->first - 1, x.body});
            }
        }
        for (Passing::Waits& w: std::exchange(p.waits, {})) {
            n.held.push_back(std::move(w.task));
        }
    }

    static void wait_longer(Node& n) { n.pause = std::clamp(n.pause * 2, std::chrono::milliseconds(50), LONGEST_PAUSE); }

    // The answer of a call with `then`, waited for.
    template <typename T, typename Fn>
    static Expected<T> answer_to(Fn&& call)
    {
        const auto p = std::make_shared<std::promise<Expected<T>>>();       // the other thread may be in set_value() yet when this one goes on
        auto f = p->get_future();
        call([p](Expected<T> v) { p->set_value(std::move(v)); });
        return f.get();
    }
};

Shards::Shards(std::unique_ptr<Impl> impl) noexcept: impl_(std::move(impl)) {}
Shards::~Shards() noexcept = default;

Expected<std::unique_ptr<Shards>> Shards::open(const std::string& directory, const Settings& settings, Maker maker, Out out)
{
    auto impl = std::make_unique<Impl>();
    impl->settings = settings;
    impl->out = std::move(out);
    impl->maker = std::move(maker);
    std::error_code ec;
    fs::create_directories(directory, ec);
    if (ec) {
        return make_error(ErrorCode::IO, "{}: {}", directory, ec.message());
    }
    if (impl->settings.others) {
        impl->settings.shard.log = true;
        const Others& o = *impl->settings.others;
        if (!o.links || !o.self || (!o.joins && !std::ranges::contains(o.servers, o.self)) || o.servers.size() != std::set(o.servers.begin(), o.servers.end()).size()
            || std::ranges::contains(o.servers, uint64_t{0}) || o.group.empty() || o.group.contains('\n')) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "a directory that others have too needs a way to them, a name of the group in one line, and the number of each server, this one's among them");
        }
        if (!settings.others->turn_bytes || !settings.others->largest) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "a turn that takes no bytes takes no calls");
        }
    }
    const auto cpus = settings.cpus.empty() ? usable_cpus() : settings.cpus;
    const fs::path file = fs::path(directory) / DATA, log = fs::path(directory) / LOGS;
    LOGOS_TRY_VOID(impl->lock.take(file));
    {
        LOGOS_TRY(auto base, store::FileDevice::open(file, {}));
        auto there = store::SharedDevice::open(std::move(base));
        if (there) {
            impl->device = std::move(*there);
        }
        else if (error_code(there.error()) != ErrorCode::NOT_FOUND) {
            return std::unexpected(std::move(there.error()));
        }
    }
    impl->fresh = !impl->device;
    if (!impl->fresh && fs::exists(log, ec)) {
        LOGOS_TRY(auto base, store::FileDevice::open(log, {}));
        LOGOS_TRY(impl->logs, store::SharedDevice::open(std::move(base)));
        if (impl->logs->parts() != impl->device->parts()) {
            return make_error(ErrorCode::CORRUPT_DATA, "{} has {} shards, and {} has {}", file.string(), impl->device->parts(), log.string(), impl->logs->parts());
        }
    }
    LOGOS_TRY_VOID(impl->is_ours(fs::path(directory) / GROUP));
    if (impl->fresh && !settings.make) {
        return make_error(ErrorCode::CORRUPT_DATA, "{} is gone or empty, and there were actors in it", file.string());
    }
    const size_t count = !impl->fresh ? impl->device->parts() : settings.shards ? settings.shards : cpus.size() * std::max<size_t>(settings.per_cpu, 1);
    if (count > CARRIER) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} shards are more than there can be, {}", count, CARRIER);
    }
    for (size_t i = 0; i < count; i++) {
        impl->nodes.push_back(std::make_unique<Impl::Node>());
        impl->nodes.back()->index = i;
    }
    if (settings.memory) {
        impl->settings.shard.memory = std::max<size_t>(settings.memory / count, 1);
        impl->settings.shard.together = std::make_shared<Shard::Memory>(settings.memory);
    }
    const size_t threads = std::clamp<size_t>(settings.threads ? settings.threads : cpus.size(), 1, count);
    if (settings.heaps >= 0 && size_t(settings.heaps) + threads > memory::heap_cpus()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} threads want a heap each from {} on, and the process has {}", threads, settings.heaps, memory::heap_cpus());
    }
    if (impl->fresh) {
        LOGOS_TRY(auto base, store::FileDevice::open(file, {.create = true}));
        LOGOS_TRY(impl->device, store::SharedDevice::make(std::move(base), count));
        fs::remove(log, ec);                    // of a making that was cut
        if (impl->settings.shard.log) {
            LOGOS_TRY(auto of_logs, store::FileDevice::open(log, {.create = true}));
            LOGOS_TRY(impl->logs, store::SharedDevice::make(std::move(of_logs), count));
        }
    }
    for (size_t i = 0; i < threads; i++) {
        impl->workers.push_back(std::make_unique<Impl::Worker>());
        impl->workers.back()->number = i;
    }
    for (size_t i = 0; i < count; i++) {
        Impl::Node& n = *impl->nodes[i];
        n.worker = impl->workers[i % threads].get();
        n.worker->nodes.push_back(&n);
    }
    // All open theirs, and none begins before all have, and the device says so.
    const auto opened = std::make_shared<std::vector<std::promise<Expected<void>>>>(threads);
    std::promise<bool> all_open;
    const std::shared_future<bool> go = all_open.get_future().share();
    for (size_t i = 0; i < threads; i++) {
        Impl::Worker& w = *impl->workers[i];
        w.thread = std::thread([of = impl.get(), &w, opened, go] {
            std::optional<memory::CpuBinding> heap;
            if (of->settings.heaps >= 0) {
                heap.emplace(of->settings.heaps + int(w.number), memory::Routing::MALLOC);
            }
            auto st = of->begin(w);
            const bool ok = bool(st);
            (*opened)[w.number].set_value(std::move(st));          // the caller's things are not touched after `go`
            if (go.get() && ok) {
                of->run(w);
            }
            else {
                of->end(w);
            }
            if (of->settings.leaving) {
                of->settings.leaving();
            }
        });
        if (settings.pin) {
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(cpus[i % cpus.size()], &set);
            (void)::pthread_setaffinity_np(w.thread.native_handle(), sizeof(set), &set);        // only slower without
        }
    }
    Expected<void> st{};
    for (auto& p: *opened) {
        if (auto one = p.get_future().get(); !one && st) {
            st = std::move(one);
        }
    }
    if (st && impl->fresh) {
        st = impl->logs ? impl->logs->seal() : Expected<void>();        // before the shards, which say that they have logs
        if (st) {
            st = impl->device->seal();
        }
    }
    all_open.set_value(bool(st));
    if (!st) {
        return std::unexpected(std::move(st.error()));
    }
    if (impl->settings.others) {
        impl->linked = true;
        LOGOS_TRY_VOID(impl->settings.others->links->start([of = impl.get()](uint64_t shard, replication::Message m) { of->hear(shard, std::move(m)); },
            [of = impl.get()](uint64_t from, uint64_t shard, Bytes note) { of->noted(from, shard, std::move(note)); }));
    }
    return std::unique_ptr<Shards>(new Shards(std::move(impl)));
}

uint64_t Shards::leader(uint64_t shard) const noexcept { return shard < impl_->nodes.size() ? impl_->nodes[shard]->leader.load() : 0; }

void Shards::make(std::string_view type, std::function<void(Expected<uint64_t>)> then)
{
    impl_->post(impl_->next.fetch_add(1) % impl_->nodes.size(), Impl::Make{std::string(type), std::move(then)});
}

void Shards::send(uint64_t actor, Bytes message, std::function<void(Expected<void>)> then, bool in_any_case)
{
    if (shard_of(actor) >= impl_->nodes.size()) {
        then(make_error(ErrorCode::NOT_FOUND, "there is no actor {} here", actor));
        return;
    }
    if (auto st = impl_->has_room_for(message.size()); !st) {
        then(std::move(st));
        return;
    }
    impl_->post(shard_of(actor), Impl::Send{actor, std::move(message), std::move(then), in_any_case});
}

void Shards::room(uint64_t actor, std::function<void(Expected<uint64_t>)> then)
{
    if (shard_of(actor) >= impl_->nodes.size()) {
        then(make_error(ErrorCode::NOT_FOUND, "there is no actor {} here", actor));
        return;
    }
    impl_->post(shard_of(actor), Impl::Room{actor, std::move(then)});
}

void Shards::give(std::vector<Given> all, std::function<void(Expected<void>)> then)
{
    if (all.empty()) {
        then({});
        return;
    }
    for (const Given& x: all) {
        if (shard_of(x.actor) >= impl_->nodes.size()) {
            then(make_error(ErrorCode::NOT_FOUND, "there is no actor {} here", x.actor));
            return;
        }
    }
    size_t bytes = 0;
    for (const Given& x: all) {
        bytes += x.message.size();
    }
    if (auto st = impl_->has_room_for(bytes); !st) {
        then(std::move(st));
        return;
    }
    const uint64_t shard = shard_of(all.front().actor);
    impl_->post(shard, Impl::Give{std::move(all), std::move(then)});
}

void Shards::carry(uint64_t number, Given what, std::function<void()> then)
{
    if (shard_of(what.actor) >= impl_->nodes.size()) {
        then();                                 // no shard will ever have it
        return;
    }
    Impl::Node& n = *impl_->nodes[size_t(shard_of(what.actor))];
    uint64_t before;
    {
        const std::lock_guard guard(n.worker->lock);
        before = std::exchange(n.carried, number);
    }
    impl_->post(n.index, Impl::Link{0, CARRIER, number, what.actor, before < number ? before : 0, std::move(what.message), std::move(what.type), std::move(then)});
}

uint64_t Shards::carried() const noexcept { return impl_->carried; }

void Shards::taken(uint64_t shard, uint64_t number, std::function<void(Expected<void>)> then)
{
    impl_->post(shard, Impl::Took{number, std::move(then)});
}

void Shards::lose(uint64_t actor, std::string why, Bytes message)
{
    if (shard_of(actor) < impl_->nodes.size()) {
        impl_->post(shard_of(actor), Impl::Lose{actor, std::move(why), std::move(message)});
    }
}

void Shards::reserve(uint64_t n, std::function<void(Expected<uint64_t>)> then)
{
    impl_->post(impl_->next.fetch_add(1) % impl_->nodes.size(), Impl::Reserve{n, std::move(then)});
}

void Shards::make(std::string_view type, uint64_t actor, Bytes first, std::function<void(Expected<void>)> then)
{
    if (shard_of(actor) >= impl_->nodes.size()) {
        then(make_error(ErrorCode::INVALID_ARGUMENT, "the number {} was not reserved for an actor here", actor));
        return;
    }
    if (auto st = impl_->has_room_for(first.size()); !st) {
        then(std::move(st));
        return;
    }
    impl_->post(shard_of(actor), Impl::MakeAs{std::string(type), actor, std::move(first), std::move(then)});
}

void Shards::follow(std::string_view type, std::function<void(Expected<void>)> then)
{
    const auto all = std::make_shared<Impl::All>(size(), std::move(then));
    for (uint64_t i = 0; i < size(); i++) {
        impl_->post(i, Impl::Follow{std::string(type), [all](Expected<void> r) { all->one(std::move(r)); }});
    }
}

void Shards::set_servers(std::vector<uint64_t> servers, std::function<void(Expected<void>)> then)
{
    if (!impl_->settings.others) {
        then(make_error(ErrorCode::INVALID_ARGUMENT, "the shards have no logs, and no other server can have them"));
        return;
    }
    std::ranges::sort(servers);
    if (servers.empty() || servers.front() == 0 || std::ranges::adjacent_find(servers) != servers.end()) {
        then(make_error(ErrorCode::INVALID_ARGUMENT, "the servers that are to have the shards need a number each, from 1 on"));
        return;
    }
    const auto all = std::make_shared<Impl::All>(size(), std::move(then));
    for (uint64_t i = 0; i < size(); i++) {
        impl_->post(i, Impl::SetServers{servers, [all](Expected<void> r) { all->one(std::move(r)); }});
    }
}

Expected<void> Shards::set_servers(std::vector<uint64_t> servers)
{
    return Impl::answer_to<void>([&](auto then) { set_servers(std::move(servers), std::move(then)); });
}

void Shards::types(std::function<void(Expected<Types>)> then, bool followed)
{
    struct All {
        std::mutex lock;
        size_t left;
        Expected<void> st{};
        Types types;
        std::map<std::string, size_t, std::less<>> agree;
        std::function<void(Expected<Types>)> then;
    };
    const auto all = std::make_shared<All>();
    all->left = size();
    all->then = std::move(then);
    const size_t shards = size();
    for (uint64_t i = 0; i < shards; i++) {
        impl_->post(i, Impl::Kinds{followed, [all, shards](Expected<Bytes> bytes) {
            {
                const auto of = bytes ? notes::read_types(*bytes) : Expected<Types>(Impl::once_more(bytes.error()));
                const std::lock_guard guard(all->lock);
                if (!of) {
                    all->st = Impl::once_more(of.error());
                }
                else {
                    for (const auto& [type, n]: of->actors) {
                        all->types.actors[type] += n;
                    }
                    for (const auto& [kind, type]: of->told) {
                        const auto [it, first] = all->types.told.emplace(kind, type);
                        if (!first && it->second != type) {
                            it->second.clear();
                        }
                        all->agree[kind]++;
                    }
                }
                if (--all->left > 0) {
                    return;
                }
            }
            for (const auto& [kind, n]: all->agree) {
                if (n < shards) {
                    all->types.told[kind].clear();
                }
            }
            all->then(all->st ? Expected<Types>(std::move(all->types)) : Expected<Types>(std::unexpected(std::move(all->st.error()))));
        }});
    }
}

void Shards::inside(uint64_t shard, std::function<void(Shard&)> fn, std::function<void(Expected<void>)> then, bool followed)
{
    if (shard >= impl_->nodes.size()) {
        then(make_error(ErrorCode::NOT_FOUND, "there is no shard {}", shard));
        return;
    }
    impl_->post(shard, Impl::Inside{std::move(fn), std::move(then), followed});
}

Expected<uint64_t> Shards::make(std::string_view type)
{
    return Impl::answer_to<uint64_t>([&](auto then) { make(type, std::move(then)); });
}

Expected<void> Shards::send(uint64_t actor, Bytes message)
{
    return Impl::answer_to<void>([&](auto then) { send(actor, std::move(message), std::move(then)); });
}

void Shards::ask(uint64_t actor, Bytes question, std::function<void(Expected<Bytes>)> then)
{
    if (shard_of(actor) >= impl_->nodes.size()) {
        then(make_error(ErrorCode::NOT_FOUND, "there is no actor {} here", actor));
        return;
    }
    impl_->post(shard_of(actor), Impl::Ask{actor, std::move(question), std::move(then)});
}

Expected<Bytes> Shards::ask(uint64_t actor, Bytes question)
{
    return Impl::answer_to<Bytes>([&](auto then) { ask(actor, std::move(question), std::move(then)); });
}

void Shards::look(uint64_t actor, std::function<void(Body&)> fn, std::function<void(Expected<void>)> then)
{
    if (shard_of(actor) >= impl_->nodes.size()) {
        then(make_error(ErrorCode::NOT_FOUND, "there is no actor {} here", actor));
        return;
    }
    impl_->post(shard_of(actor), Impl::Look{actor, std::move(fn), std::move(then)});
}

Expected<void> Shards::look(uint64_t actor, std::function<void(Body&)> fn)
{
    return Impl::answer_to<void>([&](auto then) { look(actor, std::move(fn), std::move(then)); });
}

void Shards::rest()
{
    std::unique_lock guard(impl_->rest_lock);
    impl_->rested.wait(guard, [&] { return impl_->gone || impl_->work == 0; });
}

Expected<void> Shards::stop()
{
    impl_->stop(true);
    const std::lock_guard guard(impl_->rest_lock);
    if (!impl_->stop_errors.empty()) {
        return make_error(ErrorCode::IO, "{}", impl_->stop_errors.front());
    }
    return {};
}

size_t Shards::size() const noexcept { return impl_->nodes.size(); }
size_t Shards::threads() const noexcept { return impl_->workers.size(); }

Shards::Flushes Shards::flushes() const noexcept
{
    const auto s = impl_->device->stats(), l = impl_->logs ? impl_->logs->stats() : store::SharedDevice::Stats{};
    return {s.barriers + l.barriers, s.flushes + l.flushes};
}

std::vector<Shards::Stats> Shards::stats()
{
    std::vector<Stats> all(size());
    for (size_t i = 0; i < size(); i++) {
        const auto p = std::make_shared<std::promise<Stats>>();
        auto f = p->get_future();
        impl_->post(i, Impl::Tell{[p](Stats s) { p->set_value(std::move(s)); }});
        all[i] = f.get();
    }
    return all;
}

}
