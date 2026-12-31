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

// The OLTP store against a model of its content (docs/oltp-store-design.md,
// P8).
//
// The store has one head, the last commit; the model is its content, that of
// the snapshots readers hold open (which later commits don't change, and
// whose blocks the store must not reuse) and that of the last consistency
// point. Writers make the changes of store_model_support.hpp and commit or
// roll back; copy_to() copies the head with and without compaction.
// Asynchronous commits say whether they are consistency points
// (YES or NO: the thresholds of AUTO would make the model guess);
// synchronous ones are AUTO, a consistency point each. The store is closed
// and opened again, and its file is copied while it is open (a crash: the
// copy has the last consistency point). flush_head() makes the head a
// consistency point with and without a writer open (CC1,
// docs/msqld-concurrency-design.md), a crash copy taken under the writer.
//
// After each step the held readers and the head are read in full against
// the model; the store's check() runs every MEMORIA_STORE_CHECK_EVERY steps
// (default 8), and on every copy and reopen: every block the head's
// allocation map holds is reached by a live snapshot or waits in the
// eviction queue, and none is both reached and free.
//
// model.store.oltp.confirmed is the same with commits that are confirmed
// later (docs/confirmed-points-design.md): the model has the commits that
// wait, and confirmations and returns come between the other steps, also
// under an open writer.

#include "store_model_support.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <vector>

