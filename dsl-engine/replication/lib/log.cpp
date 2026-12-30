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

#include <memoria/replication/log.hpp>

#include <memoria/core/error_adapters.hpp>
#include <memoria/memoria.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include <algorithm>
#include <bit>
#include <cstring>

namespace memoria::replication {

namespace {

using CtrID = ApiProfileCtrID<CoreApiProfile>;

// Raised by hand when the bytes are others.
constexpr uint64_t FORMAT = 1;

// 0: what is kept, a log of one entry; the others: the entries.
CtrID id_of(uint64_t number)
{
    CtrID id(1, 0x4d41, 0x5245, number + 1);
    id.set_type(CtrID::Type::TYPE1);
    return id;
}

bool is_corrupt(const Error& e) { return has_error_code(e, ErrorCode::CORRUPT_DATA); }

// The store may throw.
template <typename Fn>
auto call(Fn&& fn) -> std::invoke_result_t<Fn>
{
    try {
        return fn();
    }
    catch (...) {
        return std::unexpected(error_from_exception(std::current_exception()));
    }
}

uint8_t kind_of(Write::Own own) { return own == Write::Own::BEGIN ? KIND_BEGIN : KIND_MEMBERS; }

struct Numbers {
    std::span<const uint8_t> in;
    bool good{true};

    uint64_t next()
    {
        uint64_t v = 0;
        if (in.size() < sizeof(v)) {
            good = false;
            return 0;
        }
        std::memcpy(&v, in.data(), sizeof(v));
        in = in.subspan(sizeof(v));
        return v;
    }
    // How many follow, `each` numbers at least for one.
    uint64_t count(uint64_t each)
    {
        const uint64_t n = next();
        good = good && n <= in.size() / (each * sizeof(uint64_t));
        return good ? n : 0;
    }
};

static_assert(std::endian::native == std::endian::little);

}

std::vector<uint8_t> to_bytes(const Kept& k)
{
    std::vector<uint64_t> out{k.term, k.vote, uint64_t(k.whole), k.terms.size()};
    for (const TermStart& t: k.terms) {
        out.insert(out.end(), {t.index, t.term});
    }
    out.push_back(k.members.size());
    for (const MembersAt& c: k.members) {
        out.insert(out.end(), {c.index, c.members.voters.size()});
        out.insert(out.end(), c.members.voters.begin(), c.members.voters.end());
        out.push_back(c.members.learners.size());
        out.insert(out.end(), c.members.learners.begin(), c.members.learners.end());
    }
    const auto* bytes = reinterpret_cast<const uint8_t*>(out.data());
    return {bytes, bytes + out.size() * sizeof(uint64_t)};
}

Expected<Kept> kept_of(std::span<const uint8_t> bytes)
{
    Numbers in{bytes};
    Kept k;
    k.term = in.next();
    k.vote = in.next();
    k.whole = in.next();
    k.terms.resize(in.count(2));
    for (TermStart& t: k.terms) {
        t.index = in.next();
        t.term = in.next();
    }
    k.members.resize(in.count(3));
    for (MembersAt& c: k.members) {
        c.index = in.next();
        c.members.voters.resize(in.count(1));
        for (ServerID& id: c.members.voters) id = in.next();
        c.members.learners.resize(in.count(1));
        for (ServerID& id: c.members.learners) id = in.next();
    }
    if (!in.good || !in.in.empty() || k.members.empty()) {
        return make_error(ErrorCode::CORRUPT_DATA, "{} bytes are not what a server keeps", bytes.size());
    }
    return k;
}

Log::~Log() noexcept = default;

Expected<std::unique_ptr<Log>> Log::open(store::BlockDevicePtr device, bool fresh, const Start& start)
{
    std::unique_ptr<Log> log(new Log());
    const auto params = SWMRParams().cache_size(start.cache_mb << 20).single_flush();       // an entry is one flush, whatever the default is
    LOGOS_TRY_VOID(catch_as_error([&] {
        log->store_ = fresh ? create_oltp_store(std::move(device), params) : open_oltp_store(std::move(device), params);
        log->store_->set_async(false);
    }));
    LOGOS_TRY(const auto names, catch_as_error([&] { return log->store_->open()->container_names(); }));
    log->opening_.id = start.id;
    log->opening_.applied = start.state.index;
    if (names.empty()) {                    // new, or its maker stopped before the first commit
        LOGOS_TRY_VOID(call([&] { return log->make(start); }));
    }
    else if (std::ranges::find(names, id_of(0)) == names.end()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "there is a Memoria store with something else in it, not a group's log");
    }
    else {
        LOGOS_TRY_VOID(call([&] { return log->find(start); }));
    }
    log->opening_.kept = log->kept_;
    log->opening_.begin = log->table_.begin;
    log->opening_.begin_term = log->table_.begin_term;
    log->opening_.end = log->table_.end;
    log->opening_.lost = !log->loss_.empty();
    return log;
}

