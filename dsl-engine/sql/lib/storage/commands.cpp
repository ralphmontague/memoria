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

// The recorder of a transaction's commands (docs/replication-ddl-design.md, section 3).

#include "commands.hpp"
#include <algorithm>

#include <memoria/core/tools/assert.hpp>

namespace memoria::sql::storage_impl {

std::string_view command_name(Command c) noexcept
{
    switch (c) {
        case Command::objects: return "objects";
        case Command::make_container: return "make container";
        case Command::drop_container: return "drop container";
        case Command::put_row: return "put row";
        case Command::drop_rows: return "drop rows";
        case Command::change_rows: return "change rows";
        case Command::append_rows: return "append rows";
        case Command::empty_table: return "empty table";
        case Command::fill_index: return "fill index";
        case Command::skip_rids: return "skip RIDs";
        case Command::set_sequence: return "set sequence";
        case Command::put_value: return "put value";
        case Command::drop_values: return "drop values";
        case Command::keep_rows: return "keep rows";
        case Command::rows_anew: return "rows anew";
        case Command::values: return "values";
        case Command::check: return "check";
        case Command::index_keys: return "index keys";
    }
    return "unknown command";
}

void Recorder::start(Command c)
{
    if (ended_) terminate("a command after its transaction's last piece");
    tell_run();
    tell_keys();
    body_.clear();
    body_.push_back(uint8_t(c));
}

void Recorder::tell_keys()
{
    if (keys_.empty()) return;
    std::vector<uint8_t> of{uint8_t(Command::index_keys)};
    put_varint(of, keys_of_);
    put_varint(out_, of.size() + keys_.size());
    put_bytes(out_, of);
    put_bytes(out_, keys_);
    keys_.clear();
}

void Recorder::tell_run()
{
    const auto what = std::exchange(run_.what, std::nullopt);
    if (!what || run_.rows.empty()) return;
    std::vector<uint8_t> of{uint8_t(*what)};
    put_varint(of, run_.table);
    if (*what == Command::change_rows) {
        put_varint(of, run_.cols.size());
        for (const uint32_t c: run_.cols) put_varint(of, c);
    }
    put_varint(out_, of.size() + run_.rows.size());
    put_bytes(out_, of);
    put_bytes(out_, run_.rows);
}

void Recorder::run_of(Command what, uint64_t table)
{
    if (ended_) terminate("a command after its transaction's last piece");
    tell_run();
    run_.what = what;
    run_.table = table;
    run_.rows.clear();
    run_.before = 0;
}

const std::vector<uint32_t>& Recorder::changes(uint64_t table, const std::vector<uint32_t>& changed)
{
    if (run_.what != Command::change_rows || run_.table != table || !std::ranges::includes(run_.cols, changed)) {
        run_of(Command::change_rows, table);
        run_.cols = changed;
    }
    return run_.cols;
}

Expected<void> Recorder::changed_row(int64_t rid, std::span<const uint8_t> values)
{
    put_signed(run_.rows, int64_t(uint64_t(rid) - uint64_t(run_.before) - 1));
    run_.before = rid;
    put_varint(run_.rows, values.size());
    put_bytes(run_.rows, values);
    if (run_.rows.size() < RowsBytes) return {};
    tell_run();
    return tell_some();
}

Expected<void> Recorder::index_key(uint64_t container, bool added, std::string_view key)
{
    if (ended_) terminate("a command after its transaction's last piece");
    if (container != keys_of_) tell_keys();
    keys_of_ = container;
    put_varint(keys_, uint64_t(key.size()) << 1 | uint64_t(added));
    put_bytes(keys_, {reinterpret_cast<const uint8_t*>(key.data()), key.size()});
    if (keys_.size() < RowsBytes) return {};
    tell_keys();
    return tell_some();
}

Expected<void> Recorder::tell()
{
    put_varint(out_, body_.size());
    put_bytes(out_, body_);
    return tell_some();
}

Expected<void> Recorder::tell_some()
{
    if (out_.size() < sink_.piece_bytes()) return {};
    auto r = give(false);
    lost_ = lost_ || !r;
    return r;
}

// What is there, in pieces; the rest of less than a piece stays, unless it is the `last`.
Expected<void> Recorder::give(bool last)
{
    const size_t most = sink_.piece_bytes();
    std::span<const uint8_t> left(out_);
    while (left.size() > most || (!last && left.size() == most)) {
        given_ = true;
        LOGOS_TRY_VOID(sink_.piece(from_, left.first(most), false));
        left = left.subspan(most);
    }
    if (last) {
        given_ = true;
        LOGOS_TRY_VOID(sink_.piece(from_, left, true));
        left = {};
    }
    out_.erase(out_.begin(), out_.end() - ptrdiff_t(left.size()));
    return {};
}

Expected<void> Recorder::make_container(uint64_t n, ContainerKind k)
{
    start(Command::make_container);
    put_varint(body_, n);
    body_.push_back(uint8_t(k));
    return tell();
}

Expected<void> Recorder::drop_container(uint64_t n)
{
    std::erase_if(fills_, [&](const auto& f) { return f.second == n; });
    start(Command::drop_container);
    put_varint(body_, n);
    return tell();
}

Expected<void> Recorder::skip_rids(uint64_t container, int64_t next)
{
    start(Command::skip_rids);
    put_varint(body_, container);
    put_signed(body_, next);
    return tell();
}

Expected<void> Recorder::set_sequence(uint64_t container, int64_t last, bool called)
{
    start(Command::set_sequence);
    put_varint(body_, container);
    put_signed(body_, last);
    body_.push_back(called);
    return tell();
}

Expected<void> Recorder::put_value(uint64_t number, std::span<const uint8_t> bytes)
{
    start(Command::put_value);
    put_varint(body_, number);
    put_bytes(body_, bytes);
    return tell();
}

Expected<void> Recorder::drop_values(uint64_t up_to)
{
    start(Command::drop_values);
    put_varint(body_, up_to);
    return tell();
}

// All documents in one command: a follower changes the names of all at once, since one
// object may take the name another had.
Expected<void> Recorder::tell_waiting(const std::function<Expected<std::vector<uint8_t>>(uint64_t rid)>& read)
{
    if (!docs_.empty()) {
        start(Command::objects);
        put_varint(body_, docs_.size());
        for (const auto& [rid, there]: docs_) {
            put_varint(body_, rid);
            if (!there) {
                put_varint(body_, 0);
                continue;
            }
            LOGOS_TRY(const auto doc, read(rid));
            put_varint(body_, doc.size() + 1);
            put_bytes(body_, doc);
        }
        docs_.clear();
        LOGOS_TRY_VOID(tell());
    }
    for (const auto& [table, container]: std::exchange(fills_, {})) {
        start(Command::fill_index);
        put_varint(body_, table);
        put_varint(body_, container);
        LOGOS_TRY_VOID(tell());
    }
    return {};
}

Expected<void> Recorder::put_row(uint64_t table, std::optional<int64_t> old, int64_t rid, std::span<const uint8_t> row)
{
    start(Command::put_row);
    put_varint(body_, table);
    body_.push_back(old.has_value());
    if (old) put_signed(body_, *old);
    put_signed(body_, rid);
    put_bytes(body_, row);
    return tell();
}

Expected<void> Recorder::drop_row(uint64_t table, int64_t rid)
{
    if (run_.what != Command::drop_rows || run_.table != table) run_of(Command::drop_rows, table);
    put_signed(run_.rows, int64_t(uint64_t(rid) - uint64_t(run_.before) - 1));
    run_.before = rid;
    if (run_.rows.size() < RowsBytes) return {};
    tell_run();
    return tell_some();
}

Expected<void> Recorder::keep_rows(uint64_t table)
{
    start(Command::keep_rows);
    put_varint(body_, table);
    return tell();
}

Expected<void> Recorder::rows_anew(uint64_t table, uint64_t n, std::span<const int> from)
{
    start(Command::rows_anew);
    put_varint(body_, table);
    put_varint(body_, n);
    put_varint(body_, from.size());
    for (const int c: from) put_varint(body_, uint64_t(c + 1));
    return tell();
}

Expected<void> Recorder::values(std::span<const uint8_t> body)
{
    start(Command::values);
    put_bytes(body_, body);
    return tell();
}

Expected<void> Recorder::empty_table(uint64_t table)
{
    start(Command::empty_table);
    put_varint(body_, table);
    return tell();
}

void Recorder::rows(uint64_t table)
{
    rows_.clear();
    rows_table_ = table;
    rows_n_ = 0;
    rows_prev_ = 0;
}

Expected<void> Recorder::row(int64_t rid, std::span<const uint8_t> row)
{
    // The first may be any number, and a key before it is less: the difference wraps.
    put_signed(rows_, int64_t(uint64_t(rid) - uint64_t(rows_prev_) - 1));
    rows_prev_ = rid;
    put_varint(rows_, row.size());
    put_bytes(rows_, row);
    rows_n_++;
    return rows_.size() < RowsBytes ? Expected<void>{} : rows_end();
}

Expected<void> Recorder::rows_end()
{
    if (!rows_n_) return {};
    start(Command::append_rows);
    put_varint(body_, rows_table_);
    put_varint(body_, rows_n_);
    put_bytes(body_, rows_);
    rows(rows_table_);
    return tell();
}

Expected<void> Recorder::end()
{
    if (found_) {
        start(Command::check);
        for (int i = 0; i < 8; i++) body_.push_back(uint8_t(mark_ >> 8 * i));
        put_varint(out_, body_.size());
        put_bytes(out_, body_);
    }
    tell_run();
    tell_keys();
    ended_ = true;
    // The statement that met the error may have gone on, by a savepoint.
    if (lost_) return make_error(ErrorCode::IO, "a part of the transaction could not be told to the other servers");
    return given_ || !out_.empty() ? give(true) : Expected<void>{};
}

void Recorder::committed() noexcept
{
    if (given_) sink_.committed();
}

void Recorder::dropped() noexcept
{
    if (given_) sink_.dropped();
}

}   // namespace memoria::sql::storage_impl
