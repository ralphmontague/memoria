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

// The log's list, EntryLog (docs/log-list-design.md): the laws LL1 to LL7.

#include <memoria/store/internal/writer.hpp>
#include <memoria/api/entry_log/entry_log_api.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/introspect/store/registry.hpp>
#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>
#include <memoria/containers/entry_log/entry_log_impl.hpp>

#include "power_cut_disk.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <deque>
#include <filesystem>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <malloc.h>
#include <unistd.h>

using namespace memoria;
using test::Disk;
using test::DiskDevice;
using test::Raw;

namespace {

namespace writer = ::memoria::store::internal;

using CtrID  = ApiProfileCtrID<CoreApiProfile>;
using StoreP = SharedPtr<IOLTPStore<CoreApiProfile>>;
using Log    = ICtrApi<EntryLog, CoreApiProfile>;
using LogP   = CtrSharedPtr<const Log>;
using LogBlock = entry_log::Block<CowLiteProfile>;

constexpr uint64_t MB = 1ull << 20;

CtrID log_id(uint64_t n = 0) {
    UID256 id(0x10610000000000a1ull, 0x10610000000000a1ull, 0x10610000000000a1ull, 0x10610000000000a1ull + (n << 8));
    id.set_type(UID256::Type::TYPE1);
    return id;
}

// The log as a plain sequence.
struct Model {
    struct Entry {
        uint64_t term{}, txn{};
        uint8_t kind{}, flags{};
        std::vector<uint8_t> data;
        bool operator==(const Entry&) const = default;
    };
    uint64_t begin{1}, begin_term{};
    std::deque<Entry> entries;

    uint64_t end() const { return begin + entries.size(); }
    uint64_t term(uint64_t index) const { return index < begin ? begin_term : entries[index - begin].term; }

    std::vector<LogTransaction> open() const
    {
        std::vector<LogTransaction> out;
        for (uint64_t i = begin; i < end(); i++) {
            const Entry& e = entries[i - begin];
            auto it = std::ranges::find(out, e.txn, &LogTransaction::txn);
            if (e.flags & LogFlags::MORE) {
                if (it == out.end()) out.push_back({e.txn, i});
            }
            else if (it != out.end()) out.erase(it);
        }
        return out;
    }

    void drop_before(uint64_t index)
    {
        begin_term = term(index - 1);
        entries.erase(entries.begin(), entries.begin() + std::ptrdiff_t(index - begin));
        begin = index;
    }
    void drop_from(uint64_t index) { entries.resize(index - begin); }

    bool operator==(const Model&) const = default;
};

std::vector<LogRecord> records(const std::vector<Model::Entry>& entries)
{
    std::vector<LogRecord> out;
    for (const auto& e: entries) out.push_back({e.term, e.data, e.txn, e.kind, e.flags});
    return out;
}

Model::Entry entry(uint64_t n, size_t size, uint64_t term = 1)
{
    Model::Entry e{term, 0, uint8_t(n), 0, std::vector<uint8_t>(size)};
    for (size_t c = 0; c < size; c++) e.data[c] = uint8_t(n * 31 + c * 7 + c / 251);
    return e;
}

template <typename P>
Model read(const P& log)
{
    Model m;
    m.begin = value_or_throw(log->begin());
    m.begin_term = m.begin ? value_or_throw(log->term(m.begin - 1)) : 0;
    uint64_t next = m.begin;
    value_or_throw(log->read(m.begin, [&](const LogEntry& e, std::span<const uint8_t> data) {
        REQUIRE(e.index == next++);
        REQUIRE(e.size == data.size());
        m.entries.push_back({e.term, e.txn, e.kind, e.flags, {data.begin(), data.end()}});
        return true;
    }));
    REQUIRE(m.end() == value_or_throw(log->end()));
    // The pieces: each entry's from its first byte to its last one, in their
    // order, and none is empty but that of an entry without data.
    next = m.begin;
    uint64_t left = 0;
    value_or_throw(log->read_pieces(m.begin, [&](const LogEntry& e, uint64_t at, std::span<const uint8_t> piece) {
        if (!left) {
            REQUIRE(e.index == next++);
            left = e.size;
        }
        REQUIRE(e.index + 1 == next);
        REQUIRE(at == e.size - left);
        REQUIRE((!piece.empty() || e.size == 0));
        left -= piece.size();
        return true;
    }));
    REQUIRE(left == 0);
    REQUIRE(next == m.end());
    return m;
}

LogP open_log(const StoreP& st, const CtrID& id = log_id()) {
    auto snp = st->open();
    return find<EntryLog>(snp, id);
}

std::string check(const StoreP& st)
{
    std::string errors;
    st->check([&](CheckSeverity sev, const U8String& msg) {
        if (sev == CheckSeverity::ERROR) errors += msg.to_std_string() + "; ";
    });
    return errors;
}

StoreP open_store(Disk& disk, const SWMRParams& params = SWMRParams()) {
    return open_oltp_store(std::make_unique<DiskDevice>(disk), params);
}

StoreP create_store(Disk& disk, const SWMRParams& params = SWMRParams())
{
    introspect::store::init_memoria();
    auto st = create_oltp_store(std::make_unique<DiskDevice>(disk), params);
    value_or_throw(st->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        create(snp, EntryLog(), log_id());
    }));
    return st;
}

