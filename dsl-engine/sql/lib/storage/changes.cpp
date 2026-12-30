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

#include "changes.hpp"

#include "../types/sql_types.hpp"

#include <algorithm>
#include <cstring>
#include <ranges>
#include <unordered_map>

namespace memoria::sql {

HeardShape::HeardShape(const Table& t)
{
    for (size_t i = 0; i < t.cols.size(); i++) {
        const auto& c = t.cols[i];
        cols.push_back({c.attnum ? c.attnum : int16_t(i + 1), c.name, c.type});
    }
}

std::vector<SqlType> HeardShape::types() const
{
    std::vector<SqlType> r;
    for (const auto& c: cols) r.push_back(c.type);
    return r;
}

// ---- One that listens

ChangesEar::ChangesEar(std::shared_ptr<Changes> of, const Table& t, size_t most, bool fiber):
    of_(std::move(of)), table_(t.oid), most_(most), fiber_(fiber), shape_(t) {}

ChangesEar::~ChangesEar() { of_->leave(*this); }

void ChangesEar::from(uint64_t number)
{
    const std::lock_guard lk(of_->mutex_);
    from_ = number;
    while (!got_.empty() && got_.front()->number <= number) {
        bytes_ -= got_.front()->bytes.size();
        got_.pop_front();
    }
}

std::shared_ptr<const HeardCommit> ChangesEar::next(End& end, uint64_t& missed)
{
    const std::lock_guard lk(of_->mutex_);
    end = End::none;
    if (got_.empty()) {
        end = end_;
        missed = missed_;
        return nullptr;
    }
    auto r = std::move(got_.front());
    got_.pop_front();
    bytes_ -= r->bytes.size();
    return r;
}

void ChangesEar::wait(std::chrono::milliseconds most)
{
    if (fiber_) {
        // Who tells is of this thread: nothing comes between the question and the wait.
        std::unique_lock lk(fiber_mutex_);
        {
            const std::lock_guard in(of_->mutex_);
            if (ready()) return;
        }
        fiber_cv_.wait_for(lk, most);
        return;
    }
    std::unique_lock lk(of_->mutex_);
    cv_.wait_for(lk, most, [this] { return ready(); });
}

// ---- A transaction's

HeardLog::HeardLog(std::map<uint64_t, HeardShape> tables, size_t most): most_(most)
{
    for (auto& [oid, shape]: tables) {
        RowCodec codec(shape.types());
        tables_.emplace(oid, Of{std::move(shape), std::move(codec)});
    }
}

// An entry among the rows, so that ROLLBACK TO takes it back as it does them.
void HeardLog::other(uint64_t table, Of& of)
{
    if (is_other(table, of)) return;
    if (count_ > entries_.size()) passed_[table]++;
    else {
        of.other = entries_.size();
        entries_.push_back({table, bytes_.size(), false, true});
    }
    count_++;
}

void HeardLog::add(uint64_t table, Of& of, const Row& row, bool there)
{
    // Its end is all that is told.
    if (is_other(table, of)) return;
    // An ALTER of this transaction gave the relation other columns. It may take them back, and this row stays.
    if (row.size() != of.shape.cols.size()) return other(table, of);
    if (count_ > entries_.size() || bytes_.size() >= most_) {
        passed_[table]++;
        count_++;
        return;
    }
    const size_t at = bytes_.size();
    of.codec.encode(row, bytes_);
    entries_.push_back({table, at, there});
    count_++;
}

void HeardLog::changed(uint64_t table, const Row* old, const Row* row)
{
    const auto it = tables_.find(table);
    if (it == tables_.end()) return;
    if (old) add(table, it->second, *old, false);
    if (row) add(table, it->second, *row, true);
}

void HeardLog::rewritten(uint64_t table)
{
    if (const auto it = tables_.find(table); it != tables_.end()) other(table, it->second);
}

void HeardLog::back(size_t mark) noexcept
{
    if (mark >= count_) return;
    // Those that were not kept came after those that were. If some of them stay it is not known whose: more than was, for nobody less.
    if (mark <= entries_.size()) passed_.clear();
    if (mark < entries_.size()) {
        bytes_.resize(entries_[mark].at);
        entries_.resize(mark);
    }
    count_ = mark;
}

// ---- A branch's

std::shared_ptr<ChangesEar> Changes::listen(const Table& t, size_t most, bool fiber)
{
    std::shared_ptr<ChangesEar> e(new ChangesEar(shared_from_this(), t, most, fiber));
    const std::lock_guard lk(mutex_);
    ears_.emplace(t.oid, e.get());
    count_.store(ears_.size(), std::memory_order_relaxed);
    return e;
}

void Changes::leave(ChangesEar& e)
{
    const std::lock_guard lk(mutex_);
    const auto [b, end] = ears_.equal_range(e.table_);
    const auto it = std::find_if(b, end, [&](const auto& kv) { return kv.second == &e; });
    if (it != end) ears_.erase(it);
    count_.store(ears_.size(), std::memory_order_relaxed);
    if (ears_.empty()) pending_.clear();
}

std::unique_ptr<HeardLog> Changes::log() const
{
    if (count_.load(std::memory_order_relaxed) == 0) [[likely]] return nullptr;
    const std::lock_guard lk(mutex_);
    std::map<uint64_t, HeardShape> tables;
    size_t most = 0;
    for (const auto& [oid, e]: ears_) {
        if (e->end_ != ChangesEar::End::none) continue;
        tables.emplace(oid, e->shape_);
        most = std::max(most, e->most_);
    }
    return tables.empty() ? nullptr : std::make_unique<HeardLog>(std::move(tables), most);
}

void Changes::committed(uint64_t number, const HeardLog& log, const SessionCatalog* now)
{
    std::vector<Told> told;
    std::map<uint64_t, std::vector<size_t>> of_table;
    for (size_t i = 0; i < log.entries_.size(); i++) of_table[log.entries_[i].table].push_back(i);
    const auto text = [&](size_t i) {
        uint32_t size{};
        std::memcpy(&size, log.bytes_.data() + log.entries_[i].at, 4);
        return std::string_view(log.bytes_).substr(log.entries_[i].at + 4, size);
    };
    for (const auto& [oid, of]: log.tables_) {
        const bool other = log.is_other(oid, of);
        if (now || other) {
            const auto t = now ? now->table_of_rid(oid) : nullptr;
            const auto end = now && !t ? ChangesEar::End::dropped
                           : other || HeardShape(*t) != of.shape ? ChangesEar::End::altered : ChangesEar::End::none;
            if (end != ChangesEar::End::none) {
                told.push_back({number, oid, nullptr, 0, end});
                continue;
            }
        }
        const auto rows = of_table.find(oid);
        const size_t kept = rows == of_table.end() ? 0 : rows->second.size();
        if (const auto p = log.passed_.find(oid); p != log.passed_.end()) {
            told.push_back({number, oid, nullptr, kept + p->second, ChangesEar::End::lost});
            continue;
        }
        if (kept == 0) continue;
        // Net (C2): a row that came and one that went, if they are the same, are none.
        std::unordered_map<std::string_view, std::vector<size_t>> open;
        std::vector<bool> stays(kept, true);
        for (size_t k = 0; k < kept; k++) {
            const size_t i = rows->second[k];
            auto& others = open[text(i)];
            if (!others.empty() && log.entries_[rows->second[others.back()]].there != log.entries_[i].there) {
                stays[others.back()] = stays[k] = false;
                others.pop_back();
            }
            else others.push_back(k);
        }
        auto c = std::make_shared<HeardCommit>();
        c->number = number;
        for (const bool there: {false, true}) {
            for (size_t k = 0; k < kept; k++) {
                const size_t i = rows->second[k];
                if (!stays[k] || log.entries_[i].there != there) continue;
                const auto b = text(i);
                c->rows.push_back({c->bytes.size(), uint32_t(b.size()), there});
                c->bytes += b;
            }
        }
        if (!c->rows.empty()) told.push_back({number, oid, std::move(c), 0, ChangesEar::End::none});
    }
    const std::lock_guard lk(mutex_);
    if (!ears_.empty()) std::ranges::move(told, std::back_inserter(pending_));
}

void Changes::tell(const Told& t)
{
    const auto [b, end] = ears_.equal_range(t.table);
    for (auto it = b; it != end; ++it) {
        ChangesEar& e = *it->second;
        if (e.end_ != ChangesEar::End::none || t.number <= e.from_) continue;
        const size_t rows = t.commit ? t.commit->rows.size() : t.missed;
        if (t.end == ChangesEar::End::lost || (t.commit && e.bytes_ + t.commit->bytes.size() > e.most_)) {
            e.missed_ = rows;
            for (const auto& c: e.got_) e.missed_ += c->rows.size();
            e.got_.clear();
            e.bytes_ = 0;
            e.end_ = ChangesEar::End::lost;
        }
        else if (t.commit) {
            e.got_.push_back(t.commit);
            e.bytes_ += t.commit->bytes.size();
        }
        else e.end_ = t.end;
        if (e.fiber_) e.fiber_cv_.notify_all();
        else e.cv_.notify_all();
    }
}

void Changes::durable(uint64_t number)
{
    if (count_.load(std::memory_order_relaxed) == 0) [[likely]] return;
    const std::lock_guard lk(mutex_);
    while (!pending_.empty() && pending_.front().number <= number) {
        tell(pending_.front());
        pending_.pop_front();
    }
}

void Changes::taken_back(uint64_t number)
{
    const std::lock_guard lk(mutex_);
    std::erase_if(pending_, [&](const Told& t) { return t.number > number; });
}

void Changes::end_all()
{
    const std::lock_guard lk(mutex_);
    pending_.clear();
    for (auto& [oid, e]: ears_) {
        if (e->end_ == ChangesEar::End::none) e->end_ = ChangesEar::End::altered;
        if (e->fiber_) e->fiber_cv_.notify_all();
        else e->cv_.notify_all();
    }
}

}   // namespace memoria::sql