namespace memoria::tests::model {
namespace {

// MEMORIA_CACHE_KB: the block cache (256 MiB by default); a small one writes
// blocks back before a consistency point (tests/model/README.md).
SWMRParams cache_params(SWMRParams params) {
    if (uint64_t kb = env_u64("MEMORIA_CACHE_KB", 0)) {
        params.cache_size(kb << 10);
    }
    return params;
}


using OLTPStorePtr = SharedPtr<IOLTPStore<Profile>>;

std::string oltp_path(const std::string& test) {
    std::string name = test;
    for (char& c: name) {
        if (c == '/' || c == ' ' || c == '.') c = '_';
    }
    return (std::filesystem::temp_directory_path() / (name + "-" + std::to_string(::getpid()) + ".oltp")).string();
}

void remove_file(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

using StoreSnapshotID = ApiProfileSnapshotID<Profile>;

struct HeldReader {
    ROSnapshotPtr snp;
    std::string what;
    Content content;
    StoreSnapshotID id{};
};

// A commit that waits to be confirmed.
struct WaitingCommit {
    StoreSnapshotID id;
    Content content;
    bool point{};
};

void check_store(Trace& trace, const OLTPStorePtr& st, const std::string& when)
{
    std::string errors;
    st->check([&](CheckSeverity sev, const U8String& msg) {
        if (sev == CheckSeverity::ERROR && errors.size() < 2000) {
            errors += msg.to_std_string() + "; ";
        }
    });
    trace.expect(errors.empty(), when + ": " + errors);
}

class OLTPModel {
    Trace& trace;
    Rng& rng;
    std::string path;
    OLTPStorePtr store;
    size_t step{};

    Content head;
    // The content of the last consistency point: what a crash keeps.
    Content durable;
    std::vector<HeldReader> held;
    bool async{true};
    uint64_t check_every;

    // Commits are confirmed later. `sure` is the last confirmed one's
    // content, `before` that of the point before the last; none after a
    // return that dropped a point.
    bool apart;
    std::vector<WaitingCommit> waiting;
    Content sure;
    std::optional<Content> before;
    std::vector<StoreSnapshotID> gone;

    // Commits are shown apart from the points (docs/shown-commits-design.md):
    // what a read context sees, and the snapshots that it has.
    bool shows;
    Content shown;
    SharedPtr<IOLTPReadContext<CoreApiProfile>> context;
    std::vector<HeldReader> seen;

public:
    OLTPModel(Trace& t, Rng& r, const std::string& test, bool confirmed_apart = false, bool shown_apart = false):
        trace(t), rng(r), path(oltp_path(test)), apart(confirmed_apart), shows(shown_apart),
        check_every(env_u64("MEMORIA_STORE_CHECK_EVERY", 8))
    {
        remove_file(path);
        store = create_oltp_store(path, params(SWMRParams(env_u64("MEMORIA_STORE_MB", 256))));
    }

    ~OLTPModel()
    {
        close_context();
        held.clear();
        if (store) {
            store->close();
        }
        store.reset();
        remove_file(path);
        remove_file(path + ".copy");
    }

    void run(size_t steps)
    {
        for (size_t c = 0; c < steps; c++)
        {
            if (apart && rng.coin(0.25)) {
                if (rng.coin(0.65)) confirm();
                else go_back();
            }
            if (shows && rng.coin(0.4)) {
                if (rng.coin(0.6)) show();
                else read_apart();
            }
            uint64_t r = rng(100);
            if (r < 66) write();
            else if (r < 78) hold();
            else if (r < 87) release();
            else if (r < 91) reopen();
            else if (r < 94) crash();
            else if (r < 96) copy_to();
            else if (r < 98) flush_head();
            else set_async();

            verify_held();
            verify(store->open(), head, "the head");
            if (apart) {
                verify(value_or_throw(store->open_confirmed()), sure, "the confirmed commit");
                trace.expect(store->unconfirmed() == waiting.size(), "the commits that wait");
            }
            if (check_every && step % check_every == 0) {
                check_store(trace, store, "the store check");
            }
        }
        reopen();

        // Without readers, two commits free every queued block but the
        // last commit's: the first makes a consistency point, the second
        // releases what was queued until then. The last one queues the
        // superblock it replaces and the allocation map nodes its release
        // copied (a path of the map: a few blocks).
        held.clear();
        close_context();
        // The last confirmed commit is held as by a reader: one more. Where
        // contexts have held shown commits more is released at once, and the
        // map's paths that this frees go in two or three steps.
        confirm_all();
        if (shows) show();
        for (int c = 0; c < (shows ? 5 : apart ? 3 : 2); c++) {
            begin("an empty commit, a consistency point");
            StoreSnapshotID id;
            value_or_throw(store->write([&](auto& ctx) {
                ctx.set_consistency_point(ConsistencyPoint::YES);
                id = ctx.snapshot_id();
            }));
            committed(id, true);
            confirm_all();
            if (shows) show();
        }
        trace.expect(store->eviction_queue_blocks() <= 8,
            format_u8("the eviction queue holds {} blocks with no reader", store->eviction_queue_blocks()).to_std_string());
        check_store(trace, store, "the store check at the end");
    }

private:
    SWMRParams params(SWMRParams p) const {
        p = cache_params(p);
        return apart ? p.confirmed_apart().shown_apart(shows) : p;
    }

    void begin(const std::string& what) {
        trace.begin(++step, what);
    }

    // The last point has commits that are not confirmed: no other one can
    // be made.
    bool point_waits() const {
        return std::ranges::any_of(waiting, [](const auto& c) { return c.point; });
    }

    void committed(const StoreSnapshotID& id, bool point)
    {
        if (apart) {
            waiting.push_back({id, head, false});
        }
        if (point) {
            point_made();
        }
    }

    // The head is the last point now.
    void point_made()
    {
        before = std::move(durable);
        durable = head;
        if (!waiting.empty()) {
            waiting.back().point = true;
        }
    }

    void expect_refused(const auto& result, const std::string& what)
    {
        trace.expect(!result.has_value(), what + " is not refused");
        trace.expect(has_error_code(result.error(), ErrorCode::CONFLICT), what + ": " + memoria::to_string(result.error()));
    }

    // flush_head() on whatever the last point is.
    void make_point()
    {
        if (point_waits() && !waiting.back().point) {
            expect_refused(catch_as_error([&]{ store->flush_head(); }), "a point after one that waits");
        }
        else if (store->flush_head()) {
            point_made();
        }
        trace.expect(point_waits() || durable == head, "flush_head() made no point");
    }

    void confirm()
    {
        if (!gone.empty() && rng.coin(0.2)) {
            begin("confirm what was taken back");
            expect_refused(store->confirm(gone[rng(gone.size())]), "a commit that was taken back");
        }
        if (waiting.empty()) return;
        const size_t upto = rng(waiting.size());
        begin(format_u8("confirm {}, {} of {}", waiting[upto].id, upto + 1, waiting.size()).to_std_string());
        value_or_throw(store->confirm(waiting[upto].id));
        sure = waiting[upto].content;
        waiting.erase(waiting.begin(), waiting.begin() + ptrdiff_t(upto + 1));
    }

    // Law SC1: from here on a context sees the last confirmed commit.
    void show()
    {
        begin("show the confirmed commit");
        verify(value_or_throw(store->show()), sure, "what show() returns");
        shown = sure;
    }

    // Law SC2: whatever was committed, made a point of, taken back and freed
    // since. The context has a cache of its own and reads the file.
    void read_apart()
    {
        if (!context) {
            begin("open a read context");
            context = open_oltp_read_context(store->reader_hub(), SWMRParams().cache_size(128 << 10));
        }
        if (seen.size() >= 4) {
            seen.erase(seen.begin() + static_cast<ptrdiff_t>(rng(seen.size())));
            context->release();
        }
        begin("a read context opens what is shown");
        auto snp = context->open();
        seen.push_back(HeldReader{snp, format_u8("seen {}", snp->snapshot_id()).to_std_string(), shown, snp->snapshot_id()});
    }

    void close_context()
    {
        seen.clear();
        context.reset();
    }

    void confirm_all()
    {
        if (waiting.empty()) return;
        begin("confirm all");
        value_or_throw(store->confirm(waiting.back().id));
        sure = waiting.back().content;
        waiting.clear();
    }

    void go_back()
    {
        begin(format_u8("go back over {} commits", waiting.size()).to_std_string());
        auto read = [&](const HeldReader& h) {
            return std::ranges::any_of(waiting, [&](const auto& c) { return c.id == h.id; });
        };
        if (std::ranges::any_of(held, read)) {
            expect_refused(store->go_back(), "a return under a reader");
            if (rng.coin(0.5)) return;
            std::erase_if(held, read);
        }
        trace.expect(value_or_throw(store->go_back()) == !waiting.empty(), "what go_back() says");
        if (point_waits()) {
            durable = std::move(before).value();
            before.reset();
        }
        for (const auto& c: waiting) {
            gone.push_back(c.id);
        }
        waiting.clear();
        head = sure;
    }

    void write()
    {
        begin("begin");
        Content cur = head;
        bool rolled_back = false;
        bool cp = false;
        bool refused = false;
        StoreSnapshotID id;
        auto r = store->write([&](auto& snp) {
            size_t ops = rng.in(1, 8);
            for (size_t c = 0; c < ops; c++) {
                map_operation(trace, rng, snp, cur, [&](const std::string& what) { begin(what); });
                // CC1 (docs/msqld-concurrency-design.md): the head made a
                // consistency point while this writer is open (another
                // session's group commit), and a crash then: the copy
                // opens at the head, without this writer's changes.
                if (rng.coin(0.08)) {
                    begin("flush_head() under an open writer");
                    make_point();
                    if (rng.coin(0.3)) {
                        crash();
                    }
                }
                if (apart && rng.coin(0.08)) {
                    begin("a confirmation under an open writer");
                    confirm();
                    expect_refused(store->go_back(), "a return under an open writer");
                }
            }

            if (rng.coin(0.15)) {
                begin("roll back");
                rolled_back = true;
                snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
                return;
            }

            // A synchronous commit is AUTO: a point where one can be made.
            cp = async ? rng.coin(0.2) : !point_waits();
            refused = cp && point_waits();
            id = snp.snapshot_id();
            begin(format_u8("commit {}{}", snp.snapshot_id(), cp ? ", a consistency point" : "").to_std_string());
            snp.set_consistency_point(async ? (cp ? ConsistencyPoint::YES : ConsistencyPoint::NO) : ConsistencyPoint::AUTO);
        });
        if (rolled_back) {
            return;
        }
        if (refused) {
            expect_refused(r, "a commit with a point after one that waits");
            return;
        }
        value_or_throw(std::move(r));
        head = std::move(cur);
        committed(id, cp);
    }

    void hold()
    {
        if (held.size() >= 6) {
            release();
        }
        begin("hold the head");
        auto snp = store->open();
        held.push_back(HeldReader{snp, format_u8("held {}", snp->snapshot_id()).to_std_string(), head, snp->snapshot_id()});
    }

    void release()
    {
        if (held.empty()) return;
        size_t i = rng(held.size());
        begin("release " + held[i].what);
        held.erase(held.begin() + static_cast<ptrdiff_t>(i));
    }

    void reopen()
    {
        begin("close and open the store");
        held.clear();
        close_context();
        store->close();
        store.reset();
        store = open_oltp_store(path, params(SWMRParams()));
        store->set_async(async);
        if (apart) {
            reopened();
        }
        else {
            // close() makes a consistency point of the head.
            durable = head;
        }
        check_store(trace, store, "the store check after the reopen");
    }

    // The last point is the head: the one close() made, or, when the one
    // there was waits, that. The point before it is confirmed, and the last
    // one waits.
    void reopened()
    {
        const bool lost = point_waits();
        for (const auto& c: waiting) {
            gone.push_back(c.id);
        }
        waiting.clear();
        if (lost) {
            head = durable;
        }
        else {
            // close() makes a point of its own also of a head that is one.
            // One point alone, after a return, may stay so.
            const bool made = head != durable || (store->unconfirmed() &&
                (!before || !snapshot_differences(value_or_throw(store->open_confirmed()), *before, "").empty()));
            if (made) {
                before = std::move(durable);
                durable = head;
            }
        }
        sure = before ? *before : durable;
        if (store->unconfirmed()) {
            const auto id = store->open()->snapshot_id();
            std::erase(gone, id);
            waiting.push_back({id, head, true});
        }
        trace.expect(before.has_value() == !waiting.empty(), "the points after an open");
        shown = sure;
        if (rng.coin(0.5)) {
            confirm_all();
        }
    }

    // A copy of the file while the store has it open: the last consistency
    // point, its queue released by the first commit.
    void crash()
    {
        begin("a crash: open a copy of the file");
        std::string copy = path + ".copy";
        remove_file(copy);
        std::filesystem::copy_file(path, copy);
        {
            auto st = open_oltp_store(copy, params(SWMRParams()));
            check_store(trace, st, "the crash copy: the store check");
            verify(st->open(), durable, "the crash copy: the head");

            const Content* expected = &durable;
            if (apart) {
                expected = before ? &*before : &durable;
                verify(value_or_throw(st->open_confirmed()), *expected, "the crash copy: the confirmed commit");
                trace.expect(value_or_throw(st->go_back()) == before.has_value(), "the crash copy: what go_back() says");
                check_store(trace, st, "the crash copy after a return: the store check");
                verify(st->open(), *expected, "the crash copy after a return: the head");
            }

            value_or_throw(st->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
            check_store(trace, st, "the crash copy after a commit: the store check");
            verify(st->open(), *expected, "the crash copy after a commit: the head");
            st->close();
        }
        remove_file(copy);
    }

    // copy_to(): the head, durable, in a new file, or the last confirmed
    // commit; with compaction the containers are laid anew, without it every
    // block keeps its place.
    void copy_to()
    {
        bool compaction = rng.coin(0.5);
        begin(std::string("copy_to(), ") + (compaction ? "with" : "without") + " compaction");
        std::string copy = path + ".copy";
        remove_file(copy);
        store->copy_to(U8String(copy), compaction);
        {
            const std::string what = std::string("the copy_to() copy") + (compaction ? " with compaction" : "");
            const Content& copied = apart ? sure : head;
            auto st = open_oltp_store(copy, params(SWMRParams()));
            check_store(trace, st, what + ": the store check");
            verify(st->open(), copied, what + ": the head");
            if (apart) {
                if (rng.coin(0.5)) {
                    value_or_throw(st->confirm(st->open()->snapshot_id()));
                }
                else {
                    value_or_throw(st->go_back());
                    check_store(trace, st, what + " after a return: the store check");
                    verify(st->open(), copied, what + " after a return: the head");
                }
                st->close();
                st = open_oltp_store(copy, cache_params(SWMRParams()));
            }

            value_or_throw(st->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
            value_or_throw(st->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
            check_store(trace, st, what + " after two commits: the store check");
            verify(st->open(), copied, what + " after two commits: the head");
            st->close();
        }
        remove_file(copy);
    }

    // CC1: the head made a consistency point with no writer open.
    void flush_head()
    {
        begin("flush_head()");
        make_point();
    }

    void set_async()
    {
        async = !async;
        begin(std::string("set_async(") + (async ? "true" : "false") + ")");
        store->set_async(async);
        if (async) return;
        // flush() makes a point by a commit of its own.
        const bool point = apart ? !waiting.empty() && waiting.back().point : false;
        if (point_waits() && !point) {
            expect_refused(catch_as_error([&]{ store->flush(true); }), "flush() after a point that waits");
            return;
        }
        const auto last = store->open()->snapshot_id();
        store->flush(true);
        const auto id = store->open()->snapshot_id();
        if (id != last) {
            committed(id, true);
        }
        trace.expect(durable == head, "flush() made no point");
    }

    void verify_held()
    {
        for (auto& h: held) {
            verify(h.snp, h.content, h.what);
        }
        for (auto& h: seen) {
            verify(h.snp, h.content, h.what);
        }
    }

    void verify(const ROSnapshotPtr& snp, const Content& content, const std::string& what)
    {
        std::string err = snapshot_differences(snp, content, what);
        if (!err.empty()) {
            trace.fail(err);
        }
    }
};

}

TEST_CASE("model.store.oltp") {
    run_seeds("model.store.oltp", 8301, [&](Trace& trace, Rng& rng) {
        OLTPModel m(trace, rng, "model.store.oltp");
        try {
            m.run(scaled(300));
        }
        catch (const ModelFailure&) {
            throw;
        }
        catch (const std::exception& ex) {
            trace.fail(std::string("an exception: ") + ex.what());
        }
    });
}

TEST_CASE("model.store.oltp.confirmed") {
    run_seeds("model.store.oltp.confirmed", 8317, [&](Trace& trace, Rng& rng) {
        OLTPModel m(trace, rng, "model.store.oltp.confirmed", true);
        try {
            m.run(scaled(300));
        }
        catch (const ModelFailure&) {
            throw;
        }
        catch (const std::exception& ex) {
            trace.fail(std::string("an exception: ") + ex.what());
        }
    });
}

TEST_CASE("model.store.oltp.shown") {
    run_seeds("model.store.oltp.shown", 8329, [&](Trace& trace, Rng& rng) {
        OLTPModel m(trace, rng, "model.store.oltp.shown", true, true);
        try {
            m.run(scaled(300));
        }
        catch (const ModelFailure&) {
            throw;
        }
        catch (const std::exception& ex) {
            trace.fail(std::string("an exception: ") + ex.what());
        }
    });
}

// What the OLTP store refuses, in the user's terms.
TEST_CASE("model.store.oltp.unsupported")
{
    std::string path = oltp_path("oltp_unsupported");
    remove_file(path);
    {
        auto store = create_oltp_store(path, SWMRParams(64));
        store->close();
        CHECK(is_oltp_store(U8String(path)));

        // One header slot is enough to know it, either of them.
        for (int slot = 0; slot < 2; slot++) {
            const std::string other = path + ".slot";
            std::filesystem::copy_file(path, other, std::filesystem::copy_options::overwrite_existing);
            {
                std::fstream f(other, std::ios::in | std::ios::out | std::ios::binary);
                f.seekp(slot * 4096);
                const std::string zeros(4096, '\0');
                f.write(zeros.data(), std::streamsize(zeros.size()));
            }
            CHECK(is_oltp_store(U8String(other)));
            CHECK(is_lite_swmr_store(U8String(other)));
            open_oltp_store(other)->close();
            remove_file(other);
        }

        // Opened as an SWMR store, it keeps its mode: one branch.
        auto swmr = open_lite_swmr_store(path);
        CHECK(!swmr->write("another", [](auto&) {}).has_value());
        swmr->close();
    }
    remove_file(path);

    {
        auto swmr = create_lite_swmr_store(path, SWMRParams(64));
        swmr->close();
        CHECK(!is_oltp_store(U8String(path)));
        CHECK_THROWS(open_oltp_store(path));
    }
    remove_file(path);
}

}

namespace memoria::tests::model {
namespace {

template <typename Snp>
void upsert_keys(Snp& snp, Content& content, uint64_t n, int64_t from, size_t len, int64_t salt = 0)
{
    auto&& ro = find_ops(snp);
    auto ctr = memoria::find<MapT>(ro, ctr_id(n));
    for (size_t c = 0; c < len; c++) {
        int64_t k = from + static_cast<int64_t>(c) * 7;
        ctr->upsert_key(k, k * 3 + salt);
        content[n][k] = k * 3 + salt;
    }
}

void expect_head(const SharedPtr<IOLTPStore<Profile>>& store, const Content& content, const std::string& what)
{
    std::string err = snapshot_differences(store->open(), content, what);
    if (!err.empty()) {
        FAIL(err);
    }
}

}

// The blocks commits replace return to the allocator: thousands of commits
// fit a file that holds a few hundred of their copies, while a reader keeps
// what it reaches and gives it back when it goes.
TEST_CASE("model.store.oltp.reclamation")
{
    std::string path = oltp_path("oltp_reclamation");
    remove_file(path);
    {
        // 16 MiB: 4096 blocks. 3000 commits of a 3-level path and a
        // superblock each would need ~12000 without reclamation. The store
        // must not grow (docs/swmr-file-growth-design.md, G2).
        auto store = create_oltp_store(path, SWMRParams(16).max_file_size(16));
        Content head;
        {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                memoria::create(snp, MapT(), ctr_id(1));
                head[1] = {};
                upsert_keys(snp, head, 1, 0, 20000);
            }));
        }

        for (int c = 0; c < 3000; c++) {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point((c % 100 == 0) ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                upsert_keys(snp, head, 1, (c * 131) % 140000, 3, c);
            }));
        }
        expect_head(store, head, "after 3000 commits");

