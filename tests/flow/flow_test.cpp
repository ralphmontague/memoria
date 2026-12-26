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

// The dataflow's laws (docs/flow-design.md, 5).

#include "stranger.hpp"

#include <memoria/flow/arrangement.hpp>
#include <memoria/flow/node.hpp>
#include <memoria/flow/spare.hpp>
#include <memoria/flow/symbols.hpp>

#include <logos/writ/image_check.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <random>
#include <sys/mman.h>
#include <thread>
#include <sys/wait.h>
#include <unistd.h>

using namespace memoria::flow;
using memoria::Expected;

namespace {

using Row = std::vector<Word>;
using Rows = std::vector<std::pair<Row, int64_t>>;    // in the order given
using Bag = std::map<Row, int64_t>;                   // the reference: consolidated

template <typename T>
T must(Expected<T> v)
{
    if (!v) {
        FAIL(memoria::to_string(v.error()));
    }
    return std::move(*v);
}

void must(Expected<void> v)
{
    if (!v) {
        FAIL(memoria::to_string(v.error()));
    }
}

Batch batch(size_t columns, const Rows& rows)
{
    auto b = must(Batch::make(columns, rows.size()));
    auto f = b.frame();
    for (size_t r = 0; r < rows.size(); r++) {
        for (size_t c = 0; c < columns; c++) {
            f.column(c)[r] = rows[r].first[c];
        }
        f.weights()[r] = rows[r].second;
    }
    f.set_rows(rows.size());
    return b;
}

void read(BatchView b, Rows& to)
{
    for (size_t r = 0; r < b.rows(); r++) {
        Row row;
        for (size_t c = 0; c < b.columns(); c++) {
            row.push_back(b.column(c)[r]);
        }
        to.emplace_back(std::move(row), b.weights()[r]);
    }
}

Rows rows_of(BatchView b)
{
    Rows r;
    read(b, r);
    return r;
}

Bag bag(const Rows& rows)
{
    Bag b;
    for (const auto& [r, w]: rows) {
        b[r] += w;
    }
    std::erase_if(b, [](const auto& x) { return x.second == 0; });
    return b;
}

Rows rows_of(const Bag& b) { return Rows(b.begin(), b.end()); }

using Inputs = std::vector<std::vector<Batch>>;       // a port, its batches

// A run on this process's nodes.
Rows run_here(const logos::writ::WritCtr& node, const Inputs& in, size_t frame, size_t columns)
{
    auto n = must(make_node({node.blob_data(), node.blob_size()}));
    CHECK(n->columns_out() == columns);
    CHECK(n->ports() == in.size());
    auto f = must(Batch::make(columns, frame));
    Rows got;
    // Twice, the second after a reset: it must be the same.
    for (int turn = 0; turn < 2; turn++) {
        Rows r;
        for (size_t p = 0; p < in.size(); p++) {
            for (const auto& b: in[p]) {
                must(n->push(p, b.view()));
            }
            must(n->finish(p));
        }
        bool more = true;
        while (more) {
            more = must(n->pull(f.frame()));
            CHECK((!more || f.rows() == frame));      // a frame is full while there is more
            read(f.view(), r);
        }
        n->reset();
        CHECK((turn == 0 || r == got));
        got = std::move(r);
    }
    return got;
}

// The other program, its memory and its pipes.
class Stranger {
public:
    Stranger()
    {
        fd_ = memfd_create("flow", 0);
        REQUIRE(fd_ >= 0);
        REQUIRE(ftruncate(fd_, off_t(SIZE)) == 0);
        base_ = static_cast<uint8_t*>(mmap(nullptr, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0));
        REQUIRE(base_ != MAP_FAILED);
        int in[2], out[2];
        REQUIRE(pipe(in) == 0);
        REQUIRE(pipe(out) == 0);
        const auto fd = std::to_string(fd_), size = std::to_string(SIZE), here = std::to_string(uint64_t(base_));
        pid_ = fork();
        if (pid_ == 0) {
            dup2(in[0], 0);
            dup2(out[1], 1);
            for (int f: {in[0], in[1], out[0], out[1]}) {
                close(f);
            }
            execl(FLOW_STRANGER, FLOW_STRANGER, fd.c_str(), size.c_str(), here.c_str(), nullptr);
            _exit(9);
        }
        close(in[0]);
        close(out[1]);
        to_ = in[1];
        from_ = out[0];
    }
    ~Stranger()
    {
        close(to_);
        close(from_);
        waitpid(pid_, nullptr, 0);
        munmap(base_, SIZE);
        close(fd_);
    }

