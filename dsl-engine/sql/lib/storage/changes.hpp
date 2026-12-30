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

// Who hears of a relation's changes, commit by commit (docs/sql-changes-design.md): `changes_of`.
// A transaction's rows are kept as they come and made net at its commit; those who listen are
// given them when it is durable.

#pragma once

#include "storage.hpp"
#include "../exec/spill.hpp"

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/mutex.hpp>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace memoria::sql {

class Changes;

// What a relation's rows are made of: another one is another relation to who listens.
struct HeardShape {
    struct Col {
        int16_t attnum{};
        std::string name;
        SqlType type;
        bool operator==(const Col&) const = default;
    };
    std::vector<Col> cols;
    explicit HeardShape(const Table& t);
    std::vector<SqlType> types() const;
    bool operator==(const HeardShape&) const = default;
};

// One commit's changes of one relation: those gone first. Nobody writes it any more.
struct HeardCommit {
    struct Row {
        size_t at{};
        uint32_t size{};              // of RowCodec's bytes
        bool there{};                 // +1; else -1
    };
    uint64_t number{};
    std::string bytes;
    std::vector<Row> rows;
    std::string_view row(const Row& r) const noexcept { return std::string_view(bytes).substr(r.at, r.size); }
};

// One that listens to one relation. It is of the session that made it.
class ChangesEar {
public:
    enum class End : uint8_t { none, lost, dropped, altered, led_elsewhere };
    ~ChangesEar();
    ChangesEar(const ChangesEar&) = delete;
    ChangesEar& operator=(const ChangesEar&) = delete;

    // The snapshot that it began with has the commits up to this one.
    void from(uint64_t number);
    // The next commit's; null: there is none yet, or, by `end`, no more. Lost: `missed` rows were not given.
    std::shared_ptr<const HeardCommit> next(End& end, uint64_t& missed);
    // Until there is something, but no longer than that. As a fiber, the statement being set aside, or as a thread.
    void wait(std::chrono::milliseconds most);
    const HeardShape& shape() const noexcept { return shape_; }

private:
    friend class Changes;
    ChangesEar(std::shared_ptr<Changes> of, const Table& t, size_t most, bool fiber);
    bool ready() const noexcept { return !got_.empty() || end_ != End::none; }

    std::shared_ptr<Changes> of_;
    const uint64_t table_;
    const size_t most_;
    const bool fiber_;
    const HeardShape shape_;
    // Under Changes::mutex_:
    uint64_t from_{};
    std::deque<std::shared_ptr<const HeardCommit>> got_;
    size_t bytes_{};
    uint64_t missed_{};
    End end_{};
    std::condition_variable cv_;
    fibers::mutex fiber_mutex_;
    fibers::condition_variable fiber_cv_;
};

// A transaction's, from its writer's taking to its end: what it changed of the relations that somebody listened to then.
class HeardLog {
public:
    // Whose, and the most that is worth keeping: more than any who listens would take.
    HeardLog(std::map<uint64_t, HeardShape> tables, size_t most);
    bool hears(uint64_t table) const noexcept { return tables_.contains(table); }
    void changed(uint64_t table, const Row* old, const Row* row);
    // Its rows are others, and nobody told of them (DDL).
    void rewritten(uint64_t table);
    size_t mark() const noexcept { return count_; }
    void back(size_t mark) noexcept;

private:
    friend class Changes;
    struct Of {
        HeardShape shape;
        RowCodec codec;
        size_t other{SIZE_MAX};       // the entry that says so, if it is there still
    };
    struct Entry {
        uint64_t table{};
        size_t at{};
        bool there{};
        bool other{};                 // no row: the relation has other values or columns from here on
    };
    void add(uint64_t table, Of& of, const Row& row, bool there);
    void other(uint64_t table, Of& of);
    bool is_other(uint64_t table, const Of& of) const noexcept
    {
        return of.other < entries_.size() && entries_[of.other].other && entries_[of.other].table == table;
    }
    std::map<uint64_t, Of> tables_;
    const size_t most_;
    std::string bytes_;
    std::vector<Entry> entries_;      // the first of them
    size_t count_{};                  // all
    std::map<uint64_t, uint64_t> passed_;   // those that were not kept
};

// A branch's.
class Changes: public std::enable_shared_from_this<Changes> {
public:
    // Called by who holds the branch's writer, so that every later transaction knows of it from its beginning.
    std::shared_ptr<ChangesEar> listen(const Table& t, size_t most, bool fiber);
    // At a writer's taking; null: nobody listens.
    std::unique_ptr<HeardLog> log() const;
    // The transaction is commit `number`. With a catalog, that it changed: relations that are gone, or are others now.
    void committed(uint64_t number, const HeardLog& log, const SessionCatalog* now);
    // All up to this one are durable.
    void durable(uint64_t number);
    // The commits after this one are taken back.
    void taken_back(uint64_t number);
    // The branch's relations are others, or another server writes them from now on.
    void end_all(ChangesEar::End why = ChangesEar::End::altered);

private:
    friend class ChangesEar;
    struct Told {
        uint64_t number{};
        uint64_t table{};
        std::shared_ptr<const HeardCommit> commit;
        uint64_t missed{};
        ChangesEar::End end{};
    };
    void tell(const Told& t);
    void leave(ChangesEar& e);

    mutable std::mutex mutex_;        // never held over a wait
    std::atomic<size_t> count_{};
    std::multimap<uint64_t, ChangesEar*> ears_;
    std::deque<Told> pending_;
};

}   // namespace memoria::sql