        // A held reader: what it reaches waits in the queue.
        Content held_content = head;
        auto reader = store->open();
        uint64_t before = store->eviction_queue_blocks();
        for (int c = 0; c < 200; c++) {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                upsert_keys(snp, head, 1, (c * 977) % 140000, 3, c + 5000);
            }));
        }
        CHECK(store->eviction_queue_blocks() > before + 200);
        {
            std::string err = snapshot_differences(reader, held_content, "the held reader");
            if (!err.empty()) {
                FAIL(err);
            }
        }

        reader.reset();
        for (int c = 0; c < 2; c++) {
            value_or_throw(store->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
        }
        // The commit that released the entries replaced the path of the
        // queue's vector: it waits one commit more.
        CHECK(store->eviction_queue_blocks() <= 8 + 3);
        value_or_throw(store->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::YES); }));
        CHECK(store->eviction_queue_blocks() <= 8);

        std::string errors;
        store->check([&](CheckSeverity sev, const U8String& msg) {
            if (sev == CheckSeverity::ERROR) errors += msg.to_std_string() + "; ";
        });
        CHECK(errors.empty());
        INFO(errors);

        store->close();
        store = open_oltp_store(path, cache_params(SWMRParams()));
        expect_head(store, head, "opened again");
        store->close();
    }
    remove_file(path);
}

