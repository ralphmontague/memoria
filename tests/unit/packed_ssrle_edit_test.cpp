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

// PackedSSRLESeqSO's edits (docs/packed-performance.md, 5.24): an insert, a removal or an
// update that ends where its layout meets the old one leaves the code units of the whole
// sequence compacted and laid out again, the symbols of a model, and a right index.

#include <memoria/core/packed/sseq/packed_ssrle_seq.hpp>
#include <memoria/core/packed/tools/packed_struct_ptrs.hpp>

#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace memoria;

namespace {

template <typename Seq>
struct Edits {
    using Run    = typename Seq::SymbolsRunT;
    using Traits = typename Seq::RunTraits;
    using Unit   = typename Seq::CodeUnitT;
    using Holder = PkdStructHolder<Seq>;

    std::unique_ptr<Holder> holder = Holder::make_empty_unique(256 * 1024);
    std::vector<uint8_t> model;
    std::mt19937_64 rng;
    size_t met{};      // edits that left the units after them

    explicit Edits(uint64_t seed): rng(seed) {}

    size_t below(size_t n) { return n ? size_t(rng() % n) : 0; }

    static void decode(const std::vector<Run>& runs, std::vector<uint8_t>& out)
    {
        for (const Run& r: runs) {
            for (size_t c = 0; c < r.full_run_length(); c++) out.push_back(uint8_t(r.symbol(c % r.pattern_length())));
        }
    }

    // `mean`: of the runs' lengths; now and then a pattern repeated.
    std::vector<Run> random_runs(size_t runs, size_t mean)
    {
        std::vector<Run> r;
        for (size_t c = 0; c < runs; c++) {
            if (below(4) == 0) {
                const size_t len = 2 + below(2);
                r.emplace_back(len, below(size_t{1} << (len * Seq::BitsPerSymbol)), 1 + below(mean));
            }
            else {
                r.emplace_back(1, below(Seq::AlphabetSize), 1 + below(2 * mean));
            }
        }
        return r;
    }

    std::vector<Unit> units() const
    {
        const Seq* seq = holder->get_ptr();
        const auto s = seq->iterator().span();
        return {s.begin(), s.end()};
    }

    // The runs of the segments about `unit`, each with its unit.
    static std::string runs_at(const std::vector<Unit>& units, size_t unit)
    {
        std::string r;
        const size_t from = unit < 64 ? 0 : unit / 32 * 32 - 32;
        for (auto ii = Seq::iterator_from(Span<const Unit>(units.data(), units.size())); !ii.is_eos() && ii.idx() < unit + 24;) {
            const Run run = ii.get();
            if (run) {
                if (ii.idx() >= from) r += std::to_string(ii.idx()) + ":" + run.to_string() + " ";
                ii.next();
            }
            else if (run.is_padding()) ii.next(run.run_length());
            else break;
        }
        return r;
    }

    // The whole sequence with [start, end) replaced, compacted and laid out from its start.
    std::vector<Unit> rewritten(size_t start, size_t end, const std::vector<Run>& runs) const
    {
        std::vector<Run> all, rest;
        size_t at = 0;
        for (const Run& run: holder->get_ptr()->iterator().as_vector()) {
            const size_t size = run.full_run_length();
            if (at < start) {
                const auto parts = run.split(std::min(start - at, size));
                for (const Run& r: parts.left.span()) all.push_back(r);
            }
            if (at + size > end) {
                const auto parts = run.split(end > at ? end - at : 0);
                for (const Run& r: parts.right.span()) rest.push_back(r);
            }
            at += size;
        }
        all.insert(all.end(), runs.begin(), runs.end());
        all.insert(all.end(), rest.begin(), rest.end());
        Traits::compactify_runs(all);

        std::vector<Unit> r(Traits::compute_size(Span<const Run>(all.data(), all.size()), 0));
        Traits::write_segments_to(Span<const Run>(all.data(), all.size()), Span<Unit>(r.data(), r.size()), 0);
        return r;
    }