    Rows run(const logos::writ::WritCtr& node, const Inputs& in, size_t frame, size_t columns)
    {
        used_ = 0;
        ask(flow_test::Command::node, 0, put({node.blob_data(), node.blob_size()}));
        for (size_t p = 0; p < in.size(); p++) {
            for (const auto& b: in[p]) {
                ask(flow_test::Command::push, p, put(b.image()));
            }
            ask(flow_test::Command::finish, p, {});
        }
        const auto empty = must(Batch::make(columns, frame));
        const auto f = put(empty.image());
        Rows r;
        while (ask(flow_test::Command::pull, 0, f)) {
            read(must(BatchView::open(f)), r);
        }
        read(must(BatchView::open(f)), r);
        return r;
    }

private:
    static constexpr size_t SIZE = 64 << 20;

    std::span<uint8_t> put(std::span<const uint8_t> image)
    {
        const size_t at = used_;
        used_ += (image.size() + 63) / 64 * 64;
        REQUIRE(used_ <= SIZE);
        std::memcpy(base_ + at, image.data(), image.size());
        return {base_ + at, image.size()};
    }

    bool ask(uint64_t what, uint64_t port, std::span<const uint8_t> image)
    {
        const flow_test::Command c{what, port, image.empty() ? 0 : uint64_t(image.data() - base_), image.size()};
        REQUIRE(::write(to_, &c, sizeof c) == ssize_t(sizeof c));
        flow_test::Reply r;
        REQUIRE(::read(from_, &r, sizeof r) == ssize_t(sizeof r));
        REQUIRE(r.ok);
        REQUIRE(r.base != uint64_t(base_));
        return r.more;
    }