// P3 (docs/oltp-store-design.md): a block born in a transaction and freed by
// it returns to the pool at once, also one from the pool the head left, whose
// position the head's allocation map has allocated. No such block waits in
// the eviction queue: it holds what a commit replaced in the head only.
TEST_CASE("model.store.oltp.born_and_freed")
{
    std::string path = oltp_path("oltp_born_and_freed");
    remove_file(path);
    {
        auto store = create_oltp_store(path, SWMRParams(16).max_file_size(16));
        Content head;
        value_or_throw(store->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            memoria::create(snp, MapT(), ctr_id(1));
            head[1] = {};
            upsert_keys(snp, head, 1, 0, 100);
        }));

        for (int c = 0; c < 50; c++) {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point((c % 10 == 0) ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                upsert_keys(snp, head, 1, c, 1, c);
                // Some 100 leaves, made and dropped here.
                Content scratch;
                memoria::create(snp, MapT(), ctr_id(2));
                scratch[2] = {};
                upsert_keys(snp, scratch, 2, 0, 20000);
                CHECK(snp.drop_ctr(ctr_id(2)));
            }));
            INFO("commit " << c);
            // The paths of the map, the directory and the allocation map,
            // and the superblock, of the last commits.
            CHECK(store->eviction_queue_blocks() <= 32);
        }

        std::string errors;
        store->check([&](CheckSeverity sev, const U8String& msg) {
            if (sev == CheckSeverity::ERROR) errors += msg.to_std_string() + "; ";
        });
        INFO(errors);
        CHECK(errors.empty());
        expect_head(store, head, "after the dropped containers");
        store->close();
        store = open_oltp_store(path, cache_params(SWMRParams()));
        expect_head(store, head, "opened again");
        store->close();
    }
    remove_file(path);
}