// One commit, a point. fn(txn, log) gives the log's table.
template <typename Fn>
Expected<void> Log::change(Fn&& fn)
{
    if (!broken_.empty()) {
        return make_error(ErrorCode::CONFLICT, "the log has to be opened again after an error: {}", broken_);
    }
    LogTable table = table_;
    const Kept kept = kept_;
    auto st = call([&] { return store_->write([&](auto& txn) -> Expected<void> {
        txn.set_consistency_point(ConsistencyPoint::YES);
        LOGOS_TRY_VOID(fn(txn));
        return {};
    }); });
    if (!st) {
        table_ = std::move(table);
        kept_ = kept;
        // The store may be well, as when it has no room left. The core has
        // asked for writes that are not there, and counts on them.
        broken_ = std::string(st.error().message());
    }
    return st;
}

namespace {

// What is kept takes the place of what was: a log of one entry.
template <typename Txn>
Expected<void> keep(Txn& txn, const Kept& kept, uint64_t number)
{
    auto log = memoria::find<EntryLog>(txn, id_of(0));
    const std::vector<uint8_t> bytes = to_bytes(kept);
    LOGOS_TRY(const uint64_t at, log->append(LogRecord{number, bytes, 0, uint8_t(FORMAT)}));
    return log->drop_before(at);
}

}

Expected<void> Log::make(const Start& start)
{
    number_ = 1;
    kept_ = Kept{};
    kept_.members = {start.state.members};
    return change([&](auto& txn) -> Expected<void> {
        create(txn, EntryLog(), id_of(0));
        auto log = create(txn, EntryLog(), id_of(1));
        if (start.state.index) {
            LOGOS_TRY_VOID(log->restart(start.state.index + 1, start.state.term));
        }
        LOGOS_TRY(table_, log->table());
        return keep(txn, kept_, number_);
    });
}

// The entries from `from` on; `good`: the first one that can't be read.
Expected<void> Log::check(uint64_t from, uint64_t& good) const
{
    good = from;
    return call([&]() -> Expected<void> {
        auto log = memoria::find<EntryLog>(store_->open(), id_of(number_));
        LOGOS_TRY_VOID(log->use_table(table_));
        return log->read_pieces(from, [&](const LogEntry& e, uint64_t at, std::span<const uint8_t> piece) {
            if (at + piece.size() == e.size) good = e.index + 1;
            return true;
        });
    });
}

uint64_t Log::term_at(uint64_t index) const
{
    if (index + 1 == table_.begin) {
        return table_.begin_term;
    }
    uint64_t term = 0;
    for (const TermStart& t: kept_.terms) {
        if (t.index <= index) term = t.term;
    }
    return term;
}