    int fd_{}, to_{}, from_{};
    pid_t pid_{};
    uint8_t* base_{};
    size_t used_{};
};

// L5: the frames' capacity and the executor do not show. The rows, in their order.
Rows run(Stranger& stranger, const logos::writ::WritCtr& node, const Inputs& in, size_t columns)
{
    const Rows r = run_here(node, in, 100'000, columns);
    for (size_t frame: {1, 7, 1024}) {
        if (frame > 1 || r.size() < 2000) {
            CHECK(run_here(node, in, frame, columns) == r);
        }
    }
    CHECK(stranger.run(node, in, 333, columns) == r);
    return r;
}

// Values of several widths: a few symbols, small integers of both signs, any word.
Word some_word(std::mt19937_64& rnd, unsigned kind)
{
    switch (kind % 4) {
        case 0: return rnd() % 5;
        case 1: return word_of_int(int64_t(rnd() % 2001) - 1000);
        case 2: return rnd() % 4 ? word_of_real(double(rnd() % 100) / 8 - 6) : ~Word{0};
        default: return rnd() % 8 ? rnd() : 42;
    }
}

Rows some_rows(std::mt19937_64& rnd, size_t n, const std::vector<unsigned>& kinds)
{
    Rows r;
    for (size_t i = 0; i < n; i++) {
        if (i && rnd() % 4 == 0) {
            r.push_back(r[rnd() % i]);                // a row again, or its removal
            r.back().second = -r.back().second;
            continue;
        }
        Row row;
        for (unsigned k: kinds) {
            row.push_back(some_word(rnd, k));
        }
        r.emplace_back(std::move(row), int64_t(rnd() % 5) - 2);
    }
    return r;
}

// The rows cut into batches at random places.
std::vector<Batch> cut(std::mt19937_64& rnd, const Rows& rows, size_t columns, size_t parts, bool sort)
{
    std::vector<Rows> to(parts);
    for (const auto& r: rows) {
        to[rnd() % parts].push_back(r);
    }
    std::vector<Batch> b;
    for (const auto& t: to) {
        b.push_back(batch(columns, sort ? rows_of(bag(t)) : t));
    }
    return b;
}

const std::vector<std::vector<unsigned>> SHAPES = {
    {0}, {3}, {0, 1}, {1, 0, 0}, {2, 1}, {3, 0}, {0, 3}, {3, 3, 0}, {0, 0, 0, 0, 0, 0}, {2, 3, 1, 0, 3}, {},
};

}

TEST_CASE("a word's order is its value's (B1)", "[flow]")
{
    const std::vector<int64_t> ints = {INT64_MIN, INT64_MIN + 1, -7, -1, 0, 1, 42, INT64_MAX};
    for (size_t i = 0; i < ints.size(); i++) {
        CHECK(int_of_word(word_of_int(ints[i])) == ints[i]);
        CHECK((i == 0 || word_of_int(ints[i - 1]) < word_of_int(ints[i])));
    }
    using L = std::numeric_limits<double>;
    const std::vector<double> reals = {-L::infinity(), -L::max(), -1.5, -L::denorm_min(), 0.0, L::denorm_min(), 1.5,
                                       L::max(), L::infinity(), L::quiet_NaN()};
    for (size_t i = 0; i < reals.size(); i++) {
        const double back = real_of_word(word_of_real(reals[i]));
        CHECK((reals[i] != reals[i] ? back != back : back == reals[i]));
        CHECK((i == 0 || word_of_real(reals[i - 1]) < word_of_real(reals[i])));
    }
    CHECK(word_of_real(-0.0) == word_of_real(0.0));
    CHECK(word_of_real(-L::quiet_NaN()) == word_of_real(L::quiet_NaN()));
}

TEST_CASE("a batch is a Writ image at any address; a header that lies is refused (B4)", "[flow]")
{
    std::mt19937_64 rnd(1);
    for (const auto& kinds: SHAPES) {
        for (size_t n: {0, 1, 100}) {
            const Rows rows = some_rows(rnd, n, kinds);
            const auto b = batch(kinds.size(), rows);
            const auto fault = logos::writ::check_image(b.image());
            CHECK_FALSE(fault);
            std::vector<uint64_t> elsewhere((b.image().size() + 7) / 8);
            std::memcpy(elsewhere.data(), b.image().data(), b.image().size());
            const std::span<const uint8_t> copy(reinterpret_cast<const uint8_t*>(elsewhere.data()), b.image().size());
            CHECK(rows_of(must(BatchView::open(copy))) == rows);
        }
    }

    const auto b = batch(2, some_rows(rnd, 10, {0, 1}));
    auto lie = [&](size_t word, Word value) {
        std::vector<uint64_t> bytes((b.image().size() + 7) / 8);
        std::memcpy(bytes.data(), b.image().data(), b.image().size());
        bytes[HEADER_AT / 8 + word] = value;
        return bool(BatchView::open({reinterpret_cast<const uint8_t*>(bytes.data()), b.image().size()}));
    };
    CHECK(lie(H_ROWS, 9));
    CHECK_FALSE(lie(H_MAGIC, 0));
    CHECK_FALSE(lie(H_ROWS, 11));
    CHECK_FALSE(lie(H_CAPACITY, 1000));
    CHECK_FALSE(lie(H_CAPACITY, Word{1} << 61));
    CHECK_FALSE(lie(H_COLUMNS, 1000));
    CHECK_FALSE(lie(H_COLUMNS, ~Word{0}));
    CHECK_FALSE(lie(H_WEIGHTS, b.image().size() - 8));
    CHECK_FALSE(lie(H_COLUMN, 44));
    CHECK_FALSE(lie(H_COLUMN + 1, ~Word{0} - 7));
    CHECK_FALSE(BatchView::open(b.image().first(40)));
}

TEST_CASE("sort: the rows consolidated, on any executor (B2, B3)", "[flow]")
{
    std::mt19937_64 rnd(2);
    Stranger stranger;
    for (const auto& kinds: SHAPES) {
        const auto node = must(describe_sort(kinds.size()));
        for (size_t n: {0, 1, 2, 30, 255, 256, 5000, 20000}) {
            const Rows rows = some_rows(rnd, n, kinds);
            for (size_t parts: {1, 3}) {
                Inputs in;
                in.push_back(cut(rnd, rows, kinds.size(), parts, false));
                CHECK(run(stranger, node, in, kinds.size()) == rows_of(bag(rows)));
            }
        }
    }
}

TEST_CASE("merge: sorted batches into one run (B2, B3)", "[flow]")
{
    std::mt19937_64 rnd(3);
    Stranger stranger;
    for (const auto& kinds: SHAPES) {
        const auto node = must(describe_merge(kinds.size()));
        for (size_t n: {0, 1, 2, 40, 3000}) {
            const Rows rows = some_rows(rnd, n, kinds);
            for (size_t parts: {1, 2, 5}) {
                Inputs in;
                in.push_back(cut(rnd, rows, kinds.size(), parts, true));
                CHECK(run(stranger, node, in, kinds.size()) == rows_of(bag(rows)));
                if (parts == 2) {
                    CHECK(rows_of(must(merged(in[0][0].view(), in[0][1].view())).view()) == rows_of(bag(rows)));
                }
            }
        }
    }
}

TEST_CASE("distinct: the rows that enter or leave the set of those counted (B2, B3)", "[flow]")
{
    std::mt19937_64 rnd(8);
    Stranger stranger;
    for (const auto& kinds: SHAPES) {
        const auto node = must(describe_distinct(kinds.size()));
        for (auto [change, there]: std::vector<std::pair<size_t, size_t>>{{0, 50}, {1, 0}, {1, 500}, {40, 40}, {300, 3000}}) {
            const Rows counts = some_rows(rnd, there, kinds);
            Rows changes = some_rows(rnd, change, kinds);
            for (size_t i = 0; i < change && !counts.empty(); i += 2) {        // of rows that are there
                changes[i].first = counts[rnd() % counts.size()].first;
            }
            const Bag before = bag(counts), by = bag(changes);
            Bag want;
            for (const auto& [r, w]: by) {
                const auto at = before.find(r);
                const int64_t had = at == before.end() ? 0 : at->second;
                if ((had > 0) != (had + w > 0)) {
                    want[r] = had > 0 ? -1 : 1;
                }
            }
            Inputs in;
            in.emplace_back();
            in[0].push_back(batch(kinds.size(), rows_of(by)));
            in.push_back(cut(rnd, counts, kinds.size(), 3, true));
            CHECK(run(stranger, node, in, kinds.size()) == rows_of(want));
        }
    }
}

TEST_CASE("extreme: each group's first and last row (B2, B3)", "[flow]")
{
    std::mt19937_64 rnd(9);
    Stranger stranger;
    for (const auto& kinds: SHAPES) {
        for (size_t key = 0; key <= kinds.size(); key++) {
            for (size_t n: {0, 1, 60, 3000}) {
                // Some rows are taken away again, whole groups too.
                Rows rows = some_rows(rnd, n, kinds);
                for (auto& [r, w]: rows) {
                    w = 1;
                }
                for (size_t i = 0; i < n; i++) {
                    if (rnd() % 3 == 0) {
                        rows.emplace_back(rows[i].first, -1);
                    }
                }
                const auto group = [&](const auto& r) { return std::vector<Word>(r.begin(), r.begin() + ptrdiff_t(key)); };
                Bag groups;
                for (const auto& [r, w]: rows) {
                    groups[group(r)] = 1;
                }
                groups[std::vector<Word>(key, 7)] = 1;
                std::map<std::vector<Word>, std::vector<Word>> first, last;
                for (const auto& [r, w]: bag(rows)) {
                    if (w > 0) {
                        first.emplace(group(r), r);
                        last[group(r)] = r;
                    }
                }
                Inputs in;
                in.push_back({});
                in[0].push_back(batch(key, rows_of(groups)));
                in.push_back(cut(rnd, rows, kinds.size(), 4, true));
                for (const bool at_end: {false, true}) {
                    Bag want;
                    for (const auto& [g, r]: at_end ? last : first) {
                        want[r] = 1;
                    }
                    CHECK(run(stranger, must(describe_extreme(kinds.size(), key, at_end)), in, kinds.size()) == rows_of(want));
                }
            }
        }
    }
}

TEST_CASE("join: the pairs equal in the key (B2, B3)", "[flow]")
{
    std::mt19937_64 rnd(4);
    Stranger stranger;
    struct Case {
        std::vector<unsigned> left, right;
        size_t key;
        std::vector<uint32_t> out;
    };
    const std::vector<Case> cases = {
        {{0}, {0}, 1, {0}},
        {{1, 0}, {1, 3}, 1, {3, 1, 0}},
        {{0, 1, 3}, {0, 1}, 2, {0, 1, 2, 3, 4}},
        {{0, 3}, {0}, 0, {1, 2}},
        {{1}, {1, 2}, 1, {}},
    };
    for (const auto& c: cases) {
        const auto node = must(describe_join(c.left.size(), c.right.size(), c.key, c.out));
        for (auto [nl, nr]: std::vector<std::pair<size_t, size_t>>{{0, 10}, {10, 0}, {1, 200}, {200, 1}, {150, 150}, {3, 2000}}) {
            const Rows left = some_rows(rnd, nl, c.left), right = some_rows(rnd, nr, c.right);
            Bag want;
            for (const auto& [l, lw]: bag(left)) {
                for (const auto& [r, rw]: bag(right)) {
                    if (std::equal(l.begin(), l.begin() + ptrdiff_t(c.key), r.begin())) {
                        Row o;
                        for (uint32_t i: c.out) {
                            o.push_back(i < l.size() ? l[i] : r[i - l.size()]);
                        }
                        want[o] += lw * rw;
                    }
                }
            }
            std::erase_if(want, [](const auto& x) { return x.second == 0; });
            for (size_t parts: {1, 3}) {
                Inputs in;
                in.push_back(cut(rnd, left, c.left.size(), parts, true));
                in.push_back(cut(rnd, right, c.right.size(), parts, true));
                CHECK(bag(run(stranger, node, in, c.out.size())) == want);
            }
        }
    }
}

TEST_CASE("select: conditions and computed columns (B2, B3)", "[flow]")
{
    std::mt19937_64 rnd(5);
    Stranger stranger;
    const Rows rows = some_rows(rnd, 3000, {0, 1, 2, 1});
    // Registers: 0-3 the columns, 4 the constant 10, 5 the constant 2.0, then the code's.
    const std::vector<Word> consts = {word_of_int(10), word_of_real(2.0)};
    const auto i = [](Word w) { return int_of_word(w); };
    const auto r = [](Word w) { return real_of_word(w); };
    struct Case {
        std::vector<SelectOp> code;
        std::optional<uint32_t> keep;
        std::vector<uint32_t> out;
        std::function<std::optional<Row>(const Row&)> want;
    };
    const std::vector<Case> cases = {
        {{}, {}, {3, 0}, [&](const Row& x) { return Row{x[3], x[0]}; }},
        {{{Op::eq, 1, 3}}, 6, {1}, [&](const Row& x) { return x[1] == x[3] ? std::optional(Row{x[1]}) : std::nullopt; }},
        {{{Op::lt, 1, 4}, {Op::le, 4, 3}, {Op::band, 6, 7}}, 8, {0, 1, 4},
         [&](const Row& x) { return i(x[1]) < 10 && 10 <= i(x[3]) ? std::optional(Row{x[0], x[1], word_of_int(10)}) : std::nullopt; }},
        {{{Op::ne, 1, 4}, {Op::lt, 2, 5}, {Op::bor, 6, 7}, {Op::bnot, 8}}, 9, {1, 2},
         [&](const Row& x) { return !(i(x[1]) != 10 || r(x[2]) < 2.0) ? std::optional(Row{x[1], x[2]}) : std::nullopt; }},
        {{{Op::iadd, 1, 3}, {Op::isub, 1, 3}, {Op::imul, 6, 7}}, {}, {6, 7, 8},
         [&](const Row& x) {
             const int64_t a = i(x[1]), b = i(x[3]);
             return Row{word_of_int(a + b), word_of_int(a - b), word_of_int((a + b) * (a - b))};
         }},
        {{{Op::itof, 1}, {Op::fadd, 6, 2}, {Op::fsub, 6, 2}, {Op::fmul, 7, 5}, {Op::fdiv, 6, 2}}, {}, {7, 8, 9, 10},
         [&](const Row& x) {
             const double a = double(i(x[1])), b = r(x[2]);
             return Row{word_of_real(a + b), word_of_real(a - b), word_of_real((a + b) * 2.0), word_of_real(a / b)};
         }},
    };
    for (const auto& c: cases) {
        const auto node = must(describe_select(4, consts, c.code, c.keep, c.out));
        Rows want;
        for (const auto& [row, w]: rows) {
            if (auto o = c.want(row)) {
                want.emplace_back(*o, w);
            }
        }
        Inputs in;
        in.emplace_back();
        in[0].push_back(batch(4, rows));
        CHECK(run(stranger, node, in, c.out.size()) == want);
        Inputs parts;
        parts.push_back(cut(rnd, rows, 4, 4, false));
        CHECK(bag(run(stranger, node, parts, c.out.size())) == bag(want));
    }
}

TEST_CASE("an arrangement is the sum of its changes, in few sorted runs (B5)", "[flow]")
{
    std::mt19937_64 rnd(6);
    // Changes of some sizes, a value's range, and how often a change takes rows away.
    struct Case {
        std::vector<size_t> sizes;
        size_t steps;
        uint64_t range;
        unsigned removals;
    };
    size_t again = 0;
    const std::vector<Case> cases = {
        {{1}, 6000, 1 << 20, 0}, {{1}, 4000, 50, 50}, {{1, 3, 200}, 600, 5000, 40}, {{1024, 1025, 1}, 60, 1 << 20, 30},
        {{1, 9000, 300}, 60, 1 << 14, 45},
    };
    for (const auto& c: cases) {
        auto a = must(Arrangement::make(2));
        Bag want;
        std::vector<Row> there;
        std::map<uint64_t, Rows> sealed;
        for (size_t step = 0; step < c.steps; step++) {
            Bag change;
            for (size_t i = c.sizes[rnd() % c.sizes.size()]; i > 0; i--) {
                if (!there.empty() && rnd() % 100 < c.removals) {
                    std::swap(there[rnd() % there.size()], there.back());
                    change[there.back()]--;
                    there.pop_back();
                }
                else {
                    there.push_back(Row{rnd() % c.range, rnd() % 3});
                    change[there.back()]++;
                }
            }
            std::erase_if(change, [](const auto& x) { return x.second == 0; });
            for (const auto& [r, w]: change) {
                if ((want[r] += w) == 0) {
                    want.erase(r);
                }
            }
            must(a.add(batch(2, rows_of(change)).view()));
            if (step % 50 && step + 1 != c.steps) {
                continue;
            }
            Rows all;
            size_t rows = 0;
            std::map<uint64_t, Rows> now;
            for (const auto& run: a.runs()) {
                const Rows r = rows_of(run.rows);
                CHECK(r == rows_of(bag(r)));                   // sorted, no row twice, no weight 0
                rows += r.size();
                all.insert(all.end(), r.begin(), r.end());
                if (run.number) {
                    CHECK((!sealed.contains(run.number) || sealed[run.number] == r));    // never changed
                    now[run.number] = r;
                }
            }
            sealed = std::move(now);
            CHECK(bag(all) == want);
            CHECK(a.rows() == rows);
            CHECK(a.runs().size() <= 1 + 2 * size_t(std::bit_width(rows / Arrangement::YOUNG) + 1));
            if (rnd() % 4 == 0) {
                // Put together again of copies of its runs, it goes on; what it seals from now on has other numbers.
                std::vector<Arrangement::Sealed> runs;
                for (const auto& run: a.runs()) {
                    runs.push_back({run.number, batch(2, rows_of(run.rows))});
                }
                a = must(Arrangement::of(2, std::move(runs)));
                all.clear();
                for (const auto& run: a.runs()) {
                    const Rows r = rows_of(run.rows);
                    all.insert(all.end(), r.begin(), r.end());
                    CHECK((!run.number || !sealed.contains(run.number) || sealed[run.number] == r));
                    again += sealed.contains(run.number);
                }
                CHECK(bag(all) == want);
            }
        }
        CHECK(a.rows() < 2 * want.size() + 4 * Arrangement::YOUNG + 9000 * 2);
    }
    CHECK(again > 20);
    auto a = must(Arrangement::make(2));
    CHECK_FALSE(a.add(batch(1, {{{1}, 1}}).view()));
    std::vector<Arrangement::Sealed> narrow;
    narrow.push_back({1, batch(1, {{{1}, 1}})});
    CHECK_FALSE(Arrangement::of(2, std::move(narrow)));
}

TEST_CASE("an arrangement takes the memory of its rows (B7)", "[flow]")
{
    auto a = must(Arrangement::make(3));
    CHECK(a.bytes() == 0);
    CHECK(a.runs().empty());
    const auto change = [&](size_t from, size_t to, int64_t w) {
        Rows r;
        for (size_t i = from; i < to; i++) {
            r.emplace_back(Row{i, i * 7, 1}, w);
        }
        must(a.add(batch(3, r).view()));
    };
    // By one, by some, at once: with room for no more than twice as many, and the header.
    const auto fits = [&] {
        INFO(a.rows() << " rows, " << a.bytes() << " bytes");
        CHECK(a.bytes() <= 512 + 2 * 32 * std::max<size_t>(a.rows(), 8));
    };
    for (size_t i = 0; i < 300; i++) {
        change(i, i + 1, 1);
        fits();
    }
    change(300, 500, 1);
    fits();
    // What goes leaves no room behind it, in a table that one frame holds.
    change(3, 500, -1);
    CHECK(a.rows() == 3);
    fits();
    for (size_t i = 0; i < 3; i++) {
        change(i, i + 1, -1);
    }
    CHECK(a.bytes() == 0);
    change(0, 600, 1);
    for (size_t i = 0; i < 595; i++) {
        change(i, i + 1, -1);
    }
    CHECK(a.rows() == 5);
    CHECK(a.bytes() <= 512 + 8 * 2 * 32 * 5);       // by one, not at each
}

TEST_CASE("an arrangement keeps nothing of many rows that went again (B7)", "[flow]")
{
    for (const size_t some: {0, 5, 700, 3000}) {
        INFO(some << " rows stay");
        auto a = must(Arrangement::make(3));
        const auto change = [&](size_t from, size_t to, int64_t w) {
            Rows r;
            for (size_t i = from; i < to; i++) {
                r.emplace_back(Row{i * 7919 % 100'003, i, 1}, w);
            }
            must(a.add(batch(3, r).view()));
        };
        change(0, some, 1);
        for (size_t i = 0; i < 20; i++) {
            change(some + i * 1000, some + (i + 1) * 1000, 1);
        }
        CHECK(a.rows() == some + 20'000);
        for (size_t i = 0; i < 20; i++) {
            change(some + i * 1000, some + (i + 1) * 1000, -1);
        }
        INFO(a.rows() << " rows, " << a.bytes() << " bytes");
        CHECK(a.rows() <= 2 * some);
        CHECK(a.bytes() <= 512 + 4 * 32 * std::max<size_t>(2 * some, 8));
        int64_t sum = 0;
        for (const auto& run: a.runs()) {
            for (size_t i = 0; i < run.rows.rows(); i++) {
                sum += run.rows.weights()[i];
            }
        }
        CHECK(sum == int64_t(some));
    }
}

TEST_CASE("frames: a thread keeps some for whoever runs on it (B7)", "[flow]")
{
    drop_spare();
    CHECK(spare_bytes() == 0);
    for (const size_t rows: {0, 1, 8, 9, 100, 512, 513, 1024}) {
        INFO(rows);
        auto f = must(take_frame(3, rows));
        CHECK(f.columns() == 3);
        CHECK(f.rows() == 0);
        CHECK(f.frame().capacity() == frame_size(rows));
        CHECK(frame_size(rows) >= rows);
        f.frame().set_rows(rows);
        const auto* const at = f.view().column(0);
        give_frame(std::move(f));
        auto again = must(take_frame(3, rows));
        CHECK(again.view().column(0) == at);        // the same one, empty
        CHECK(again.rows() == 0);
        give_frame(std::move(again));
    }
    // Of a size that is not a frame's: freed.
    const size_t before = spare_bytes();
    give_frame(must(Batch::make(3, 100)));
    give_frame(must(Batch::make(3, 2048)));
    give_frame(must(Batch::make(3, 0)));
    give_frame({});
    CHECK(spare_bytes() == before);
    // No more than so much, whatever comes; what nobody asks for makes place for what they do.
    for (const size_t columns: {1, 5, 40}) {
        std::vector<Batch> many;
        for (size_t i = 0; i < 1000; i++) {
            many.push_back(must(take_frame(columns)));
        }
        for (auto& f: many) {
            give_frame(std::move(f));
        }
        CHECK(spare_bytes() < 6 << 20);
        auto f = must(take_frame(columns));
        const auto* const at = f.view().column(0);
        give_frame(std::move(f));
        CHECK(must(take_frame(columns)).view().column(0) == at);
    }
    // One thread takes, another gives, and ends; and what a thread's own objects give at its end is freed.
    std::vector<Batch> theirs;
    std::thread([&] {
        struct Last {
            Batch f;
            ~Last() { give_frame(std::move(f)); }
        };
        static thread_local Last last;
        last.f = take_frame(2).value();
        for (int i = 0; i < 10; i++) {
            theirs.push_back(take_frame(2, 16).value());
        }
        give_frame(std::move(theirs.back()));
        theirs.pop_back();
    }).join();
    drop_spare();
    for (auto& f: theirs) {
        give_frame(std::move(f));
    }
    CHECK(spare_bytes() > 0);
    drop_spare();
    CHECK(spare_bytes() == 0);
}

TEST_CASE("nodes that take turns, each in one thread or another, give what each gives alone (B7)", "[flow]")
{
    std::mt19937_64 rnd(11);
    const std::vector<Word> consts = {word_of_int(3), word_of_int(40)};
    const std::vector<SelectOp> code = {{Op::iadd, 1, 2}, {Op::lt, 0, 3}, {Op::imul, 4, 1}};
    const std::vector<uint32_t> joined = {0, 1, 2}, selected = {6, 2, 0};
    struct Running {
        std::unique_ptr<Node> node;
        Inputs in;
        Batch frame;
        Rows want, got;
        bool more = true;
    };
    std::vector<Running> all;
    for (int i = 0; i < 60; i++) {
        Inputs in;
        const auto rows = [&](size_t columns, bool sort, size_t parts) {
            return cut(rnd, some_rows(rnd, 1 + rnd() % 3000, std::vector<unsigned>(columns, 1)), columns, parts, sort);
        };
        Expected<logos::writ::WritCtr> d = describe_sort(2);
        size_t columns = 2;
        switch (i % 5) {
            case 0: in.push_back(rows(2, false, 3)); break;
            case 1:
                d = describe_merge(2);
                in.push_back(rows(2, true, 2 + rnd() % 2));
                break;
            case 2:
                d = describe_join(2, 2, 1, joined);
                in.push_back(rows(2, true, 1));
                in.push_back(rows(2, true, 2));
                columns = 3;
                break;
            case 3:
                d = describe_select(2, consts, code, 5, selected);
                in.push_back(rows(2, false, 2));
                columns = 3;
                break;
            default:
                d = describe_distinct(2);
                in.push_back(rows(2, true, 1));
                in.push_back(rows(2, true, 2));
        }
        const auto doc = must(std::move(d));
        Running r{must(make_node({doc.blob_data(), doc.blob_size()})), std::move(in), must(Batch::make(columns, 1 + rnd() % 700)), {}, {}};
        r.want = run_here(doc, r.in, r.frame.frame().capacity(), columns);
        for (size_t p = 0; p < r.in.size(); p++) {
            for (const auto& b: r.in[p]) {
                must(r.node->push(p, b.view()));
            }
            must(r.node->finish(p));
        }
        all.push_back(std::move(r));
    }
    // Some at a time, each in a thread of its own, from one pull to the next in another.
    for (bool any = true; any;) {
        any = false;
        std::vector<std::thread> threads;
        for (auto& r: all) {
            if (!r.more) {
                continue;
            }
            any = true;
            const auto pull = [&r] {
                auto more = r.node->pull(r.frame.frame());
                read(r.frame.view(), r.got);
                r.more = more && *more;
                if (!r.more) {
                    r.node->reset();
                }
            };
            if (rnd() % 8 == 0) {
                threads.emplace_back(pull);
            }
            else {
                pull();
            }
        }
        for (auto& t: threads) {
            t.join();
        }
    }
    for (const auto& r: all) {
        CHECK(r.got == r.want);
    }
}

TEST_CASE("symbols: a number a text, freed when no batch has it (B6)", "[flow]")
{
    Symbols s;
    std::map<std::string, Word> want;
    auto text = [](size_t i) { return "symbol " + std::to_string(i * i); };
    for (size_t i = 0; i < 3000; i++) {
        want[text(i)] = s.intern(text(i));
        CHECK(s.intern(text(i / 2)) == want[text(i / 2)]);
    }
    CHECK(s.size() == 3000);
    CHECK(s.sweep_due());
    CHECK_FALSE(s.find("another"));
    // Every third stays: its number and text; the others' numbers are given again.
    std::vector<Word> kept;
    for (size_t i = 0; i < 3000; i += 3) {
        kept.push_back(want[text(i)]);
    }
    s.mark(std::span(kept).first(400));
    s.mark(std::span(kept).subspan(400));
    CHECK(s.sweep() == 2000);
    CHECK_FALSE(s.sweep_due());
    CHECK(s.size() == 1000);
    for (size_t i = 0; i < 3000; i++) {
        const auto w = s.find(text(i));
        CHECK(bool(w) == (i % 3 == 0));
        CHECK((!w || (*w == want[text(i)] && s.text(*w) == text(i))));
    }
    Word most = 0;
    for (size_t i = 0; i < 2000; i++) {
        const Word w = s.intern("new " + std::to_string(i));
        most = std::max(most, w);
        CHECK(s.text(w) == "new " + std::to_string(i));
    }
    CHECK(most < 3000);
    CHECK(s.text(want[text(3)]) == text(3));
}

TEST_CASE("symbols: a copy kept by what was touched, and put back (B6)", "[flow]")
{
    std::mt19937_64 rnd(7);
    Symbols s;
    CHECK(s.touched().empty());
    s.watch();
    std::map<Word, std::string> copy;
    for (int round = 0; round < 30; round++) {
        std::vector<Word> used;
        for (int i = 0; i < 700; i++) {
            const Word w = s.intern("text " + std::string(rnd() % 40, 'x') + std::to_string(rnd() % 3000));
            if (rnd() % 3) used.push_back(w);
        }
        if (round % 3 == 0) {
            s.mark(used);
            s.sweep();
        }
        const auto touched = s.touched();
        CHECK(std::ranges::is_sorted(touched));
        CHECK(std::ranges::adjacent_find(touched) == touched.end());
        for (const Word w: touched) {
            if (s.used(w)) copy[w] = s.text(w);
            else copy.erase(w);
        }
        CHECK(s.touched().empty());
        CHECK(copy.size() == s.size());
        // Into one that has others already, in any order.
        std::vector<std::pair<Word, std::string_view>> texts(copy.begin(), copy.end());
        std::ranges::shuffle(texts, rnd);
        Symbols put;
        put.intern("another");
        put.restore(texts);
        CHECK(put.size() == copy.size());
        CHECK_FALSE(put.find("another"));
        for (const auto& [w, text]: copy) {
            CHECK((put.used(w) && put.text(w) == text && put.find(text) == w && put.intern(text) == w));
        }
        const Word fresh = put.intern("new");
        CHECK_FALSE(copy.contains(fresh));
        CHECK((copy.empty() || fresh <= copy.rbegin()->first + 1));
        if (round % 5 == 4) {
            s.restore(texts);
        }
    }
}

TEST_CASE("a misuse of a node is refused in its terms", "[flow]")
{
    auto message = [](const auto& e) { return e ? std::string("accepted") : std::string(e.error().message()); };
    auto node_of = [&](Expected<logos::writ::WritCtr> d) {
        const auto doc = must(std::move(d));
        return make_node({doc.blob_data(), doc.blob_size()});
    };
    using V = std::vector<uint32_t>;
    CHECK(message(node_of(describe_join(2, 1, 2, V{0}))) ==
          "a node's description: Join: a key of more columns than a side has");
    CHECK(message(node_of(describe_join(2, 1, 1, V{3}))) ==
          "a node's description: Join: a column it puts out is of neither side");
    const std::vector<SelectOp> early = {{Op::eq, 0, 2}};
    CHECK(message(node_of(describe_select(2, {}, early, 2, V{0}))) ==
          "a node's description: Select: operation 0 reads a register that comes after it");
    const std::vector<SelectOp> none = {{Op(99), 0, 1}};
    CHECK(message(node_of(describe_select(2, {}, none, {}, V{0}))) == "a node's description: Select: there is no operation 99");
    CHECK_FALSE(make_node(std::vector<uint8_t>(64, 0xff)));

    auto n = must(node_of(describe_sort(2)));
    const auto one = batch(1, {{{1}, 1}});
    CHECK(message(n->push(0, one.view())) == "port 0 takes 2 columns, not 1");
    CHECK(message(n->push(1, one.view())) == "the node has 1 ports: there is no port 1");
    auto f = must(Batch::make(2, 4));
    CHECK(message(n->pull(f.frame())) == "a pull before port 0 is finished");
    must(n->finish(0));
    const auto two = batch(2, {{{1, 2}, 1}});
    CHECK(message(n->push(0, two.view())) == "port 0 is finished: a batch for it comes after a reset");
    auto narrow = must(Batch::make(1, 4));
    CHECK(message(n->pull(narrow.frame())) == "a frame of 1 columns and room for 4 rows: the node puts out 2 columns");
    CHECK_FALSE(must(n->pull(f.frame())));
    CHECK(f.rows() == 0);
}