template <typename Fn>
void change(const StoreP& st, Fn&& fn, ConsistencyPoint cp = ConsistencyPoint::YES)
{
    value_or_throw(st->write([&](auto& snp) {
        snp.set_consistency_point(cp);
        auto log = find<EntryLog>(snp, log_id());
        fn(log);
    }));
}

template <typename T>
bool fails(const Expected<T>& r, ErrorCode code, const char* text = "")
{
    if (r) return false;
    INFO(r.error().message());
    CHECK(std::string(r.error().message()).find(text) != std::string::npos);
    return has_error_code(r.error(), code);
}

// A table made by an open, not one that went along.
LogTable fresh_table(const StoreP& st) { return value_or_throw(open_log(st)->table()); }

// Entries of all sizes, transactions in pieces among them.
struct Maker {
    std::mt19937_64 rnd;
    uint64_t n{}, term{1}, txn{};
    uint64_t large{200000};

    uint64_t up_to(uint64_t k) { return rnd() % (k + 1); }

    std::vector<Model::Entry> batch(const Model& now)
    {
        const uint64_t count = rnd() % 8 == 0 ? 1 + up_to(300) : 1 + up_to(5);
        auto open = now.open();
        std::vector<Model::Entry> out;
        for (uint64_t c = 0; c < count; c++)
        {
            const uint64_t kind = rnd() % 100;
            size_t size = kind < 60 ? up_to(200) : kind < 90 ? up_to(3000) : kind < 98 ? up_to(20000) : up_to(large);
            if (count > 20) size %= 300;
            if (rnd() % 20 == 0) size = 0;
            term += rnd() % 30 == 0;
            Model::Entry e = entry(++n, size, term);
            if (rnd() % 3 == 0)
            {
                if (open.size() < 3 && rnd() % 2) {
                    e.txn = ++txn;
                    if (rnd() % 4) {
                        e.flags = LogFlags::MORE;
                        open.push_back({e.txn, 0});
                    }
                }
                else if (!open.empty()) {
                    const size_t which = rnd() % open.size();
                    e.txn = open[which].txn;
                    const uint64_t what = rnd() % 5;
                    e.flags = what < 2 ? LogFlags::MORE : what == 2 ? LogFlags::CANCEL : 0;
                    if (what >= 2) open.erase(open.begin() + std::ptrdiff_t(which));
                }
            }
            out.push_back(std::move(e));
        }
        return out;
    }
};

// One random change of the log and of its model.
template <typename L>
void random_change(L& log, Model& model, Maker& make)
{
    const uint64_t what = make.rnd() % 100;
    if (what < 60 || model.entries.empty()) {
        auto batch = make.batch(model);
        const uint64_t at = value_or_throw(log->append(records(batch)));
        REQUIRE(at == model.end());
        for (auto& e: batch) model.entries.push_back(std::move(e));
    }
    else if (what < 82) {
        const auto open = model.open();
        const uint64_t limit = open.empty() ? model.end() : open.front().first;
        const uint64_t to = model.begin + make.up_to(limit - model.begin);
        value_or_throw(log->drop_before(to));
        if (to > model.begin) model.drop_before(to);
        if (limit < model.end()) {
            REQUIRE(fails(log->drop_before(limit + 1), ErrorCode::CONFLICT, "which is open"));
        }
    }
    else if (what < 98) {
        const uint64_t back = make.rnd() % 4 ? std::min<uint64_t>(model.entries.size(), 20) : model.entries.size();
        const uint64_t to = model.end() - make.up_to(back);
        value_or_throw(log->drop_from(to));
        model.drop_from(to);
    }
    else {
        const uint64_t next = 1 + make.rnd() % 1000000;
        value_or_throw(log->restart(next, make.term));
        model = Model{next, make.term, {}};
    }
}

