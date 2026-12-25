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

// The dataflow's operators (docs/flow-design.md, 7) against the engine's row store and the
// first column batches, on the same rows: batch_bench's, (i64, i64, symbol). Instructions
// a row, by perf's counter around the operator alone.
//
//   flow_bench [n]

#include <memoria/ee/batch.hpp>
#include <memoria/ee/store.hpp>
#include <memoria/ee/values.hpp>
#include <memoria/flow/arrangement.hpp>
#include <memoria/flow/node.hpp>
#include <memoria/flow/symbols.hpp>

#include <fmt/format.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <linux/perf_event.h>
#include <random>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

namespace flow = memoria::flow;
namespace ee = memoria::ee;

namespace {

class Counter {
public:
    explicit Counter(uint64_t what)
    {
        perf_event_attr a{};
        a.type = PERF_TYPE_HARDWARE;
        a.size = sizeof a;
        a.config = what;
        a.disabled = 1;
        a.exclude_kernel = 1;
        a.exclude_hv = 1;
        fd_ = int(syscall(SYS_perf_event_open, &a, 0, -1, -1, 0));
        if (fd_ < 0) {
            fmt::print(stderr, "no perf counter: {}\n", std::strerror(errno));
            std::exit(1);
        }
    }
    void start() { ioctl(fd_, PERF_EVENT_IOC_RESET, 0); ioctl(fd_, PERF_EVENT_IOC_ENABLE, 0); }
    uint64_t stop()
    {
        ioctl(fd_, PERF_EVENT_IOC_DISABLE, 0);
        uint64_t v = 0;
        return read(fd_, &v, sizeof v) == sizeof v ? v : 0;
    }

private:
    int fd_;
};

template <typename T>
T must(memoria::Expected<T> v)
{
    if (!v) {
        fmt::print(stderr, "{}\n", memoria::to_string(v.error()));
        std::exit(1);
    }
    return std::move(*v);
}

void must(memoria::Expected<void> v)
{
    if (!v) {
        std::exit(1);
    }
}

struct Tuple {
    int64_t a, b;
    uint32_t s;
};

// The columns in the order `key` first: a, b or b, a; the symbol last.
flow::Batch batch_of(const std::vector<Tuple>& ts, bool b_first, bool symbol_second)
{
    auto b = must(flow::Batch::make(3, ts.size()));
    auto f = b.frame();
    for (size_t i = 0; i < ts.size(); i++) {
        const flow::Word x = flow::word_of_int(ts[i].a), y = flow::word_of_int(ts[i].b), s = ts[i].s;
        const flow::Word first = b_first ? y : x, other = b_first ? x : y;
        f.column(0)[i] = first;
        f.column(1)[i] = symbol_second ? s : other;
        f.column(2)[i] = symbol_second ? other : s;
        f.weights()[i] = 1;
    }
    f.set_rows(ts.size());
    return b;
}

std::unique_ptr<flow::Node> node_of(memoria::Expected<logos::writ::WritCtr> d)
{
    const auto doc = must(std::move(d));
    return must(flow::make_node({doc.blob_data(), doc.blob_size()}));
}

size_t drain(flow::Node& n, flow::Batch& frame)
{
    size_t rows = 0;
    for (bool more = true; more;) {
        more = must(n.pull(frame.frame()));
        rows += frame.rows();
    }
    return rows;
}

}