Expected<void> Log::find(const Start& start)
{
    const State& state = start.state;
    loss_ = store_->dropped_point().to_std_string();
    {
        auto log = memoria::find<EntryLog>(store_->open(), id_of(0));
        LOGOS_TRY(const uint64_t at, log->begin());
        LOGOS_TRY(const uint64_t end, log->end());
        if (end - at != 1) {
            return make_error(ErrorCode::CORRUPT_DATA, "the log says {} times what the server keeps, not once", end - at);
        }
        std::optional<Expected<Kept>> kept;
        LOGOS_TRY_VOID(log->read(at, [&](const LogEntry& e, std::span<const uint8_t> bytes) {
            if (e.kind != FORMAT) {
                kept = make_error(ErrorCode::UNSUPPORTED, "a group's log of format {}, this program knows {}", e.kind, FORMAT);
            }
            else {
                kept = kept_of(bytes);
            }
            number_ = e.term;
            return true;
        }));
        if (!kept) {
            return make_error(ErrorCode::CORRUPT_DATA, "the log says nothing of what the server keeps");
        }
        LOGOS_TRY(kept_, std::move(*kept));
    }

    // Whether the log can be read. It is a list from the newest block back:
    // without one of those blocks there is no way to the ones before it.
    enum class Repair { NONE, CUT, RESTART, ANOTHER } repair = Repair::NONE;
    uint64_t good = 0;
    auto table = call([&] { return memoria::find<EntryLog>(store_->open(), id_of(number_))->table(); });
    if (!table) {
        if (!is_corrupt(table.error())) {
            return std::unexpected(std::move(table.error()));
        }
        repair = Repair::ANOTHER;
        loss_ = std::string(table.error().message());
    }
    else
    {
        table_ = std::move(*table);
        if (state.index + 1 < table_.begin) {
            return make_error(ErrorCode::CORRUPT_DATA, "the log begins with entry {}, and the state has those up to {} only",
                              table_.begin, state.index);
        }
        if (table_.end <= state.index) {
            // The state has them, and it had them from here.
            repair = Repair::RESTART;
            if (loss_.empty() && !start.taken) {
                loss_ = fmt::format("the log ends with entry {}, the state has entry {}", table_.end - 1, state.index);
            }
        }
        else if (term_at(state.index) != state.term) {
            // The state came from the leader, and the power went before the log
            // began after it. What the log has there was never confirmed.
            repair = Repair::RESTART;
        }
        else if (auto st = check(state.index + 1, good); !st) {
            if (!is_corrupt(st.error())) {
                return st;
            }
            repair = good > table_.begin ? Repair::CUT : Repair::RESTART;
            loss_ = std::string(st.error().message());
        }
    }
    if (loss_.empty() && repair == Repair::NONE) {
        return {};
    }

    // All that is known of a loss goes in one commit. Without it the next
    // open finds the same again.
    const auto mend = [&](Repair how) {
        return change([&](auto& txn) -> Expected<void> {
            const bool lost = !loss_.empty();
            kept_.whole = kept_.whole && !lost;
            if (how == Repair::RESTART || how == Repair::ANOTHER)
            {
                // Members of entries that were lost stay (section 5).
                std::erase_if(kept_.members, [&](const MembersAt& c) { return !lost || c.index <= state.index; });
                kept_.members.insert(kept_.members.begin(), state.members);
                kept_.terms.clear();
            }
            if (how == Repair::ANOTHER)
            {
                // The one before stays where it is; its blocks can't be found.
                number_++;
                auto log = create(txn, EntryLog(), id_of(number_));
                LOGOS_TRY_VOID(log->restart(state.index + 1, state.term));
                LOGOS_TRY(table_, log->table());
            }
            else if (how != Repair::NONE)
            {
                auto log = memoria::find<EntryLog>(txn, id_of(number_));
                LOGOS_TRY_VOID(log->use_table(table_));
                LOGOS_TRY_VOID(how == Repair::CUT ? log->drop_from(good) : log->restart(state.index + 1, state.term));
                LOGOS_TRY(table_, log->table());
            }
            return keep(txn, kept_, number_);
        });
    };
    auto st = mend(repair);
    if (!st && repair == Repair::CUT && is_corrupt(st.error())) {
        st = mend(Repair::RESTART);         // the block before the damaged one is of no use without it
    }
    return st;
}

namespace {

// An OLTP store's block has its size in its ID.
uint64_t size_of(const LogTable::Row& row) noexcept {
    return uint64_t(4096) << std::bit_cast<UID64>(row.block).metadata();
}

}

uint64_t Log::last(uint64_t bytes) noexcept
{
    if (table_.empty()) {
        return table_.begin;
    }
    Last& l = last_;
    const uint64_t newest = table_.newest_number();
    if (l.from < table_.begin_number) {
        l = {table_.begin_number, table_.begin_number, 0};
    }
    for (; l.to < newest; l.to++) {
        l.bytes += size_of(table_.row(l.to));
    }
    for (const uint64_t more = size_of(table_.newest()); l.from < newest; l.from++) {
        const uint64_t size = size_of(table_.row(l.from));
        if (l.bytes - size + more < bytes) {
            break;
        }
        l.bytes -= size;
    }
    return std::max(table_.row(l.from).first, table_.begin);
}