// LL1, LL2, LL3, LL6.
void random_run(uint64_t seed, const SWMRParams& params, int32_t block_size, int commits)
{
    INFO("seed " << seed);
    Disk disk(Raw(2 * MB, 0));
    auto st = create_store(disk, params);
    Maker make{.rnd = std::mt19937_64(seed)};
    Model model;
    LogTable table = fresh_table(st);
    std::deque<std::pair<LogP, Model>> readers;

    for (int c = 0; c < commits; c++)
    {
        INFO("commit " << c);
        const bool with_table = make.rnd() % 4 != 0;
        const bool roll_back = make.rnd() % 6 == 0;
        Model next = model;
        LogTable next_table;
        {
            auto snp = writer::begin(*st);
            auto log = find<EntryLog>(snp, log_id());
            log->set_new_block_size(block_size);
            if (with_table) value_or_throw(log->use_table(table));
            for (uint64_t k = 0, n = 1 + make.up_to(4); k < n; k++) {
                random_change(log, next, make);
                if (make.rnd() % 4 == 0) REQUIRE(read(log) == next);
            }
            next_table = value_or_throw(log->table());
            REQUIRE(next_table.open == next.open());
            log = decltype(log){};
            if (roll_back) {
                writer::rollback(snp);
            }
            else {
                writer::commit(snp, make.rnd() % 2 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
            }
        }
        if (!roll_back) {
            model = std::move(next);
            table = std::move(next_table);
        }

        REQUIRE(table == fresh_table(st));                              // LL6
        auto log = open_log(st);
        value_or_throw(log->use_table(table));
        REQUIRE(read(log) == model);                                    // LL1
        for (int k = 0; k < 3; k++) {
            const uint64_t at = model.begin + make.up_to(model.entries.size());
            REQUIRE(value_or_throw(log->term(at - 1)) == model.term(at - 1));
            uint64_t n = 0;
            value_or_throw(log->read(at, [&](const LogEntry& e, std::span<const uint8_t> data) {
                const auto& m = model.entries[at + n - model.begin];
                REQUIRE((e.index == at + n && std::ranges::equal(data, m.data)));
                return ++n < 3;
            }));
            REQUIRE(n == std::min<uint64_t>(3, model.end() - at));
        }
        if (make.rnd() % 3 == 0) {
            readers.emplace_back(log, model);
            if (readers.size() > 5) readers.pop_front();
        }
        if (c % 10 == 0) {
            for (auto& [reader, seen]: readers) REQUIRE(read(reader) == seen);      // LL2
            REQUIRE(check(st) == "");                                               // LL3
        }
        if (c % 25 == 24) {
            readers.clear();
            log = decltype(log){};
            st->close();
            st = open_store(disk, params);
            REQUIRE(read(open_log(st)) == model);
            REQUIRE(table == fresh_table(st));
        }
    }
    readers.clear();
    REQUIRE(check(st) == "");
    st->close();
}

// The blocks of the log in the store's image: positions, from the first.
std::vector<uint64_t> block_positions(const LogTable& table)
{
    std::vector<uint64_t> out;
    for (uint64_t n = table.begin_number; n <= table.newest_number(); n++) {
        const auto id = std::bit_cast<ProfileBlockID<CowLiteProfile>>(table.row(n).block);
        out.push_back(id.value().value() * 4096);
    }
    return out;
}

}

TEST_CASE("entry log: as a plain sequence", "[store][oltp][entry-log]")
{
    for (uint64_t seed = 1; seed <= 60; seed++) random_run(seed, SWMRParams(), 1 << 20, 100);
}

// Many blocks, more than the rows of one and the chunks of a table.
TEST_CASE("entry log: as a plain sequence in small blocks", "[store][oltp][entry-log]")
{
    for (uint64_t seed = 101; seed <= 160; seed++) random_run(seed, SWMRParams(), 4096, 100);
}

TEST_CASE("entry log: as a plain sequence with no cache", "[store][oltp][entry-log]")
{
    for (uint64_t seed = 201; seed <= 220; seed++) random_run(seed, SWMRParams().cache_size(0), 4096, 80);
}

TEST_CASE("entry log: thousands of blocks", "[store][oltp][entry-log]")
{
    Disk disk(Raw(2 * MB, 0));
    auto st = create_store(disk);
    Model model;
    LogTable table = fresh_table(st);
    const auto fill = [&](uint64_t blocks) {
        change(st, [&](auto& log) {
            log->set_new_block_size(8192);
            value_or_throw(log->use_table(table));
            for (uint64_t c = 0; c < blocks; c++) {
                auto e = entry(model.end(), 3000 + c % 900);
                value_or_throw(log->append(LogRecord{e.term, e.data, e.txn, e.kind, e.flags}));
                model.entries.push_back(std::move(e));
            }
            table = value_or_throw(log->table());
        });
    };
    fill(2500);
    CHECK(table.blocks() > 2200);
    CHECK(table == fresh_table(st));
    CHECK(read(open_log(st)) == model);

    // Each table stays as it is while another goes on from the same rows.
    const LogTable before = table;
    const Model model_before = model;
    auto reader = open_log(st);
    value_or_throw(reader->use_table(before));
    for (uint64_t cut: {model.end() - 1500, model.end() - 1479, model.begin + 1023, model.begin + 5})
    {
        change(st, [&](auto& log) {
            value_or_throw(log->use_table(table));
            value_or_throw(log->drop_from(cut));
            table = value_or_throw(log->table());
        });
        model.drop_from(cut);
        CHECK(table == fresh_table(st));
        fill(40);
        CHECK(table == fresh_table(st));
        CHECK(read(open_log(st)) == model);
    }
    CHECK(read(reader) == model_before);
    fill(2500);
    for (uint64_t first: {model.begin + 1100, model.begin + 1500, model.end() - 3, model.end()})
    {
        change(st, [&](auto& log) {
            value_or_throw(log->use_table(table));
            value_or_throw(log->drop_before(first));
            table = value_or_throw(log->table());
        });
        model.drop_before(first);
        CHECK(table == fresh_table(st));
        CHECK(read(open_log(st)) == model);
    }
    CHECK(table.blocks() <= 2);
    fill(3);
    CHECK(read(open_log(st)) == model);
    reader = decltype(reader){};
    CHECK(check(st) == "");
    st->close();
}

