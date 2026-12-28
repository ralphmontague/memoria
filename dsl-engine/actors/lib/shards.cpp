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

// What each shard begins with, as a store of its own would.
constexpr uint64_t FIRST_SIZE = 4 << 20;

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
    struct Send {
        uint64_t actor;
        Bytes bytes;
        std::function<void(Expected<void>)> then;
    };
    // From another shard, and that it was taken there.
    struct Link {
        uint64_t from, number, actor;
        Bytes bytes;
    };
    struct Taken {
        std::vector<uint64_t> numbers;
    };
    struct Look {
        uint64_t actor;
        std::function<void(Body&)> fn;
        std::function<void(Expected<void>)> then;
    };
    struct Tell {
        std::function<void(Stats)> then;
    };
    using Task = std::variant<Make, Send, Link, Taken, Look, Tell>;

    struct Worker;
    struct Node {
        uint64_t index;
        std::unique_ptr<Shard> shard;
        Worker* worker{};
        std::vector<Task> inbox;                // under the worker's lock

        // The thread's own.
        std::vector<Link> links;                // till a turn has them
        std::vector<std::function<void(const Error*)>> waiting;     // for the turn's end
        std::set<uint64_t> away;                // what went to other shards and is not taken there
        uint64_t gone_out{};                    // up to here it was handed on
        bool hands{true};                       // more may have gone out: what the store had at the open, or handing it on failed
        std::chrono::steady_clock::time_point not_before{};         // after a turn that failed
        uint64_t failed{};
        std::string why;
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
    std::shared_ptr<store::SharedDevice> device;
    bool fresh{};                               // the device has no stores yet
    std::vector<std::unique_ptr<Node>> nodes;
    std::vector<std::unique_ptr<Worker>> workers;
    std::atomic<uint64_t> next{};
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

    static void refuse(Task& t)
    {
        std::visit([](auto& x) {
            using T = std::remove_cvref_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Tell>) {
                x.then({});
            }
            else if constexpr (requires { x.then(closed()); }) {
                x.then(closed());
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
                n.waiting.push_back([then = std::move(x.then), a = *actor](const Error* e) {
                    then(e ? Expected<uint64_t>(make_error(error_code(*e), "{}", e->message())) : Expected<uint64_t>(a));
                });
            }
            else if constexpr (std::is_same_v<T, Send>) {
                if (auto st = n.shard->send(x.actor, std::move(x.bytes)); !st) {
                    x.then(std::move(st));
                    return;
                }
                n.waiting.push_back([then = std::move(x.then)](const Error* e) {
                    then(e ? Expected<void>(make_error(error_code(*e), "{}", e->message())) : Expected<void>());
                });
            }
            else if constexpr (std::is_same_v<T, Link>) {
                n.links.push_back(std::move(x));
            }
            else if constexpr (std::is_same_v<T, Taken>) {
                for (const uint64_t i: x.numbers) {
                    n.away.erase(i);
                }
                n.shard->taken(n.away.empty() ? n.gone_out : *n.away.begin() - 1);
            }
            else if constexpr (std::is_same_v<T, Look>) {
                x.then(n.shard->look(x.actor, x.fn));
            }
            else {
                x.then({n.shard->stats(), n.failed, n.why});
            }
        }, t);
    }

    bool has_work(const Node& n) const { return n.hands || !n.links.empty() || !n.waiting.empty() || n.shard->busy(); }

    static void failed(Node& n, const Error& e)
    {
        n.failed++;
        n.why = std::string(e.message());
        n.not_before = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    }

    void turn(Node& n, int64_t at)
    {
        Expected<void> st{};
        for (const Link& l: n.links) {
            if (auto r = n.shard->receive(l.from, l.number, l.actor, l.bytes); !r) {
                st = std::unexpected(std::move(r.error()));
                break;
            }
        }
        if (st) {
            if (auto r = n.shard->turn(at); !r) {
                st = std::unexpected(std::move(r.error()));
            }
        }
        for (const auto& then: std::exchange(n.waiting, {})) {
            then(st ? nullptr : &st.error());
        }
        if (!st) {
            // The links' messages are still here, and nobody was told that they were taken.
            failed(n, st.error());
            return;
        }
        std::map<uint64_t, std::vector<uint64_t>> took;
        for (const Link& l: std::exchange(n.links, {})) {
            took[l.from].push_back(l.number);
        }
        for (auto& [from, numbers]: took) {
            post(from, Taken{std::move(numbers)});
        }
        const auto handed = n.shard->outgoing(n.gone_out, [&](const Shard::Out& o) {
            if (o.to == OUTSIDE) {
                out(n.index, o);
            }
            else {
                n.away.insert(o.number);
                post(shard_of(o.to), Link{n.index, o.number, o.to, Bytes(o.bytes.begin(), o.bytes.end())});
            }
            n.gone_out = o.number;
            return true;
        });
        n.hands = !handed;
        if (!handed) {                          // the next turn goes on with it
            failed(n, handed.error());
        }
        n.shard->taken(n.away.empty() ? n.gone_out : *n.away.begin() - 1);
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
                if (const auto t = n->shard->wake()) {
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
                for (Task& t: tasks) {
                    if (stops && !keeps) {
                        refuse(t);
                    }
                    else {
                        take(*n, t);
                    }
                }
                if (!(stops && !keeps) && Clock::now() >= n->not_before) {
                    const int64_t time = now();
                    const auto wake = n->shard->wake();
                    if (has_work(*n) || (wake && *wake <= time)) {
                        turn(*n, time);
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
    Expected<void> begin(Worker& w, const Maker& maker)
    {
        for (Node* const n: w.nodes) {
            Shard::Settings of = settings.shard;
            of.index = n->index;
            of.shards = nodes.size();
            LOGOS_TRY(auto part, fresh ? device->make_part(n->index, FIRST_SIZE) : Expected<store::BlockDevicePtr>(device->part(n->index)));
            LOGOS_TRY(n->shard, Shard::open(std::move(part), fresh, of, maker));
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
            for (Task& t: tasks) {
                refuse(t);
            }
            tasks.clear();
            if (w.keeps && n->shard) {
                if (auto st = n->shard->keep(); !st) {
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
    std::error_code ec;
    fs::create_directories(directory, ec);
    if (ec) {
        return make_error(ErrorCode::IO, "{}: {}", directory, ec.message());
    }
    const auto cpus = usable_cpus();
    const fs::path file = fs::path(directory) / DATA;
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
    const size_t count = !impl->fresh ? impl->device->parts() : settings.shards ? settings.shards : cpus.size() * std::max<size_t>(settings.per_cpu, 1);
    if (count > size_t{1} << SHARD_BITS) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} shards are more than there can be, {}", count, size_t{1} << SHARD_BITS);
    }
    for (size_t i = 0; i < count; i++) {
        impl->nodes.push_back(std::make_unique<Impl::Node>());
        impl->nodes.back()->index = i;
    }
    const size_t threads = std::clamp<size_t>(settings.threads ? settings.threads : cpus.size(), 1, count);
    if (settings.heaps >= 0 && size_t(settings.heaps) + threads > memory::heap_cpus()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} threads want a heap each from {} on, and the process has {}", threads, settings.heaps, memory::heap_cpus());
    }
    if (impl->fresh) {
        LOGOS_TRY(auto base, store::FileDevice::open(file, {.create = true}));
        LOGOS_TRY(impl->device, store::SharedDevice::make(std::move(base), count));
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
        w.thread = std::thread([of = impl.get(), &w, opened, &maker, go] {
            std::optional<memory::CpuBinding> heap;
            if (of->settings.heaps >= 0) {
                heap.emplace(of->settings.heaps + int(w.number), memory::Routing::MALLOC);
            }
            auto st = of->begin(w, maker);
            const bool ok = bool(st);
            (*opened)[w.number].set_value(std::move(st));          // the caller's things are not touched after `go`
            if (go.get() && ok) {
                of->run(w);
            }
            else {
                of->end(w);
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
        st = impl->device->seal();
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

void Shards::send(uint64_t actor, Bytes message, std::function<void(Expected<void>)> then)
{
    if (shard_of(actor) >= impl_->nodes.size()) {
        then(make_error(ErrorCode::NOT_FOUND, "there is no actor {} here", actor));
        return;
    }
    impl_->post(shard_of(actor), Impl::Send{actor, std::move(message), std::move(then)});
}

Expected<uint64_t> Shards::make(std::string_view type)
{
    return Impl::answer<uint64_t>([&](auto then) { make(type, std::move(then)); });
}

Expected<void> Shards::send(uint64_t actor, Bytes message)
{
    return Impl::answer<void>([&](auto then) { send(actor, std::move(message), std::move(then)); });
}

Expected<void> Shards::look(uint64_t actor, std::function<void(Body&)> fn)
{
    if (shard_of(actor) >= impl_->nodes.size()) {
        return make_error(ErrorCode::NOT_FOUND, "there is no actor {} here", actor);
    }
    return Impl::answer<void>([&](auto then) { impl_->post(shard_of(actor), Impl::Look{actor, std::move(fn), std::move(then)}); });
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
    const auto s = impl_->device->stats();
    return {s.barriers, s.flushes};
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