Expected<void> Log::perform(std::span<const Write> writes, uint64_t drop_before)
{
    if (writes.empty()) {
        return {};
    }
    bool promise = false;
    LOGOS_TRY_VOID(change([&](auto& txn) -> Expected<void> {
        auto log = memoria::find<EntryLog>(txn, id_of(number_));
        LOGOS_TRY_VOID(log->use_table(table_));
        std::vector<LogRecord> records;
        std::vector<uint8_t> members;
        const Kept* kept = nullptr;
        for (const Write& w: writes)
        {
            if (w.restart || w.cut_from) {
                last_ = {};
            }
            if (w.restart) {
                LOGOS_TRY_VOID(log->restart(w.state_index + 1, w.state_term));
            }
            else if (w.cut_from) {
                LOGOS_TRY_VOID(log->drop_from(w.cut_from));
            }
            if (w.count)
            {
                records.assign(w.count, LogRecord{});
                const auto* data = static_cast<const Entries*>(w.data.get());
                if (w.own == Write::Own::NONE && (!data || data->list.size() < w.skip + w.count)) {
                    return make_error(ErrorCode::INVALID_ARGUMENT, "entries {} to {}: their data are not there", w.first, w.first + w.count - 1);
                }
                auto term = w.terms.begin();
                for (uint64_t i = 0; i < w.count; i++)
                {
                    while (std::next(term) != w.terms.end() && std::next(term)->index <= w.first + i) ++term;
                    LogRecord& r = records[i];
                    r.term = term->term;
                    if (w.own == Write::Own::NONE) {
                        const Entries::One& e = data->list[w.skip + i];
                        r.data = e.bytes;
                        r.txn = e.txn;
                        r.kind = e.kind;
                        r.flags = e.flags;
                    }
                    else {
                        r.kind = kind_of(w.own);
                    }
                }
                LOGOS_TRY(const uint64_t at, log->append(records));
                if (at != w.first) {
                    return make_error(ErrorCode::INVALID_ARGUMENT, "entries from {} on are to be written, the log ends before {}", w.first, at);
                }
            }
            if (w.kept) kept = &*w.kept;
            promise = promise || w.promise;
        }
        if (drop_before) {
            LOGOS_TRY_VOID(log->drop_before(drop_before));
        }
        LOGOS_TRY(table_, log->table());
        if (kept) {
            kept_ = *kept;
            return keep(txn, kept_, number_);
        }
        return {};
    }));
    if (promise) {
        // The last point may be found not whole, the one before it is.
        return change([&](auto& txn) { return keep(txn, kept_, number_); });
    }
    return {};
}

Expected<std::shared_ptr<const Entries>> Log::read(uint64_t from, uint64_t to, std::span<const Write> asked) const
{
    auto out = std::make_shared<Entries>();
    if (from >= to) {
        return out;
    }
    uint64_t written = to;
    for (const Write& w: asked) {
        if (w.count) written = std::min(written, w.first);
    }
    if (written < to)
    {
        if (from < written) {
            LOGOS_TRY(auto before, read(from, written));
            out->list = before->list;
            out->others.push_back(std::move(before));
        }
        for (uint64_t i = std::max(from, written); i < to; i++)
        {
            // Of two writes the later one counts: the end was cut between them.
            const auto w = std::find_if(asked.rbegin(), asked.rend(), [&](const Write& w) {
                return w.count && w.first <= i && i < w.first + w.count;
            });
            if (w == asked.rend()) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "entry {} is neither in the log nor in what is to be written", i);
            }
            if (w->own != Write::Own::NONE) {
                out->list.push_back({{}, 0, kind_of(w->own), 0});
                continue;
            }
            out->list.push_back(static_cast<const Entries*>(w->data.get())->list[w->skip + i - w->first]);
            if (out->others.empty() || out->others.back() != w->data) out->others.push_back(w->data);
        }
        return out;
    }
    LOGOS_TRY(auto log, catch_as_error([&] { return memoria::find<EntryLog>(store_->open(), id_of(number_)); }));
    LOGOS_TRY_VOID(log->use_table(table_));
    if (to > table_.end) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the log ends with entry {}, not {}", table_.end - 1, to - 1);
    }
    std::vector<size_t> sizes;
    LOGOS_TRY_VOID(log->read_pieces(from, [&](const LogEntry& e, uint64_t at, std::span<const uint8_t> piece) {
        if (e.index >= to) {
            return false;
        }
        if (at == 0) {
            out->list.push_back({{}, e.txn, e.kind, e.flags});
            sizes.push_back(e.size);
        }
        out->owned.insert(out->owned.end(), piece.begin(), piece.end());
        return true;
    }));
    size_t at = 0;
    for (size_t i = 0; i < sizes.size(); i++) {
        out->list[i].bytes = std::span(out->owned).subspan(at, sizes[i]);
        at += sizes[i];
    }
    return out;
}

Expected<void> Log::drop_before(uint64_t index)
{
    return change([&](auto& txn) -> Expected<void> {
        auto log = memoria::find<EntryLog>(txn, id_of(number_));
        LOGOS_TRY_VOID(log->use_table(table_));
        LOGOS_TRY_VOID(log->drop_before(index));
        LOGOS_TRY(table_, log->table());
        return {};
    });
}

}