    void edit(size_t start, size_t end, const std::vector<Run>& runs)
    {
        auto so = holder->get_so();
        const std::vector<Unit> old = units(), expected = rewritten(start, end, runs);
        std::vector<uint8_t> symbols;
        decode(runs, symbols);
        const Span<const Run> span(runs.data(), runs.size());

        auto state = so.make_update_state();
        if (end == start) {
            REQUIRE(is_success(so.prepare_insert(start, state.first, span)));
            so.commit_insert(start, state.first, span);
        }
        else if (runs.empty()) {
            REQUIRE(is_success(so.prepare_remove(start, end, state.first)));
            so.commit_remove(start, end, state.first);
        }
        else {
            REQUIRE(symbols.size() == end - start);
            REQUIRE(is_success(so.prepare_update(start, state.first, span)));
            so.commit_update(start, state.first, span);
        }
        model.erase(model.begin() + ptrdiff_t(start), model.begin() + ptrdiff_t(end));
        model.insert(model.begin() + ptrdiff_t(start), symbols.begin(), symbols.end());

        const std::vector<Unit> now = units();
        INFO("[" << start << ", " << end << ") by " << symbols.size() << " symbols, of " << model.size());
        REQUIRE(size_t(so.size()) == model.size());
        // Where the units differ first, with the runs there.
        const size_t same = size_t(std::ranges::mismatch(now, expected).in1 - now.begin());
        INFO("units " << old.size() << " -> " << now.size() << ", expected " << expected.size() << ", the same to " << same);
        INFO("were     " << runs_at(old, same) << "\nare      " << runs_at(now, same) << "\nexpected " << runs_at(expected, same));
        REQUIRE(bool(now == expected));
        std::vector<uint8_t> read;
        decode(holder->get_ptr()->iterator().as_vector(), read);
        REQUIRE(read == model);
        REQUIRE(so.check());
        met += now.size() == old.size() && now.size() > 64 && std::equal(now.end() - 32, now.end(), old.end() - 32);
    }

    void step(size_t mean)
    {
        const size_t start = below(model.size() + 1);
        switch (below(3)) {
            case 0: return edit(start, start, random_runs(1 + below(3), mean));
            case 1: return edit(start, start + below(std::min<size_t>(model.size() - start, 4 * mean) + 1), {});
            default: {
                auto runs = random_runs(1 + below(3), mean);
                std::vector<uint8_t> symbols;
                decode(runs, symbols);
                if (start + symbols.size() <= model.size()) edit(start, start + symbols.size(), runs);
            }
        }
    }
};

}   // namespace

TEMPLATE_TEST_CASE("ssrle edit: the units, the symbols and the index are the whole rewrite's", "[packed][ssrle-edit]",
                   PkdSSRLESeqT<2>, PkdSSRLESeqT<4>, PkdSSRLESeqT<16>)
{
    for (size_t mean: {1, 3, 20, 400}) {
        for (size_t runs: {0, 3, 40, 1500}) {
            CAPTURE(mean, runs);
            Edits<TestType> e(mean * 7919 + runs);
            e.edit(0, 0, e.random_runs(runs, mean));
            for (int i = 0; i < 400; i++) e.step(mean);
            // Most edits in the middle of a long sequence end before its end.
            if (runs == 1500) CHECK(e.met > 40);
        }
    }
}

// A row of a table's leaf (a key, then its bytes) taken out and put back, at every row.
TEST_CASE("ssrle edit: a row put after another and that one removed, at every row", "[packed][ssrle-edit]")
{
    using E = Edits<PkdSSRLESeqT<2>>;
    using Run = E::Run;
    E e(1);
    std::vector<size_t> lengths;
    std::vector<Run> rows;
    for (size_t r = 0; r < 300; r++) {
        lengths.push_back(20 + e.below(12));
        rows.emplace_back(1, 0, 1);
        rows.emplace_back(1, 1, lengths.back());
    }
    e.edit(0, 0, rows);
    for (size_t r = 0, at = 0; r < lengths.size(); r++) {
        const size_t old = lengths[r] + 1, now = r % 2 ? old : 20 + e.below(12);
        e.edit(at + old, at + old, {Run(1, 0, 1), Run(1, 1, now - 1)});
        e.edit(at, at + old, {});
        at += now;
    }
    CHECK(e.met > 100);
}