// O7 (docs/oltp-store-design.md): a block born after the last consistency
// point and replaced before the next one is reached by no durable header; it
// waits for the readers and the head only. Commits without consistency points
// keep the queue short, a reader between the consistency point and the head
// keeps what it reaches, and a crash copy opens at the consistency point
// (the refusal of an older snapshot: trim_test.cpp, "QUEUE: young blocks").
TEST_CASE("model.store.oltp.young")
{
    std::string path = oltp_path("oltp_young");
    remove_file(path);
    {
        auto store = create_oltp_store(path, SWMRParams(64));
        Content head;
        {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                memoria::create(snp, MapT(), ctr_id(1));
                head[1] = {};
                upsert_keys(snp, head, 1, 0, 20000);
            }));
        }
        const Content durable = head;

        // No consistency points. The blocks the consistency point reaches
        // wait for the next one; those born after it are free at the next
        // commit, so the queue holds the first and does not grow with the
        // commits.
        auto commits = [&](int from, int to) {
            for (int c = from; c < to; c++) {
                value_or_throw(store->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::NO);
                    upsert_keys(snp, head, 1, (c * 131) % 40000, 3, c);
                }));
            }
        };
        commits(0, 300);
        const uint64_t old_blocks = store->eviction_queue_blocks();
        commits(0, 300);
        CHECK(store->eviction_queue_blocks() < old_blocks + 64);
        expect_head(store, head, "after 600 commits");

        // A reader between the consistency point and the head.
        Content held_content = head;
        auto reader = store->open();
        for (int c = 0; c < 100; c++) {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::NO);
                upsert_keys(snp, head, 1, (c * 977) % 40000, 3, c + 5000);
            }));
        }
        CHECK(store->eviction_queue_blocks() > old_blocks + 100);
        {
            std::string err = snapshot_differences(reader, held_content, "the held reader");
            if (!err.empty()) {
                FAIL(err);
            }
        }
        // Released when it goes.
        const uint64_t held_blocks = store->eviction_queue_blocks();
        reader.reset();
        value_or_throw(store->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::NO); }));
        value_or_throw(store->write([](auto& ctx) { ctx.set_consistency_point(ConsistencyPoint::NO); }));
        CHECK(store->eviction_queue_blocks() + 100 < held_blocks);

        std::string errors;
        store->check([&](CheckSeverity sev, const U8String& msg) {
            if (sev == CheckSeverity::ERROR) errors += msg.to_std_string() + "; ";
        });
        CHECK(errors.empty());
        INFO(errors);

        // A crash now: the copy opens at the consistency point, whose blocks
        // were never released.
        {
            std::string copy = path + ".copy";
            remove_file(copy);
            std::filesystem::copy_file(path, copy);
            auto cs = open_oltp_store(copy);
            std::string err = snapshot_differences(cs->open(), durable, "the crash copy");
            if (!err.empty()) {
                FAIL(err);
            }
            cs->close();
            remove_file(copy);
        }

        store->close();
        store = open_oltp_store(path, cache_params(SWMRParams()));
        expect_head(store, head, "opened again");
        store->close();
    }
    remove_file(path);
}

}