// An entry far larger than the cache, and a commit of many blocks.
TEST_CASE("entry log: an entry larger than the cache", "[store][oltp][entry-log]")
{
    Disk disk(Raw(2 * MB, 0));
    auto st = create_store(disk, SWMRParams().cache_size(4 * MB));
    Model model;
    model.entries = {entry(1, 10), entry(2, 24 * MB + 13), entry(3, 0), entry(4, 5 * MB)};
    const std::vector<Model::Entry> batch(model.entries.begin(), model.entries.end());
    change(st, [&](auto& log) { value_or_throw(log->append(records(batch))); });
    CHECK(read(open_log(st)) == model);
    CHECK(value_or_throw(open_log(st)->term(2)) == 1);
    CHECK(fresh_table(st).blocks() < 40);
    CHECK(check(st) == "");
    st->close();
    st = open_store(disk);
    CHECK(read(open_log(st)) == model);
    change(st, [&](auto& log) { value_or_throw(log->drop_from(2)); });
    model.drop_from(2);
    CHECK(read(open_log(st)) == model);
    CHECK(check(st) == "");
    st->close();
}

// LL4: whatever a power cut leaves, the log is the one before the commit or
// the one after it.
TEST_CASE("entry log: a cut at every operation", "[store][oltp][entry-log]")
{
    ::mallopt(M_MMAP_THRESHOLD, 1 << 30);
    for (uint32_t run = 0; run < 16; run++)
    {
        const bool one_flush = run % 2 == 0;
        INFO("run " << run);
        const SWMRParams params = SWMRParams().single_flush(one_flush);
        Disk base(Raw(2 * MB, 0));
        Model start;
        {
            auto st = create_store(base, params);
            Maker make{.rnd = std::mt19937_64(500 + run / 2)};
            for (int c = 0; c < 12; c++) {
                change(st, [&](auto& log) {
                    log->set_new_block_size(8192);
                    auto batch = make.batch(start);
                    for (auto& e: batch) {
                        // No transaction holds the beginning.
                        e.txn = e.flags = 0;
                    }
                    value_or_throw(log->append(records(batch)));
                    for (auto& e: batch) start.entries.push_back(std::move(e));
                });
            }
            st->close();
        }
        base.pending.clear();
        const Raw image = base.durable;

        std::vector<Model> allowed;
        auto work = [&](const StoreP& st) {
            Maker make{.rnd = std::mt19937_64(600 + run / 2), .n = 1000, .large = 9000};
            Model model = start;
            allowed.assign(1, model);
            for (int c = 0; c < 14; c++)
            {
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::YES);
                    auto log = find<EntryLog>(snp, log_id());
                    log->set_new_block_size(8192);
                    for (uint64_t k = 0; k <= make.rnd() % 2; k++) random_change(log, model, make);
                    allowed.push_back(model);
                }));
                allowed.assign(1, model);
            }
            st->close();
        };

        Disk whole(image);
        work(open_store(whole, params));
        const uint64_t total = whole.operations;
        std::mt19937 rnd(9 + run);
        size_t before = 0, opened = 0;
        for (uint64_t k = 1; k <= total; k++)
        {
            Disk disk(image);
            disk.cut_at = k;
            allowed.assign(1, start);
            try { work(open_store(disk, params)); }
            catch (const std::exception&) {}
            REQUIRE(disk.cut);
            for (int c = 0; c < 6; c++)
            {
                INFO("one flush " << one_flush << ", cut at " << k << " of " << total << ", case " << c);
                std::vector<char> kept(disk.pending.size(), c != 0);
                if (c > 1) for (char& f: kept) f = rnd() % 4 != 0;
                Disk again(disk.after(kept));
                auto st = open_store(again, params);
                const Model found = read(open_log(st));
                REQUIRE(std::ranges::find(allowed, found) != allowed.end());
                before += found == allowed.front();
                opened++;
                if (c < 2) CHECK(check(st) == "");
                st->close();
            }
        }
        CHECK(opened > 300);
        CHECK(before > opened / 2);
        CHECK(before < opened);
    }
}

