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

#include <memoria/core/memory/heaps.hpp>
#include <memoria/store/device/shared_device.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <format>
#include <future>
#include <map>
#include <mutex>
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

// What each shard begins with, as a store of its own would.
constexpr uint64_t FIRST_SIZE = 4 << 20;

// The link that carry() is, among those of shards.
constexpr uint64_t CARRIER = (uint64_t{1} << SHARD_BITS) - 1;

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
    };
    struct Lose {
        uint64_t actor;
        std::string why;
        Bytes bytes;
    };
    // From another shard or carry(), and that it was taken there.
    struct Link {
        uint64_t from, number, actor;
        Bytes bytes;
        std::string type;
        std::function<void()> taken;
        bool received{};                        // the shard has it, for the next turn
    };
    struct Taken {
        std::vector<uint64_t> numbers;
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
    using Task = std::variant<Make, Reserve, MakeAs, Send, Room, Give, Took, Lose, Link, Taken, Look, Inside, Follow, Tell>;

    // What a give() handed on.
    struct Handed {
        size_t left;
        std::function<void(Expected<void>)> then;
    };

    struct Worker;
    struct Node {
        uint64_t index;
        std::unique_ptr<Shard> shard;
        Worker* worker{};
        std::vector<Task> inbox;                // under the worker's lock

        // The thread's own.
        std::vector<Link> links;                // till a turn has them
        std::vector<std::function<void(const Error*)>> waiting;     // for the turn's end
        std::vector<std::variant<Look, Inside>> looks;              // likewise, and then done
        std::set<uint64_t> away;                // what went out and is not taken there
        uint64_t let_go{};                      // up to here the shard may forget what went out
        std::map<uint64_t, std::shared_ptr<Handed>> handed;         // by the number of what went out
        std::multimap<uint64_t, std::function<void(Expected<void>)>> took;      // to be told when it is forgotten
        uint64_t gone_out{};                    // up to here it was handed on
        bool hands{true};                       // more may have gone out: what the store had at the open, or handing it on failed
        std::chrono::steady_clock::time_point not_before{};         // after a turn that failed
        uint64_t failed{};
        std::string why;
        // A shard with a log is opened again after a turn that failed. Until it is, `shard` is not there, and nobody knows whether that turn was.
        uint64_t tried{};                       // its entry
        uint64_t last{};                        // that the log was known to have then, 0: no shard was open before
        std::vector<Task> held;                 // that came meanwhile and may not be refused
        uint64_t opened_again{};
        std::string loss;
    };
    struct Worker {
        size_t number;
        std::mutex lock;
        std::condition_variable wakes;
        std::vector<Node*> nodes;
        bool stops{}, keeps{};                  // under the lock
        std::thread thread;
    };

    Settings settings;
    Out out;
    FileLock lock;                              // let go after the stores, which are closed when the workers have ended
    std::shared_ptr<store::SharedDevice> device, logs;          // `logs`: none if the shards have no logs
    Maker maker;
    bool fresh{};                               // the device has no stores yet
    std::vector<std::unique_ptr<Node>> nodes;
    std::vector<std::unique_ptr<Worker>> workers;
    std::atomic<uint64_t> next{}, carried{};
    // Tasks on their way and nodes that have work: rest() waits for none.
    std::mutex rest_lock;
    std::condition_variable rested;
    std::atomic<int64_t> work{};
    bool gone{};                                // under rest_lock: the threads have ended, whatever `work` says
    std::mutex stop_lock;
    std::vector<std::string> stop_errors;       // under rest_lock

    void more_work(int64_t n)
    {
        if (n && work.fetch_add(n) + n == 0) {
            const std::lock_guard guard(rest_lock);     // not between a waiter's look and its sleep
            rested.notify_all();
        }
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

    int64_t now() const
    {
        return settings.clock ? settings.clock()
                              : std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    // ---- In a worker's thread

    // What is said when the turn has ended.
    static void wait_for(Node& n, std::function<void(Expected<uint64_t>)> then, uint64_t value)
    {
        n.waiting.push_back([then = std::move(then), value](const Error* e) {
            then(e ? Expected<uint64_t>(make_error(error_code(*e), "{}", e->message())) : Expected<uint64_t>(value));
        });
    }
    static void wait_for(Node& n, std::function<void(Expected<void>)> then, Expected<void> st)
    {
        if (!st) {
            then(std::move(st));
            return;
        }
        n.waiting.push_back([then = std::move(then)](const Error* e) {
            then(e ? Expected<void>(make_error(error_code(*e), "{}", e->message())) : Expected<void>());
        });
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
                auto st = n.shard->make(x.type, x.actor);
                if (st) {
                    st = n.shard->send(x.actor, std::move(x.first));
                }
                wait_for(n, std::move(x.then), std::move(st));
            }
            else if constexpr (std::is_same_v<T, Send>) {
                wait_for(n, std::move(x.then), n.shard->send(x.actor, std::move(x.bytes), x.in_any_case));
            }
            else if constexpr (std::is_same_v<T, Room>) {
                x.then(n.shard->room(x.actor));
            }
            else if constexpr (std::is_same_v<T, Give>) {
                give(n, x);
            }
            else if constexpr (std::is_same_v<T, Took>) {
                n.away.erase(x.number);
                let_go(n);
                if (x.then) {
                    n.took.emplace(x.number, std::move(x.then));
                }
            }
            else if constexpr (std::is_same_v<T, Lose>) {
                n.shard->lose(x.actor, now(), x.why, x.bytes);
            }
            else if constexpr (std::is_same_v<T, Link>) {
                n.links.push_back(std::move(x));
                (void)receive(n);               // what comes after it finds it there; an error comes again in the turn
            }
            else if constexpr (std::is_same_v<T, Taken>) {
                for (const uint64_t i: x.numbers) {
                    n.away.erase(i);
                    if (const auto it = n.handed.find(i); it != n.handed.end()) {
                        if (--it->second->left == 0) {
                            it->second->then({});
                        }
                        n.handed.erase(it);
                    }
                }
                let_go(n);
            }
            else if constexpr (std::is_same_v<T, Look>) {
                (void)n.shard->bring(x.actor);  // an error comes again with the look
                n.looks.push_back(std::move(x));
            }
            else if constexpr (std::is_same_v<T, Inside>) {
                n.looks.push_back(std::move(x));
            }
            else if constexpr (std::is_same_v<T, Follow>) {
                n.shard->follow(x.type);
                wait_for(n, std::move(x.then), Expected<void>());
            }
            else {
                x.then({n.shard->stats(), n.failed, n.why, n.opened_again, n.loss});
            }
        }, t);
    }
    // Without its shard. What others count on waits for it, the rest is refused.
    static void take_not(Node& n, Task& t)
    {
        std::visit([&](auto& x) {
            using T = std::remove_cvref_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Tell>) {
                x.then({{}, n.failed, n.why, n.opened_again, n.loss});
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

    // In one turn, whose commit has all of it.
    void give(Node& n, Give& g)
    {
        std::vector<uint64_t> made;
        auto st = [&]() -> Expected<void> {
            for (const Given& x: g.all) {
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
            g.then(std::move(st));
            return;
        }
        std::vector<uint64_t> out;
        for (Given& x: g.all) {
            if (shard_of(x.actor) != n.index) {
                out.push_back(n.shard->forward(x.actor, std::move(x.message), x.type));
            }
            else if (auto sent = n.shard->send(x.actor, std::move(x.message), true); !sent) {      // it was there just now
                st = std::move(sent);
            }
        }
        if (!st || out.empty()) {
            wait_for(n, std::move(g.then), std::move(st));
            return;
        }
        n.waiting.push_back([&n, out = std::move(out), then = std::move(g.then)](const Error* e) {
            if (e) {
                then(make_error(error_code(*e), "{}", e->message()));
                return;
            }
            const auto h = std::make_shared<Handed>(out.size(), then);
            for (const uint64_t i: out) {
                n.handed.emplace(i, h);
            }
        });
    }

    // After the turn, if there was something for one: they see what came before them.
    void look(Node& n)
    {
        for (auto& l: std::exchange(n.looks, {})) {
            std::visit([&](auto& x) {
                if constexpr (std::is_same_v<std::remove_cvref_t<decltype(x)>, Look>) {
                    x.then(n.shard->look(x.actor, x.fn));
                }
                else if (x.followed && n.shard->following()) {
                    n.looks.push_back(std::move(x));
                }
                else {
                    x.fn(*n.shard);
                    n.hands = true;             // a turn puts out those that it loaded
                    x.then({});
                }
            }, l);
        }
    }

    bool wants_turn(const Node& n) const
    {
        return n.hands || !n.links.empty() || !n.waiting.empty() || n.shard->busy() || (!n.took.empty() && n.took.begin()->first <= n.let_go);
    }
    bool has_work(const Node& n) const { return !n.shard || !n.looks.empty() || wants_turn(n); }        // a look that waits for actors to follow has turns to wait for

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
        if (!st && !n.shard->broken().empty()) {
            n.why = std::string(st.error().message());
            n.failed++;
            n.tried = n.shard->tried();
            n.last = n.shard->last();
            n.shard.reset();
            open_again(n);
            return;
        }
        ended(n, std::move(st), forgotten);
    }

    // The turn that failed may be in the log. Whoever waits for it is told when that is known.
    void open_again(Node& n)
    {
        auto s = open_shard(n, false);
        if (!s) {
            failed(n, s.error());
            return;
        }
        n.shard = std::move(*s);
        n.opened_again++;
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
        for (const auto& then: std::exchange(n.waiting, {})) {
            then(st ? nullptr : &st.error());
        }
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
            const auto then = std::move(n.took.begin()->second);
            n.took.erase(n.took.begin());
            then({});
        }
        std::map<uint64_t, std::vector<uint64_t>> took;
        for (const Link& l: std::exchange(n.links, {})) {
            if (l.from == CARRIER) {
                l.taken();
            }
            else {
                took[l.from].push_back(l.number);
            }
        }
        for (auto& [from, numbers]: took) {
            post(from, Taken{std::move(numbers)});
        }
        const auto handed = n.shard->outgoing(n.gone_out, [&](const Shard::Out& o) {
            if (o.to == OUTSIDE) {
                if (!out(n.index, o)) {
                    n.away.insert(o.number);
                }
            }
            else {
                n.away.insert(o.number);
                post(shard_of(o.to), Link{n.index, o.number, o.to, Bytes(o.bytes.begin(), o.bytes.end()), std::string(o.type), {}});
            }
            n.gone_out = o.number;
            return true;
        });
        n.hands = !handed;
        if (!handed) {                          // the next turn goes on with it
            failed(n, handed.error());
        }
        let_go(n);
    }

    void run(Worker& w)
    {
        using Clock = std::chrono::steady_clock;
        std::vector<Task> tasks;
        while (true) {
            // The nearest thing to do.
            std::optional<Clock::time_point> until;
            const auto wait_till = [&](Clock::time_point t) { until = until ? std::min(*until, t) : t; };
            const int64_t at = now();
            for (Node* const n: w.nodes) {
                if (has_work(*n)) {
                    wait_till(n->not_before);
                }
                if (const auto t = n->shard ? n->shard->wake() : std::nullopt) {
                    wait_till(std::max(n->not_before, Clock::now() + std::chrono::milliseconds(settings.clock ? 1 : std::clamp<int64_t>(*t - at, 0, 60'000))));
                }
            }
            bool stops, keeps;
            {
                std::unique_lock guard(w.lock);
                const auto ready = [&] { return w.stops || std::ranges::any_of(w.nodes, [](const Node* n) { return !n->inbox.empty(); }); };
                if (until) {
                    w.wakes.wait_until(guard, *until, ready);
                }
                else {
                    w.wakes.wait(guard, ready);
                }
                stops = w.stops;
                keeps = w.keeps;
            }
            for (Node* const n: w.nodes) {
                {
                    const std::lock_guard guard(w.lock);
                    tasks.swap(n->inbox);
                }
                const bool had = has_work(*n);
                if (!n->shard && !(stops && !keeps) && Clock::now() >= n->not_before) {
                    open_again(*n);
                }
                if (n->shard) {
                    for (Task& t: std::exchange(n->held, {})) {
                        take(*n, t);
                    }
                }
                for (Task& t: tasks) {
                    if (stops && !keeps) {
                        refuse(t);
                    }
                    else if (!n->shard) {
                        take_not(*n, t);
                    }
                    else {
                        take(*n, t);
                    }
                }
                if (n->shard && !(stops && !keeps) && Clock::now() >= n->not_before) {
                    const int64_t time = now();
                    const auto wake = n->shard->wake();
                    if (wants_turn(*n) || (wake && *wake <= time)) {
                        turn(*n, time);
                    }
                    if (n->shard) {
                        look(*n);
                    }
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
            for (const auto& then: std::exchange(n->waiting, {})) {
                then(&e);
            }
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
            for (auto& l: std::exchange(n->looks, {})) {
                std::visit([](auto& x) { x.then(closed()); }, l);
            }
            for (const auto& [number, h]: std::exchange(n->handed, {})) {
                if (h->left > 0) {              // it is written, and will be handed on
                    h->left = 0;
                    h->then({});
                }
            }
            for (const auto& [number, then]: std::exchange(n->took, {})) {
                then(closed());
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

    void stop(bool keeps)
    {
        const std::lock_guard one(stop_lock);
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

    // The answer of a call with `then`, waited for.
    template <typename T, typename Fn>
    static Expected<T> answer(Fn&& call)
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
        if (settings.shard.log) {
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
    return std::unique_ptr<Shards>(new Shards(std::move(impl)));
}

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
    const uint64_t shard = shard_of(all.front().actor);
    impl_->post(shard, Impl::Give{std::move(all), std::move(then)});
}

void Shards::carry(uint64_t number, Given what, std::function<void()> then)
{
    if (shard_of(what.actor) >= impl_->nodes.size()) {
        then();                                 // no shard will ever have it
        return;
    }
    impl_->post(shard_of(what.actor), Impl::Link{CARRIER, number, what.actor, std::move(what.message), std::move(what.type), std::move(then)});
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
    impl_->post(shard_of(actor), Impl::MakeAs{std::string(type), actor, std::move(first), std::move(then)});
}

void Shards::follow(std::string_view type, std::function<void(Expected<void>)> then)
{
    struct All {
        std::atomic<size_t> left;
        std::mutex lock;
        Expected<void> st{};
        std::function<void(Expected<void>)> then;
    };
    const auto all = std::make_shared<All>();
    all->left = size();
    all->then = std::move(then);
    for (uint64_t i = 0; i < size(); i++) {
        impl_->post(i, Impl::Follow{std::string(type), [all](Expected<void> r) {
            if (!r) {
                const std::lock_guard guard(all->lock);
                all->st = std::move(r);
            }
            if (--all->left == 0) {
                all->then(std::move(all->st));
            }
        }});
    }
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
        inside(i, [all](Shard& s) {
            const std::lock_guard guard(all->lock);
            for (const auto& [type, n]: s.types()) {
                all->types.actors[type] += n;
            }
            for (const auto& [kind, type]: s.told()) {
                const auto [it, first] = all->types.told.emplace(kind, type);
                if (!first && it->second != type) {
                    it->second.clear();
                }
                all->agree[kind]++;
            }
        }, [all, shards](Expected<void> r) {
            {
                const std::lock_guard guard(all->lock);
                if (!r) {
                    all->st = std::move(r);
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
        }, followed);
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
    return Impl::answer<uint64_t>([&](auto then) { make(type, std::move(then)); });
}

Expected<void> Shards::send(uint64_t actor, Bytes message)
{
    return Impl::answer<void>([&](auto then) { send(actor, std::move(message), std::move(then)); });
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
    return Impl::answer<void>([&](auto then) { look(actor, std::move(fn), std::move(then)); });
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