namespace memoria::tests::model {
namespace {

// How the head of a copy of the store's file, what a crash now keeps,
// differs from `expected`: empty when it doesn't.
std::string durable_differences(const std::string& path, const Content& expected)
{
    std::string copy = path + ".copy";
    remove_file(copy);
    std::filesystem::copy_file(path, copy);
    std::string err;
    {
        auto st = open_oltp_store(copy);
        err = snapshot_differences(st->open(), expected, "the copy's head");
        st->close();
    }
    remove_file(copy);
    return err;
}

template <typename Snp>
void upsert_one(Snp& snp, Content& content, int64_t k, int64_t v)
{
    auto&& ro = find_ops(snp);
    memoria::find<MapT>(ro, ctr_id(1))->upsert_key(k, v);
    content[1][k] = v;
}

}

// docs/oltp-eviction-queue-design.md, in the store: a reader holds a long
// queue while the store grows (the counters run is replaced), a crash at any
// time keeps the last consistency point and its queue, and when the reader
// goes the queue is released in portions (E5), at once in a store at its
// bound.
TEST_CASE("model.store.oltp.long_queue")
{
    const bool bounded = GENERATE(false, true);
    INFO("bounded " << bounded);
    std::string path = oltp_path(bounded ? "oltp_long_queue_bounded" : "oltp_long_queue");
    remove_file(path);
    {
        // Bounded: the file has its full size from the start.
        auto store = create_oltp_store(path, bounded ? SWMRParams(256).max_file_size(256) : SWMRParams(16));
        Content head;
        value_or_throw(store->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            memoria::create(snp, MapT(), ctr_id(1));
            head[1] = {};
            upsert_keys(snp, head, 1, 0, 100000);
        }));