// LL5: one bit of a block, and the entries of the others stay readable.
TEST_CASE("entry log: a damaged block shows", "[store][oltp][entry-log]")
{
    Disk disk(Raw(2 * MB, 0));
    Model model;
    std::vector<uint64_t> positions;
    LogTable table;
    {
        auto st = create_store(disk);
        for (int c = 0; c < 45; c++) {
            change(st, [&](auto& log) {
                auto e = entry(c, 3500);
                value_or_throw(log->append(LogRecord{e.term, e.data, e.txn, e.kind, e.flags}));
                model.entries.push_back(std::move(e));
            });
        }
        table = fresh_table(st);
        positions = block_positions(table);
        st->close();
    }
    REQUIRE(positions.size() == 45);
    std::mt19937 rnd(4);
    for (size_t b = 0; b + 1 < positions.size(); b++)
    {
        INFO("block " << b);
        Disk damaged(disk.durable);
        damaged.now[positions[b] + rnd() % 4096] ^= uint8_t(1 << rnd() % 8);
        // The header's holes of the seal are no content.
        if (damaged.now == disk.durable) continue;
        auto st = open_store(damaged);
        auto log = open_log(st);
        value_or_throw(log->use_table(table));
        const uint64_t bad = table.row(table.begin_number + b).first;
        uint64_t seen = 0;
        auto r = log->read(model.begin, [&](const LogEntry&, std::span<const uint8_t>) { return ++seen, true; });
        // The bytes left out of the seal (the cache's traits) are the only
        // ones a change of which may not show.
        if (r) {
            CHECK(read(log) == model);
        }
        else {
            CHECK(has_error_code(r.error(), ErrorCode::CORRUPT_DATA));
            CHECK(seen == bad - model.begin);
            CHECK(check(st) != "");
            // Past it.
            const uint64_t after = table.row(table.begin_number + b + 1).first;
            seen = 0;
            value_or_throw(log->read(after, [&](const LogEntry&, std::span<const uint8_t>) { return ++seen, true; }));
            CHECK(seen == model.end() - after);
            // What is before it stays when the rest is cut off.
            Model cut = model;
            cut.drop_from(bad);
            log = decltype(log){};
            change(st, [&](auto& log) {
                value_or_throw(log->use_table(table));
                if (bad == model.begin) {
                    value_or_throw(log->restart(bad, 0));
                }
                else {
                    value_or_throw(log->drop_from(bad));
                }
                CHECK(read(log) == cut);
                value_or_throw(log->append(records({model.entries[bad - model.begin]})));
                cut.entries.push_back(model.entries[bad - model.begin]);
            });
            st->close();
            st = open_store(damaged);
            CHECK(read(open_log(st)) == cut);
        }
        log = decltype(log){};
        st->close();
    }

    // Another version of the block at its place, whole by itself: only the
    // seal in the reference tells.
    {
        Disk other(disk.durable);
        auto* block = reinterpret_cast<LogBlock*>(other.now.data() + positions[5]);
        REQUIRE(block->seal_matches(4096));
        block->bytes()[block->first_head + sizeof(entry_log::Head) + 10] ^= 1;
        block->seal_block(4096);
        auto st = open_store(other);
        auto log = open_log(st);
        auto r = log->read(1, [](const LogEntry&, std::span<const uint8_t>) { return true; });
        CHECK(fails(r, ErrorCode::CORRUPT_DATA));
        log = open_log(st);
        value_or_throw(log->use_table(table));
        r = log->read(1, [](const LogEntry&, std::span<const uint8_t>) { return true; });
        CHECK(fails(r, ErrorCode::CORRUPT_DATA));
        log = decltype(log){};
        st->close();
    }

    // The bytes of another block of the log.
    Disk swapped(disk.durable);
    std::copy_n(disk.durable.begin() + std::ptrdiff_t(positions[3]), 4096, swapped.now.begin() + std::ptrdiff_t(positions[7]));
    auto st = open_store(swapped);
    auto r = open_log(st)->read(1, [](const LogEntry&, std::span<const uint8_t>) { return true; });
    CHECK(fails(r, ErrorCode::CORRUPT_DATA));
    st->close();
}

// LL7.
TEST_CASE("entry log: what a change writes and reads", "[store][oltp][entry-log]")
{
    struct Counting final: store::BlockDevice {
        DiskDevice device;
        uint64_t &reads, &writes, &bytes;
        Counting(Disk& disk, uint64_t& r, uint64_t& w, uint64_t& b): device(disk), reads(r), writes(w), bytes(b) {}
        size_t alignment() const noexcept override { return device.alignment(); }
        uint64_t size() const noexcept override { return device.size(); }
        std::string describe() const override { return "counting"; }
        Expected<void> read(uint64_t pos, std::span<uint8_t> out) override { reads++; return device.read(pos, out); }
        Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override {
            writes++; bytes += in.size(); return device.write(pos, in);
        }
        Expected<void> barrier() override { return device.barrier(); }
        Expected<void> grow(uint64_t size) override { return device.grow(size); }
    };
    Disk disk(Raw(2 * MB, 0));
    create_store(disk)->close();
    uint64_t reads = 0, writes = 0, bytes = 0;
    auto st = open_oltp_store(std::make_unique<Counting>(disk, reads, writes, bytes), SWMRParams());
    auto small = entry(1, 100);
    const std::vector<LogRecord> batch(10, LogRecord{1, small.data});
    for (int c = 0; c < 20; c++) {
        change(st, [&](auto& log) { value_or_throw(log->append(batch)); });
    }
    // The list's block, the snapshot's superblock, the header.
    bytes = 0;
    change(st, [&](auto& log) { value_or_throw(log->append(batch)); });
    CHECK(bytes == 3 * 4096);
    bytes = 0;
    change(st, [&](auto& log) {
        value_or_throw(log->append(batch));
        value_or_throw(log->drop_before(11));
    });
    CHECK(bytes == 3 * 4096);

    // 2000 blocks go, and none of them is read.
    LogTable table;
    change(st, [&](auto& log) {
        log->set_new_block_size(8192);
        auto e = entry(1, 3800);
        for (int c = 0; c < 2000; c++) value_or_throw(log->append(LogRecord{1, e.data}));
        table = value_or_throw(log->table());
    });
    st->close();
    st = open_oltp_store(std::make_unique<Counting>(disk, reads, writes, bytes), SWMRParams());
    REQUIRE(table.blocks() > 1900);
    // The table: the blocks with rows, and up to 31 before the first of them.
    reads = 0;
    CHECK(value_or_throw(open_log(st)->table()) == table);
    CHECK(reads < 31 + table.blocks() / 32 + 10);
    const uint64_t before = reads;
    change(st, [&](auto& log) {
        value_or_throw(log->use_table(table));
        value_or_throw(log->drop_before(table.end));
    });
    CHECK(reads - before < 20);
    st->close();
    CHECK(check(open_store(disk)) == "");
}