int main(int argc, char** argv)
{
    const size_t n = argc > 1 ? size_t(std::atoll(argv[1])) : 100000;
    std::mt19937_64 rng(42);
    std::vector<Tuple> A, B;
    for (auto* v: {&A, &B}) {
        for (size_t i = 0; i < n; i++) {
            v->push_back(Tuple{int64_t(rng() % std::max<size_t>(n / 4, 4)), int64_t(rng() % std::max<size_t>(n / 4, 4)),
                               uint32_t(rng() % std::max<size_t>(n / 50, 16))});
        }
    }
    Counter instructions(PERF_COUNT_HW_INSTRUCTIONS);
    fmt::print("{} rows\n{:<44} {:>10} {:>10} {:>10}\n", n, "", "instr/row", "ns/row", "out");
    // The best of three: the first warms the memory.
    auto line = [&](const char* what, size_t rows, auto&& prepare, auto&& fn) {
        uint64_t best = ~uint64_t{0};
        double ns = 1e300;
        size_t out = 0;
        for (int i = 0; i < 3; i++) {
            prepare();
            const auto t = std::chrono::steady_clock::now();
            instructions.start();
            out = fn();
            best = std::min(best, instructions.stop());
            ns = std::min(ns, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t).count());
        }
        fmt::print("{:<44} {:>10.1f} {:>10.1f} {:>10}\n", what, double(best) / double(rows), ns / double(rows), out);
    };
    auto nothing = [] {};

    // Build.
    ee::Store store(3);
    const ee::Store none(3);
    auto fill = [&](ee::Store& s, const std::vector<Tuple>& ts) {
        for (const auto& t: ts) {
            const ee::Word w[3] = {ee::from_i64(t.a), ee::from_i64(t.b), ee::Word(t.s)};
            s.insert(w);
        }
        return s.size();
    };
    line("build: hash store", n, [&] { store = none; }, [&] { return fill(store, A); });
    const ee::BatchLayout layout({ee::Phys::i64, ee::Phys::i64, ee::Phys::i64});
    auto old_batch = [&](const std::vector<Tuple>& ts) {
        ee::BatchBuilder bb(layout, ee::Format::columns);
        for (const auto& t: ts) {
            const uint64_t c[3] = {uint64_t(t.a), uint64_t(t.b), t.s};
            bb.append(c);
        }
        return must(bb.seal());
    };
    line("build: first column batch, no texts", n, nothing, [&] { return old_batch(A).size(); });
    const auto a = batch_of(A, false, true), b = batch_of(B, true, true);
    const flow::BatchView av[] = {a.view()}, bv[] = {b.view()};
    flow::Batch as, bs;
    line("build: sorted()", n, nothing, [&] { as = must(flow::sorted(av, 3)); return as.rows(); });
    bs = must(flow::sorted(bv, 3));
    auto frame = must(flow::Batch::make(3, 4096));
    auto sort = node_of(flow::describe_sort(3));
    line("build: Sort, frames of 4096", n, nothing, [&] {
        sort->reset();
        must(sort->push(0, a.view()));
        must(sort->finish(0));
        return drain(*sort, frame);
    });

    // Merge.
    const auto oa = old_batch(A), ob = old_batch(B);
    line("merge: first column batch", oa.size() + ob.size(), nothing, [&] { return must(ee::merge(oa, ob)).size(); });
    line("merge: merged()", as.rows() + bs.rows(), nothing, [&] { return must(flow::merged(as.view(), bs.view())).rows(); });
    auto merge = node_of(flow::describe_merge(3));
    line("merge: Merge, frames of 4096", as.rows() + bs.rows(), nothing, [&] {
        merge->reset();
        must(merge->push(0, as.view()));
        must(merge->push(0, bs.view()));
        must(merge->finish(0));
        return drain(*merge, frame);
    });

    // Join A.a = B.b, A.s = B.s: both arranged by the key.
    ee::Store sa(3), sb(3), ca(3);
    fill(sa, A);
    fill(sb, B);
    line("join: hash store, its index built", sb.size(), [&] { ca = sa; }, [&] {
        size_t out = 0;
        for (size_t j = 0; j < sb.size(); j++) {
            const auto t = sb.row(j);
            const ee::Word key[1] = {t[1]};
            if (auto* rows = ca.candidates(1, key)) {
                for (auto r: *rows) {
                    out += ca.row(r)[2] == t[2];
                }
            }
        }
        return out;
    });
    const uint32_t cols[] = {0, 2, 5};
    auto join = node_of(flow::describe_join(3, 3, 2, cols));
    auto run_join = [&](const flow::Batch& l, const flow::Batch& r) {
        join->reset();
        must(join->push(0, l.view()));
        must(join->push(1, r.view()));
        must(join->finish(0));
        must(join->finish(1));
        return drain(*join, frame);
    };
    line("join: Join, few matches", as.rows() + bs.rows(), nothing, [&] { return run_join(as, bs); });
    auto wide = node_of(flow::describe_join(3, 3, 1, cols));
    line("join: Join, four matches a row", bs.rows() * 4, nothing, [&] {
        wide->reset();
        must(wide->push(0, as.view()));
        must(wide->push(1, bs.view()));
        must(wide->finish(0));
        must(wide->finish(1));
        return drain(*wide, frame);
    });
    // An event: one row against the whole of B.
    const std::vector<Tuple> one(A.begin(), A.begin() + 1);
    const auto e = batch_of(one, false, true);
    line("event: sorted(), one row", 1, nothing, [&] { return must(flow::sorted(std::array{e.view()}, 3)).rows(); });
    line("event: Sort, one row", 1, nothing, [&] {
        sort->reset();
        must(sort->push(0, e.view()));
        must(sort->finish(0));
        return drain(*sort, frame);
    });
    line("event: Join, one row", 1, nothing, [&] { return run_join(e, bs); });

    // An arrangement of n rows that came one by one: a row more, and a row joined with it.
    auto arranged = must(flow::Arrangement::make(3));
    const size_t events = std::min<size_t>(n, 20000);
    line("arrangement: a row added, of the first n", n, [&] { arranged = must(flow::Arrangement::make(3)); }, [&] {
        auto r = batch_of(one, false, true);
        const flow::Frame f = r.frame();
        for (const auto& t: A) {
            f.column(0)[0] = flow::word_of_int(t.a);
            f.column(1)[0] = t.s;
            f.column(2)[0] = flow::word_of_int(t.b);
            must(arranged.add(r.view()));
        }
        return arranged.runs().size();
    });
    line("arrangement: a row joined with it", events, nothing, [&] {
        auto r = batch_of(one, false, true);
        const flow::Frame f = r.frame();
        size_t out = 0;
        for (size_t i = 0; i < events; i++) {
            f.column(0)[0] = flow::word_of_int(B[i].b);
            f.column(1)[0] = B[i].s;
            join->reset();
            must(join->push(0, r.view()));
            for (const auto& run: arranged.runs()) {
                must(join->push(1, run.rows));
            }
            must(join->finish(0));
            must(join->finish(1));
            out += drain(*join, frame);
        }
        return out;
    });
    flow::Symbols symbols;
    std::vector<std::string> texts;
    for (size_t i = 0; i < n; i++) {
        texts.push_back("symbol-" + std::to_string(rng() % n));
    }
    auto intern = [&] {
        for (const auto& t: texts) {
            symbols.intern(t);
        }
        return symbols.size();
    };
    line("symbols: a text, new or not", n, [&] { symbols = {}; }, intern);
    line("symbols: a known text", n, nothing, intern);

    // Select: s < 1000 and a <> b, with a + b.
    const flow::Word consts[] = {1000};
    const flow::SelectOp code[] = {{flow::Op::lt, 1, 3}, {flow::Op::ne, 0, 2}, {flow::Op::band, 4, 5}, {flow::Op::iadd, 0, 2}};
    const uint32_t outs[] = {0, 1, 7};
    auto select = node_of(flow::describe_select(3, consts, code, 6, outs));
    line("select: two conditions, a sum", n, nothing, [&] {
        select->reset();
        must(select->push(0, a.view()));
        must(select->finish(0));
        return drain(*select, frame);
    });
    return 0;
}