        auto check = [&](const std::string& when) {
            std::string errors;
            store->check([&](CheckSeverity sev, const U8String& msg) {
                if (sev == CheckSeverity::ERROR && errors.size() < 2000) errors += msg.to_std_string() + "; ";
            });
            INFO(when << ": " << errors);
            CHECK(errors.empty());
        };

        Content held_content = head;
        Content durable = head;
        auto reader = store->open();
        // Every third commit is no consistency point: young entries too.
        for (int c = 0; store->eviction_queue_blocks() < 14000; c++) {
            REQUIRE(c < 5000);
            const bool cp = c % 3 != 2;
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(cp ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                for (int k = 0; k < 20; k++) {
                    upsert_keys(snp, head, 1, (c * 7919 + k * 4999) % 100000, 1, c);
                }
            }));
            if (cp) durable = head;
            if (c % 150 == 0) {
                const std::string err = durable_differences(path, durable);
                INFO("a crash after commit " << c << ": " << err);
                REQUIRE(err.empty());
            }
        }
        check("the reader held");
        {
            std::string err = snapshot_differences(reader, held_content, "the held reader");
            INFO(err);
            CHECK(err.empty());
        }

        const uint64_t waiting = store->eviction_queue_blocks();
        reader.reset();
        uint64_t most = 0;
        int commits = 0;
        for (uint64_t before = waiting; before > 64; commits++) {
            REQUIRE(commits < 40);
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                upsert_keys(snp, head, 1, commits, 1, commits);
            }));
            const uint64_t after = store->eviction_queue_blocks();
            most = std::max(most, before > after ? before - after : 0);
            before = after;
            if (commits % 3 == 0) {
                const std::string err = durable_differences(path, head);
                INFO("a crash while the queue drains, commit " << commits << ": " << err);
                REQUIRE(err.empty());
            }
        }
        INFO("the most released by a commit: " << most << " of " << waiting << ", commits: " << commits);
        if (bounded) {
            CHECK(most > 13000);
        }
        else {
            // The portion, and the rest of the entry that reaches it.
            CHECK(most < 4096 + 1024);
        }
        check("the queue drained");
        store->close();

        store = open_oltp_store(path, cache_params(SWMRParams()));
        expect_head(store, head, "opened again");
        check("opened again");
        store->close();
    }
    remove_file(path);
}