TEST_CASE("entry log: transactions in pieces", "[store][oltp][entry-log]")
{
    Disk disk(Raw(2 * MB, 0));
    auto st = create_store(disk);
    const std::vector<uint8_t> data(1000, 7);
    auto piece = [&](uint64_t txn, uint8_t flags) { return LogRecord{1, data, txn, 0, flags}; };
    change(st, [&](auto& log) {
        CHECK(value_or_throw(log->append(piece(0, 0))) == 1);
        CHECK(value_or_throw(log->append(piece(5, LogFlags::MORE))) == 2);
        CHECK(value_or_throw(log->append(piece(6, LogFlags::MORE))) == 3);
        CHECK(value_or_throw(log->append(piece(5, LogFlags::MORE))) == 4);
        CHECK(value_or_throw(log->append(piece(7, 0))) == 5);       // in one piece

        CHECK(fails(log->append(piece(8, LogFlags::CANCEL)), ErrorCode::INVALID_ARGUMENT, "it is not open"));
        CHECK(fails(log->append(piece(0, LogFlags::MORE)), ErrorCode::INVALID_ARGUMENT, "for the entries of a transaction"));
        CHECK(fails(log->append(piece(5, LogFlags::MORE | LogFlags::CANCEL)), ErrorCode::INVALID_ARGUMENT, "are apart"));
        // Refused whole.
        const std::vector<LogRecord> half{piece(0, 0), piece(8, LogFlags::CANCEL)};
        CHECK(fails(log->append(half), ErrorCode::INVALID_ARGUMENT));
        CHECK(value_or_throw(log->end()) == 6);
        CHECK(value_or_throw(log->open_transactions()) == std::vector<LogTransaction>{{5, 2}, {6, 3}});
        CHECK(fails(log->drop_before(3), ErrorCode::CONFLICT, "entry 2 is of transaction 5"));
        value_or_throw(log->drop_before(2));
    });
    // A new leader cancels what it finds open.
    st->close();
    st = open_store(disk);
    change(st, [&](auto& log) {
        for (const auto& t: value_or_throw(log->open_transactions())) {
            value_or_throw(log->append(LogRecord{2, {}, t.txn, 0, LogFlags::CANCEL}));
        }
        CHECK(value_or_throw(log->open_transactions()).empty());
        value_or_throw(log->drop_before(value_or_throw(log->end())));
    });
    CHECK(value_or_throw(open_log(st)->begin()) == 8);
    CHECK(value_or_throw(open_log(st)->term(7)) == 2);
    CHECK(check(st) == "");
    st->close();
}

