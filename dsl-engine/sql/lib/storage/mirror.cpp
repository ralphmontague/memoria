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

// The laws of docs/replication-ddl-design.md (section 9) checked by whatever tests run on an
// OLTP store: MEMORIA_SQL_MIRROR makes a second store of each database, which follows the
// first by its commands, and the process ends where the two differ. Builds with assertions
// have it.

#ifndef NDEBUG

#include "follower.hpp"

namespace memoria::sql {

// The follower of one database, in the same thread and process.
struct Mirror final: CommandSink {
    std::unique_ptr<Storage> st;
    std::unique_ptr<Follower> follower;
    uint64_t entries{};      // of the database, when it was compared last
    uint64_t due{};          // entries that may be looked at: a large database is not compared each time
    bool compared{true};     // nothing was committed since
    unsigned commits{};      // since the two changed places

    // Of a transaction, whatever it is, so many entries are looked at on average.
    static constexpr uint64_t Compared = 5000;
    // Small, and no multiple of anything: commands are cut everywhere.
    size_t piece_bytes() const noexcept override { return 1009; }

    [[noreturn]] void fail(std::string_view what) const
    {
        std::fprintf(stderr, "the transaction: %.20000s\n", follower->trace().c_str());
        terminate(std::format("RD1: {}", what).c_str());
    }

    Expected<void> piece(Storage& from, std::span<const uint8_t> bytes, bool last) override
    {
        if (auto r = follower->piece(bytes, last); !r) fail(to_string(r.error()));
        if (last) {
            due += Compared;
            compared = due >= entries;
            if (compared) compare(from);
        }
        return {};
    }
    void compare(Storage& from)
    {
        due = 0;
        auto d = Follower::difference(from, *st, &entries);
        if (!d) fail(to_string(d.error()));
        if (!d->empty()) fail(*d);
    }
    void compare_last(Storage::Impl& m)
    {
        compared = true;
        compare(*m.self);
    }
    void committed() noexcept override
    {
        if (auto r = follower->commit(); !r) fail(to_string(r.error()));
        commits++;
    }
    void dropped() noexcept override { follower->drop(); }

    static std::string_view mode()
    {
        static const char* const m = std::getenv("MEMORIA_SQL_MIRROR");
        return m ? std::string_view(m) : std::string_view();
    }

    static Expected<void> attach(Storage::Impl& m)
    {
        static std::atomic<uint64_t> n{0};
        const char* dir = std::getenv("TMPDIR");
        const std::string path = std::format("{}/memoria-mirror-{}-{}", dir && *dir ? dir : "/tmp", ::getpid(), n++);
        ::unlink(path.c_str());
        LOGOS_TRY_VOID(catch_as_error([&]{
            StackSuspend suspend;
            m.sh->oltp->copy_to(U8String(path));
        }));
        auto x = std::make_unique<Mirror>();
        LOGOS_TRY(x->st, Storage::open(path, StoreKind::oltp));
        auto& sh = *x->st->impl_->sh;
        sh.is_mirror = true;
        sh.oltp_temp = true;   // the file goes with it
        sh.name = m.sh->name;
        x->follower = std::make_unique<Follower>(*x->st);
        m.sh->sink = std::move(x);
        return {};
    }

    // The two stores change places: what was the follower is written by the sessions now
    // (RD5), and what was the leader follows. Both have the same transactions.
    Expected<void> swap(Storage::Impl& m)
    {
        auto& a = *m.sh;
        auto& f = *st->impl_;
        auto& b = *f.sh;
        follower.reset();
        LOGOS_TRY_VOID(m.make_durable());
        LOGOS_TRY_VOID(f.make_durable());
        a.durable_view.reset();
        b.durable_view.reset();
        std::swap(a.host->oltp, b.host->oltp);
        std::swap(a.host->hub, b.host->hub);
        LOGOS_TRY_VOID(catch_as_error([&]{
            a.durable_view = a.open_head();
            b.durable_view = b.open_head();
        }));
        // Each with the catalog that was read from its documents, or made by its statements.
        const auto ca = a.catalog.load(), cb = b.catalog.load();
        auto give = [](Storage::Shared& to, const Catalog& c) {
            auto n = std::make_shared<Catalog>(c);
            n->generation = to.generation.load() + 1;
            const uint64_t g = n->generation;
            to.catalog.store(std::move(n));
            to.generation.store(g);
        };
        give(a, *cb);
        give(b, *ca);
        a.keeper.reset();   // a new leader fills the views' circuit
        LOGOS_TRY(const bool newer, st->refresh());
        (void)newer;
        follower = std::make_unique<Follower>(*st);
        commits = 0;
        return {};
    }
};

namespace storage_impl {

void mirror_begins(Storage::Impl& m)
{
    if (Mirror::mode().empty() || m.sh->sink || m.sh->is_mirror || !m.sh->oltp || m.applying) return;
    if (auto r = Mirror::attach(m); !r) terminate(std::format("RD1: no mirror: {}", to_string(r.error())).c_str());
}

namespace {
bool idle(Storage::Impl& m)
{
    std::lock_guard lk(m.sh->impls_mutex);
    return std::ranges::none_of(m.sh->impls, [](Storage::Impl* x) {
        return x->open() || x->holds_writer || x->pending_head || !x->exports.empty();
    });
}
}   // namespace

void mirror_ends(Storage::Impl& m)
{
    if (!m.on_home()) return;       // the sink is that thread's
    auto* const x = dynamic_cast<Mirror*>(m.sh->sink.get());
    if (!x || x->compared || !idle(m)) return;
    {
        std::lock_guard lk(m.sh->impls_mutex);
        if (m.sh->impls.size() != 1) return;
    }
    // The last session: what the last transactions left.
    x->compare_last(m);
}

void mirror_swaps(Storage::Impl& m)
{
    if (!m.on_home()) return;
    auto* const x = dynamic_cast<Mirror*>(m.sh->sink.get());
    if (!x || Mirror::mode() != "swap" || x->commits < 3 || !idle(m)) return;
    if (auto r = x->swap(m); !r) terminate(std::format("RD5: {}", to_string(r.error())).c_str());
}

}   // namespace storage_impl
}   // namespace memoria::sql

#endif