// Asynchronous AUTO commits are consistency points by SWMR's thresholds:
// commits since the last one, blocks allocated, time; synchronous ones
// always.
TEST_CASE("model.store.oltp.thresholds")
{
    std::string path = oltp_path("oltp_thresholds");
    remove_file(path);
    {
        auto store = create_oltp_store(path, SWMRParams(64));
        Content head;
        value_or_throw(store->write([&](auto& snp) {
            memoria::create(snp, MapT(), ctr_id(1));
            head[1] = {};
            upsert_keys(snp, head, 1, 0, 1000);
        }));
        store->flush(true);

        store->set_cp_timeout(-1);
        store->set_cp_allocation_threshold(1ull << 40);
        store->set_cp_snapshot_threshold(4);

        SECTION("commits") {
            Content at_cp = head;
            for (int c = 1; c <= 10; c++) {
                value_or_throw(store->write([&](auto& snp) { upsert_one(snp, head, 1000000 + c, c); }));
                if (c % 4 == 0) {
                    at_cp = head;
                }
                INFO("after commit " << c);
                CHECK(durable_differences(path, at_cp) == "");
            }
        }

        SECTION("blocks") {
            store->set_cp_snapshot_threshold(1ull << 40);
            store->set_cp_allocation_threshold(200);
            Content at_cp = head;
            value_or_throw(store->write([&](auto& snp) { upsert_one(snp, head, 2000000, 1); }));
            CHECK(durable_differences(path, at_cp) == "");
            // 30,000 keys: far more than 200 blocks.
            value_or_throw(store->write([&](auto& snp) { upsert_keys(snp, head, 1, 3000000, 30000, 5); }));
            CHECK(durable_differences(path, head) == "");
        }

        SECTION("time") {
            store->set_cp_snapshot_threshold(1ull << 40);
            store->set_cp_timeout(0);
            value_or_throw(store->write([&](auto& snp) { upsert_one(snp, head, 4000000, 1); }));
            CHECK(durable_differences(path, head) == "");
        }

        SECTION("synchronous") {
            store->set_cp_snapshot_threshold(1ull << 40);
            store->set_async(false);
            CHECK_FALSE(store->is_async());
            for (int c = 1; c <= 3; c++) {
                value_or_throw(store->write([&](auto& snp) { upsert_one(snp, head, 5000000 + c, c); }));
                CHECK(durable_differences(path, head) == "");
            }
        }

        SECTION("write() rolls back on a throw") {
            Content before = head;
            CHECK_THROWS(value_or_throw(store->write([&](auto& snp) {
                Content scratch = head;
                upsert_one(snp, scratch, 6000000, 1);
                throw std::runtime_error("the update fails");
            })));
            std::string err = snapshot_differences(store->open(), before, "after the failed write()");
            CHECK(err.empty());
            INFO(err);
            value_or_throw(store->write([&](auto& snp) { upsert_one(snp, head, 6000001, 1); }));
            err = snapshot_differences(store->open(), head, "after the next write()");
            CHECK(err.empty());
        }

        store->close();
    }
    remove_file(path);
    remove_file(path + ".copy");
}

}