TEST_CASE("entry log: what is refused", "[store][oltp][entry-log]")
{
    Disk disk(Raw(2 * MB, 0));
    auto st = create_store(disk);
    const std::vector<uint8_t> data(10, 7);
    LogTable old = fresh_table(st);
    change(st, [&](auto& log) {
        for (int c = 0; c < 5; c++) value_or_throw(log->append(LogRecord{1, data}));
        value_or_throw(log->drop_before(3));
        CHECK(fails(log->drop_before(2), ErrorCode::INVALID_ARGUMENT, "it has the entries 3 to 5, not 2"));
        CHECK(fails(log->drop_before(7), ErrorCode::INVALID_ARGUMENT));
        CHECK(fails(log->drop_from(2), ErrorCode::INVALID_ARGUMENT));
        CHECK(fails(log->drop_from(7), ErrorCode::INVALID_ARGUMENT));
        CHECK(fails(log->restart(0, 1), ErrorCode::INVALID_ARGUMENT));
        CHECK(fails(log->term(1), ErrorCode::INVALID_ARGUMENT));
        CHECK(fails(log->term(6), ErrorCode::INVALID_ARGUMENT));
        CHECK(fails(log->use_table(old), ErrorCode::INVALID_ARGUMENT, "another state"));
        CHECK(value_or_throw(log->append(std::span<const LogRecord>{})) == 6);
    });
    auto reader = open_log(st);
    CHECK(fails(reader->use_table(old), ErrorCode::INVALID_ARGUMENT));
    CHECK(fails(reader->read(2, [](const LogEntry&, std::span<const uint8_t>) { return true; }), ErrorCode::INVALID_ARGUMENT));
    CHECK(fails(const_cast<Log&>(*reader).append(LogRecord{1, data}), ErrorCode::REFUSED, "read-only"));
    reader = decltype(reader){};
    st->close();

    // A store of snapshots counts references: no log there.
    const auto path = std::filesystem::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") /
                      ("entry-log-" + std::to_string(::getpid()) + ".mma");
    {
        auto swmr = create_lite_swmr_store(path.string(), SWMRParams(64));
        auto snp = writer::begin(*swmr);
        std::string error;
        try { create(snp, EntryLog(), log_id()); }
        catch (const std::exception& ex) { error = ex.what(); }
        CHECK(error.find("only an OLTP store") != std::string::npos);
        writer::rollback(snp);
        swmr->close();
    }
    std::filesystem::remove(path);
}

// An append for which there is no room changes nothing: the snapshot goes on,
// what is dropped makes room, and the appends go on in it.
TEST_CASE("entry log: a store with no room", "[store][oltp][entry-log]")
{
    for (int32_t block_size: {4096, 1 << 20})
    {
        INFO("blocks of " << block_size);
        const auto params = SWMRParams().max_file_size(4);   // MB
        Disk disk(Raw(2 * MB, 0));
        auto st = create_store(disk, params);
        Model model;
        int refused = 0;
        uint64_t n = 0;
        for (int c = 0; c < 4000 && refused < 25; c++)
        {
            change(st, [&](auto& log) {
                log->set_new_block_size(block_size);
                std::vector<Model::Entry> batch;
                for (uint64_t k = 0; k < 1 + n % 4; k++) batch.push_back(entry(++n, 1000 + n * 977 % 30000));
                auto r = log->append(records(batch));
                if (r) {
                    for (auto& e: batch) model.entries.push_back(std::move(e));
                    return;
                }
                refused++;
                CHECK(fails(r, ErrorCode::OUT_OF_SPACE));
                REQUIRE(read(log) == model);
                const uint64_t to = model.begin + model.entries.size() * 3 / 4;
                REQUIRE(to > model.begin);
                value_or_throw(log->drop_before(to));
                model.drop_before(to);
                // What an older point still needs is free later, by the points
                // to come; small entries go on at once.
                auto e = entry(++n, 10);
                value_or_throw(log->append(records({e})));
                model.entries.push_back(std::move(e));
            });
            if (refused && c % 10 == 0) REQUIRE(read(open_log(st)) == model);
        }
        CHECK(refused == 25);
        CHECK(check(st) == "");
        st->close();
        st = open_store(disk, params);
        CHECK(read(open_log(st)) == model);
        CHECK(check(st) == "");
        st->close();
    }
}

// Many logs in a store: more than the header has places for the roots of.
TEST_CASE("entry log: many logs in one store", "[store][oltp][entry-log]")
{
    constexpr uint64_t LOGS = 300;
    Disk disk(Raw(2 * MB, 0));
    auto st = create_store(disk);
    std::vector<Model> models(LOGS);
    value_or_throw(st->write([&](auto& snp) {
        for (uint64_t n = 1; n < LOGS; n++) create(snp, EntryLog(), log_id(n));
    }));
    Maker make{.rnd = std::mt19937_64(5), .large = 20000};
    for (int c = 0; c < 150; c++)
    {
        const uint64_t count = c % 10 == 0 ? LOGS : 1 + make.up_to(20);
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(make.rnd() % 2 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
            for (uint64_t k = 0; k < count; k++) {
                const uint64_t n = count == LOGS ? k : make.rnd() % LOGS;
                auto log = find<EntryLog>(snp, log_id(n));
                log->set_new_block_size(4096);
                random_change(log, models[n], make);
            }
        }));
        if (c % 50 == 49) {
            CHECK(check(st) == "");
            st->close();
            st = open_store(disk);
            for (uint64_t n = 0; n < LOGS; n++) {
                INFO("log " << n);
                REQUIRE(read(open_log(st, log_id(n))) == models[n]);
            }
        }
    }
    st->close();
}

// The store's own work with containers: a drop, a copy of the file with and
// without compaction, the inspection of blocks.
TEST_CASE("entry log: in the store", "[store][oltp][entry-log]")
{
    const std::string dir = std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp";
    Disk disk(Raw(2 * MB, 0));
    auto st = create_store(disk);
    Model model;
    Maker make{.rnd = std::mt19937_64(77)};
    for (int c = 0; c < 60; c++) {
        change(st, [&](auto& log) {
            log->set_new_block_size(8192);
            random_change(log, model, make);
        });
    }
    // A closed transaction has lost its first pieces.
    change(st, [&](auto& log) {
        value_or_throw(log->restart(100, 3));
        model = Model{100, 3, {}};
        for (uint8_t flags: {LogFlags::MORE, LogFlags::MORE, LogFlags::CANCEL}) {
            auto e = entry(flags, 6000);
            e.txn = 9;
            e.flags = flags;
            value_or_throw(log->append(records({e})));
            model.entries.push_back(e);
        }
        value_or_throw(log->drop_before(102));
        model.drop_before(102);
        for (int c = 0; c < 200; c++) {
            auto e = entry(c, 500);
            value_or_throw(log->append(records({e})));
            model.entries.push_back(e);
        }
    });
    REQUIRE(read(open_log(st)) == model);

    {
        auto snp = st->open();
        auto cursor = snp->inspect_blocks(Optional<CtrID>(log_id()));
        InspectBlockInfo<CoreApiProfile> info;
        uint64_t n = 0;
        while (cursor->next(info)) {
            CHECK(info.error.is_empty());
            n++;
        }
        CHECK(n == fresh_table(st).blocks());
        CHECK(n > 10);
        auto log = find<EntryLog>(snp, log_id());
        const auto stats = log->stats(true);
        CHECK(stats.size == model.entries.size());
        CHECK(stats.leaf_nodes == n);
        std::ostringstream out;
        const_cast<Log&>(*log).root_block()->describe(out);
        CHECK(out.str().find("BEGIN_NUMBER") != std::string::npos);
    }

    for (bool compact: {true, false})
    {
        INFO("compact " << compact);
        const auto path = std::filesystem::path(dir) / ("entry-log-copy-" + std::to_string(::getpid()) + ".mma");
        std::filesystem::remove(path);
        st->copy_to(U8String(path.string()), compact);
        auto copy = open_oltp_store(U8String(path.string()));
        CHECK(read(open_log(copy)) == model);
        CHECK(check(copy) == "");
        Model more = model;
        change(copy, [&](auto& log) {
            for (int c = 0; c < 20; c++) random_change(log, more, make);
        });
        CHECK(read(open_log(copy)) == more);
        CHECK(check(copy) == "");
        copy->close();
        std::filesystem::remove(path);
    }

    value_or_throw(st->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        CHECK(snp.drop_ctr(log_id()));
    }));
    {
        auto snp = st->open();
        CHECK_FALSE(snp->find(log_id()));
    }
    CHECK(check(st) == "");
    value_or_throw(st->write([&](auto& snp) { create(snp, EntryLog(), log_id()); }));
    CHECK(value_or_throw(open_log(st)->end()) == 1);
    CHECK(check(st) == "");
    st->close();
}

// Readers in other threads, each with the table of its snapshot.
TEST_CASE("entry log: readers in other threads", "[store][oltp][entry-log]")
{
    Disk disk(Raw(2 * MB, 0));
    auto st = create_store(disk);
    struct Published {
        std::mutex mutex;
        LogTable table;
    } published;
    published.table = fresh_table(st);
    std::atomic<bool> stop{};
    std::atomic<uint64_t> lookups{};
    std::vector<std::thread> threads;
    std::atomic<bool> good{true};
    for (int t = 0; t < 3; t++) {
        threads.emplace_back([&] {
            std::mt19937_64 rnd(1);
            while (!stop) {
                LogTable table;
                {
                    std::lock_guard lock(published.mutex);
                    table = published.table;
                }
                for (int c = 0; c < 200 && table.begin < table.end; c++) {
                    const uint64_t index = table.begin + rnd() % (table.end - table.begin);
                    const uint64_t n = table.find(index);
                    const bool in = table.row(n).first <= index &&
                                    (n == table.newest_number() || table.row(n + 1).first > index);
                    if (!in) good = false;
                    lookups++;
                }
            }
        });
    }
    LogTable table = published.table;
    const std::vector<uint8_t> data(3000, 1);
    std::mt19937_64 rnd(2);
    for (int c = 0; c < 1500; c++) {
        change(st, [&](auto& log) {
            log->set_new_block_size(8192);
            value_or_throw(log->use_table(table));
            const std::vector<LogRecord> batch(1 + rnd() % 4, LogRecord{1, data});
            value_or_throw(log->append(batch));
            if (c % 50 == 49) value_or_throw(log->drop_from(table.end - std::min<uint64_t>(20, table.end - table.begin)));
            if (c % 200 == 199) value_or_throw(log->drop_before(table.begin + (table.end - table.begin) / 3));
            table = value_or_throw(log->table());
        }, ConsistencyPoint::NO);
        std::lock_guard lock(published.mutex);
        published.table = table;
    }
    stop = true;
    for (auto& t: threads) t.join();
    CHECK(good);
    CHECK(lookups > 0);
    CHECK(table == fresh_table(st));
    st->close();
}
