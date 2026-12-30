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

#include "search.hpp"

#include <algorithm>

namespace memoria::circuit {

namespace {

// The rows of the run that begin with `key`.
std::pair<size_t, size_t> range_of(flow::BatchView rows, std::span<const Word> key)
{
    const auto bound = [&](bool after) {
        size_t from = 0;
        for (size_t to = rows.rows(); from < to;) {
            const size_t mid = from + (to - from) / 2;
            int order = 0;                          // of the row and the key
            for (size_t c = 0; c < key.size() && order == 0; c++) {
                const Word w = rows.column(c)[mid];
                order = w < key[c] ? -1 : w > key[c];
            }
            if (order < 0 || (after && order == 0)) {
                from = mid + 1;
            }
            else {
                to = mid;
            }
        }
        return from;
    };
    return {bound(false), bound(true)};
}

uint64_t count_with(const flow::Arrangement& a, std::span<const Word> key)
{
    uint64_t n = 0;
    for (const auto& run: a.runs()) {
        const auto [from, to] = range_of(run.rows, key);
        n += to - from;
    }
    return n;
}

}

void rows_with(const flow::Arrangement& a, std::span<const Word> key, const std::function<bool(std::span<const Word>, int64_t)>& fn)
{
    struct Place {
        flow::BatchView rows;
        size_t at, end;
    };
    std::vector<Place> places;
    for (const auto& run: a.runs()) {
        if (const auto [from, to] = range_of(run.rows, key); from < to) {
            places.push_back({run.rows, from, to});
        }
    }
    const auto less = [&](const Place& x, const Place& y) {
        for (size_t c = key.size(); c < a.columns(); c++) {
            if (const Word v = x.rows.column(c)[x.at], w = y.rows.column(c)[y.at]; v != w) {
                return v < w;
            }
        }
        return false;
    };
    std::vector<Word> row(a.columns());
    while (!places.empty()) {
        const Place first = *std::ranges::min_element(places, less);
        for (size_t c = 0; c < row.size(); c++) {
            row[c] = first.rows.column(c)[first.at];
        }
        int64_t weight = 0;
        for (Place& p: places) {
            if (!less(first, p)) {
                weight += p.rows.weights()[p.at++];
            }
        }
        std::erase_if(places, [](const Place& p) { return p.at == p.end; });
        if (weight != 0 && !fn(row, weight)) {
            return;
        }
    }
}

int64_t weight_of(const flow::Arrangement& a, std::span<const Word> row)
{
    int64_t sum = 0;
    for (const auto& run: a.runs()) {
        const auto [from, to] = range_of(run.rows, row);
        for (size_t i = from; i < to; i++) {
            sum += run.rows.weights()[i];
        }
    }
    return sum;
}

Expected<void> Search::run(std::span<const std::optional<Word>> head, std::function<bool(size_t, std::span<const Word>)> takes,
                           std::function<bool(const Met&, const Row&)> found)
{
    takes_ = std::move(takes);
    found_ = std::move(found);
    without_.reset();
    in_order_ = false;
    return begin(head) ? next() : Expected<void>{};
}

// Whether the rule's head may have these cells; then all is ready for next().
bool Search::begin(std::span<const std::optional<Word>> head)
{
    head_.assign(head.begin(), head.end());
    met_.assign(steps_.size(), {});
    parts_.clear();
    over_ = false;
    size_t values = 0;
    for (size_t i = 0; i < steps_.size(); i++) {
        const Pattern& p = steps_[i].pattern;
        values = std::max(values, p.values_out());
        if (steps_[i].aside || p.kind == Pattern::head) {
            continue;
        }
        if (p.reads()) {
            parts_.push_back({i, false, table_(p.relation)});
        }
        if (!p.code.empty() || !p.computed.empty()) {           // without code: a variable that is a constant
            parts_.push_back({i, true});
        }
    }
    values_.assign(values, {});
    done_.assign(parts_.size(), 0);
    const PlanStep& h = steps_.back();
    std::vector<size_t> trail;
    for (size_t c = 0; c < head_.size(); c++) {
        const Column& column = h.pattern.columns[c];
        if (head_[c] && ((column.kind == Column::constant && h.consts[column.at] != *head_[c]) ||
                         (column.kind == Column::key && !set(column.at, *head_[c], trail)))) {
            return false;
        }
    }
    return true;
}

// What the step computes has no value, or a test is false, or the value is not the one that is bound. False: none of these.
bool Search::fails(const PlanStep& s, Miss& m)
{
    const Pattern& p = s.pattern;
    const Row in = registers(s);
    Function f(in.size(), p.code, p.keep, p.computed);
    if (const auto why = f.failure(in, world_)) {
        const Call* c = why->call < p.code.size() ? &p.code[why->call] : nullptr;
        m.what = c ? (why->no_value ? "no " : "") + (c->fn == Fn::outside ? world_.outside[c->outside].name : std::string(name_of(c->fn))) : "false";
        m.wanted.assign(why->args.begin(), why->args.end());
        m.kinds = c ? c->kinds : std::vector<ee::Kind>{};
        return true;
    }
    const auto values = evaluate(s);
    if (!values || values->empty()) {
        return values && !cut_;
    }
    for (size_t c = 0; c < p.computed.size(); c++) {
        const Word is = values->frames()[0].view().column(c)[0];
        std::optional<Word> asked;
        if (p.kind == Pattern::head) {
            for (size_t h = 0; h < p.columns.size(); h++) {
                if (p.columns[h].kind == Column::fresh && p.columns[h].at == c) {
                    asked = head_[h];
                }
            }
        }
        else {
            asked = values_[p.values() + c];
        }
        if (asked && *asked != is) {
            m.what = "=";
            m.wanted = {is, *asked};
            // A register past the row's is a call's.
            if (p.computed[c] >= in.size()) {
                m.kinds.assign(2, p.code[p.computed[c] - in.size()].result);
            }
            else {
                m.kinds.assign(2, kind_of(p.values() + c));
            }
            return true;
        }
    }
    return false;
}

// Of the value at a place, by a column or a call that has it.
ee::Kind Search::kind_of(size_t place) const
{
    for (const PlanStep& s: steps_) {
        const Pattern& p = s.pattern;
        for (size_t c = 0; c < p.columns.size(); c++) {
            const Column& column = p.columns[c];
            if (column.at == place && (column.kind == Column::key || (column.kind == Column::fresh && p.kind != Pattern::head))) {
                return kinds_(p.relation, c);
            }
        }
        for (const Call& call: p.code) {
            for (size_t a = 0; a < std::min(call.args.size(), call.kinds.size()) && place < p.values(); a++) {
                if (call.args[a] == place + 1) {
                    return call.kinds[a];
                }
            }
        }
    }
    return ee::Kind::number;
}

void Search::keep(size_t step, bool computes, size_t part, bool only)
{
    const size_t n = size_t(std::ranges::count(done_, 1)) - (part < done_.size() && done_[part]);
    if (miss_ && (miss_->only || (!only && n <= miss_->conditions))) {
        return;
    }
    Miss m;
    m.met = met_;
    m.step = step;
    m.computes = computes;
    m.only = only;
    m.conditions = n;
    m.holds.assign(steps_.size(), 0);
    for (size_t i = 0; i < parts_.size(); i++) {
        if (i != part && done_[i] && !parts_[i].computes) {
            m.holds[parts_[i].step] = 1;
        }
    }
    const PlanStep& s = steps_[step];
    if (computes) {
        if (!fails(s, m)) {
            return;
        }
    }
    else {
        for (size_t c = 0; c < s.pattern.columns.size(); c++) {
            m.wanted.push_back(known(s, c));
        }
    }
    miss_ = std::move(m);
}

// This part is not met, as far as the others are now.
void Search::missed(size_t part, bool only)
{
    keep(parts_[part].step, parts_[part].computes, part, only);
}

Expected<std::optional<Search::Miss>> Search::miss(std::span<const std::optional<Word>> head)
{
    miss_.reset();
    takes_ = [](size_t, auto) { return true; };
    bool match = false;
    found_ = [&](const Met&, const Row&) {
        match = true;
        return false;
    };
    in_order_ = false;
    if (!begin(head)) {
        return std::nullopt;
    }
    for (size_t p = 0; p < parts_.size() && !(miss_ && miss_->only) && !cut_; p++) {
        without_ = p;
        if (begin(head)) {
            LOGOS_TRY_VOID(next());
        }
    }
    without_.reset();
    if (!(miss_ && miss_->only) && !cut_) {
        in_order_ = true;
        begin(head);
        LOGOS_TRY_VOID(next());
    }
    in_order_ = false;
    return match ? std::nullopt : std::exchange(miss_, {});
}

bool Search::set(size_t place, Word w, std::vector<size_t>& trail)
{
    if (values_[place]) {
        return *values_[place] == w;
    }
    values_[place] = w;
    trail.push_back(place);
    return true;
}

std::optional<Word> Search::known(const PlanStep& s, size_t column) const
{
    const Column& c = s.pattern.columns[column];
    switch (c.kind) {
        case Column::constant: return s.consts[c.at];
        case Column::key:
        case Column::fresh: return values_[c.at];
        case Column::same: return known(s, c.at);
        case Column::any: break;
    }
    return {};
}

// What is computed needs its values, an absence all that it asks for.
bool Search::ready(const Part& part) const
{
    const Pattern& p = steps_[part.step].pattern;
    if (!part.computes) {
        return p.kind == Pattern::absent && std::ranges::all_of(p.columns, [&](const Column& c) { return c.kind != Column::key || values_[c.at]; });
    }
    const auto there = [&](uint32_t r) { return r == 0 || r > p.values() || values_[r - 1]; };
    return std::ranges::all_of(p.code, [&](const Call& c) { return std::ranges::all_of(c.args, there); }) && (!p.keep || there(*p.keep)) &&
           std::ranges::all_of(p.computed, there);
}

Row Search::registers(const PlanStep& s) const
{
    const Pattern& p = s.pattern;
    Row in(1 + p.values() + p.others);
    for (size_t v = 0; v < p.values(); v++) {
        in[1 + v] = values_[v].value_or(0);
    }
    std::ranges::copy(std::span(s.consts).subspan(p.consts), in.begin() + ptrdiff_t(1 + p.values()));
    return in;
}

Expected<Rows> Search::evaluate(const PlanStep& s)
{
    const Pattern& p = s.pattern;
    const Row in = registers(s);
    Rows one(in.size());
    LOGOS_TRY_VOID(one.append(in, 1));
    Runner counted;
    counted.most = limit_ - std::min(looked_, limit_);
    auto r = Function(in.size(), p.code, p.keep, p.computed).run(one, world_, counted);
    looked_ += counted.rows;
    if (!r && error_code(r.error()) == ErrorCode::REFUSED) {
        cut_ = over_ = true;                        // a range of more values than may be looked at
        return Rows(p.computed.size());
    }
    return r;
}

// The fewest rows that a match may be looked for among.
std::optional<Search::Way> Search::way(size_t part)
{
    static const std::vector<Row> NONE;
    const PlanStep& s = steps_[parts_[part].step];
    std::optional<Way> best;
    for (const auto& t: parts_[part].table.orders) {
        Row prefix;
        for (const uint32_t c: t.columns) {
            const auto w = known(s, c);
            if (!w) {
                break;
            }
            prefix.push_back(*w);
        }
        const uint64_t n = count_with(*t.rows, prefix);
        if (!best || n < best->count || (n == best->count && prefix.size() > best->key)) {
            best = Way{part, &t, nullptr, prefix.size(), n};
        }
    }
    if (best->count > indexes_.few && !indexes_.of.empty()) {
        std::vector<uint32_t> columns;
        Row key;
        for (uint32_t c = 0; c < s.pattern.columns.size(); c++) {
            if (const auto w = known(s, c)) {
                columns.push_back(c);
                key.push_back(*w);
            }
        }
        const auto it = indexes_.of.find({s.pattern.relation, columns});
        if (it != indexes_.of.end() && it->second.made) {
            const auto rows = it->second.rows.find(key);
            const auto& found = rows == it->second.rows.end() ? NONE : rows->second;
            if (found.size() < best->count) {
                best = Way{part, nullptr, &found, columns.size(), found.size()};
            }
        }
    }
    return best;
}

// So many rows are about to be looked through: the indexes that might have saved it.
void Search::want(uint64_t rows)
{
    for (size_t i = 0; i < parts_.size(); i++) {
        const PlanStep& s = steps_[parts_[i].step];
        if (done_[i] || parts_[i].computes || s.pattern.kind != Pattern::match) {
            continue;
        }
        std::vector<uint32_t> columns;
        for (uint32_t c = 0; c < s.pattern.columns.size(); c++) {
            if (known(s, c)) {
                columns.push_back(c);
            }
        }
        const auto begins = [&](const Table::Order& t) {
            return std::ranges::all_of(t.columns.first(columns.size()), [&](uint32_t c) { return std::ranges::contains(columns, c); });
        };
        if (columns.empty() || std::ranges::any_of(parts_[i].table.orders, begins)) {
            continue;
        }
        auto& index = indexes_.of[{s.pattern.relation, columns}];
        const auto& all = parts_[i].table.orders[0];
        index.wanted += rows;
        if (index.made || index.wanted < all.rows->rows() || limit_ - looked_ < all.rows->rows()) {
            continue;
        }
        index.made = true;
        rows_with(*all.rows, {}, [&](std::span<const Word> in, int64_t) {
            looked_++;
            Row row(in.size()), key;
            for (size_t c = 0; c < in.size(); c++) {
                row[all.columns[c]] = in[c];
            }
            for (const uint32_t c: columns) {
                key.push_back(row[c]);
            }
            index.rows[std::move(key)].push_back(std::move(row));
            return true;
        });
    }
}

// The head's cells by what is met; those of columns without a value yet are not looked at.
Expected<bool> Search::other_head(Row& row)
{
    const PlanStep& h = steps_.back();
    Rows computed(h.pattern.computed.size());
    if (!h.pattern.computed.empty()) {
        LOGOS_TRY(computed, evaluate(h));
        if (computed.empty()) {
            return true;
        }
    }
    for (size_t c = 0; c < h.pattern.columns.size(); c++) {
        const Column& column = h.pattern.columns[c];
        const std::optional<Word> w = column.kind == Column::constant ? h.consts[column.at] : column.kind == Column::key ? values_[column.at]
                                                                                   : computed.frames()[0].view().column(column.at)[0];
        if (w && head_[c] && *head_[c] != *w) {
            return true;
        }
        row.push_back(w.value_or(0));
    }
    return false;
}

bool Search::take(const PlanStep& s, const Row& row, std::vector<size_t>& trail)
{
    bool good = true;
    for (size_t c = 0; good && c < row.size(); c++) {
        const Column& column = s.pattern.columns[c];
        good = column.kind == Column::any || (column.kind == Column::constant && s.consts[column.at] == row[c]) ||
               (column.kind == Column::same && row[column.at] == row[c]) ||
               ((column.kind == Column::key || column.kind == Column::fresh) && set(column.at, row[c], trail));
    }
    return good;
}

std::vector<Row> Search::gather(size_t part, size_t most)
{
    const PlanStep& s = steps_[parts_[part].step];
    std::vector<uint32_t> columns;
    Row key;
    for (uint32_t c = 0; c < s.pattern.columns.size(); c++) {
        if (const auto w = known(s, c)) {
            columns.push_back(c);
            key.push_back(*w);
        }
    }
    // By the order that begins with the most of what is known.
    const Table::Order* by = nullptr;
    size_t begins = 0;
    for (const auto& t: parts_[part].table.orders) {
        size_t n = 0;
        while (n < t.columns.size() && std::ranges::binary_search(columns, t.columns[n])) {
            n++;
        }
        if (!by || n > begins) {
            by = &t;
            begins = n;
        }
    }
    std::vector<Row> out;
    if (most == 0) {
        return out;
    }
    Row prefix;
    for (size_t i = 0; i < begins; i++) {
        prefix.push_back(*known(s, by->columns[i]));
    }
    const auto each = [&](std::span<const Word> begin, const std::function<bool(Row&)>& fn) {
        rows_with(*by->rows, begin, [&](std::span<const Word> in, int64_t) {
            Row row(in.size());
            for (size_t i = 0; i < in.size(); i++) {
                row[by->columns[i]] = in[i];
            }
            return fn(row);
        });
    };
    if (begins < columns.size()) {
        if (const uint64_t n = count_with(*by->rows, prefix); n > indexes_.few) {
            // Looked through once and again, an index is less.
            auto& index = indexes_.of[{s.pattern.relation, columns}];
            index.wanted += n;
            if (!index.made && index.wanted >= by->rows->rows()) {
                index.made = true;
                each({}, [&](Row& row) {
                    Row k;
                    for (const uint32_t c: columns) {
                        k.push_back(row[c]);
                    }
                    index.rows[std::move(k)].push_back(std::move(row));
                    return true;
                });
            }
            if (index.made) {
                if (const auto it = index.rows.find(key); it != index.rows.end()) {
                    out.assign(it->second.begin(), it->second.begin() + ptrdiff_t(std::min(most, it->second.size())));
                }
                return out;
            }
        }
    }
    each(prefix, [&](Row& row) {
        if (std::ranges::all_of(columns, [&](uint32_t c) { return row[c] == *known(s, c); })) {
            out.push_back(std::move(row));
        }
        return out.size() < most;
    });
    return out;
}

// The condition with the fewest rows next, if some has few of them; otherwise the one of which the most is known. Its rows by what they say.
Expected<void> Search::next_in_order()
{
    constexpr size_t FEW = 16;
    size_t best = parts_.size(), knows = 0;
    std::vector<Row> rows;
    bool left = false, matches = false;
    for (size_t i = 0; i < parts_.size(); i++) {
        if (done_[i]) {
            continue;
        }
        left = true;
        if (ready(parts_[i])) {
            best = i;
            matches = false;
            break;
        }
        const PlanStep& s = steps_[parts_[i].step];
        if (parts_[i].computes || s.pattern.kind != Pattern::match || (matches && rows.empty())) {
            continue;
        }
        size_t n = 0;
        for (size_t c = 0; c < s.pattern.columns.size(); c++) {
            n += known(s, c).has_value();
        }
        auto some = gather(i, FEW + 1);
        if (!matches || some.size() < rows.size() || (some.size() > FEW && rows.size() > FEW && n > knows)) {
            best = i;
            knows = n;
            rows = std::move(some);
            matches = true;
        }
    }
    if (!left) {
        Row row;
        LOGOS_TRY(const bool other, other_head(row));
        if (!other) {
            over_ = !found_(met_, row);
        }
        return {};
    }
    if (best == parts_.size()) {
        return make_error(ErrorCode::INTERNAL, "a rule's conditions wait for each other");
    }
    const Part& part = parts_[best];
    const PlanStep& s = steps_[part.step];
    done_[best] = 1;
    Expected<void> st{};
    if (part.computes) {
        st = compute(best);
    }
    else if (!matches) {
        Row row;
        for (size_t c = 0; c < s.pattern.columns.size(); c++) {
            row.push_back(*known(s, c));
        }
        looked_++;
        if (weight_of(*part.table.orders[0].rows, row) == 0) {
            met_[part.step] = std::move(row);
            st = next();
            met_[part.step].clear();
        }
    }
    else {
        const uint64_t may = limit_ - std::min(looked_, limit_);
        if (rows.size() > FEW) {
            rows = gather(best, may + 1);
        }
        if (rows.size() > may) {
            cut_ = over_ = true;                    // which of them are the first is not known without all of them
            rows.clear();
        }
        looked_ += rows.size();
        const auto after = [&](const Row& a, const Row& b) {
            for (size_t c = 0; c < a.size(); c++) {
                if (const auto o = order_(s.pattern.relation, c, a[c], b[c]); o != 0) {
                    return o > 0;
                }
            }
            return false;
        };
        std::ranges::make_heap(rows, after);
        while (st && !over_ && !rows.empty()) {
            std::ranges::pop_heap(rows, after);
            const Row row = std::move(rows.back());
            rows.pop_back();
            std::vector<size_t> trail;
            if (take(s, row, trail) && takes_(part.step, row)) {
                met_[part.step] = row;
                st = next();
                met_[part.step].clear();
            }
            for (const size_t v: trail) {
                values_[v].reset();
            }
        }
    }
    done_[best] = 0;
    return st;
}

Expected<void> Search::next()
{
    if (order_) {
        return next_in_order();
    }
    size_t best = parts_.size();
    std::optional<Way> how;
    bool left = false;
    const auto look = [&] {
        for (size_t i = 0; i < parts_.size(); i++) {
            if (done_[i] || without_ == i) {
                continue;
            }
            left = true;
            if (ready(parts_[i])) {
                best = i;
                how.reset();
                return;
            }
            if (parts_[i].computes || steps_[parts_[i].step].pattern.kind != Pattern::match) {
                continue;
            }
            if (in_order_ && how) {
                continue;
            }
            if (const auto w = way(i); !how || w->count < how->count) {
                best = i;
                how = w;
            }
        }
    };
    look();
    if (how && how->count > indexes_.few) {
        want(how->count);
        how.reset();
        look();
    }
    if (without_ && (!left || best == parts_.size())) {
        // All the others are met. If they wait for what this one binds, there may be rows for it that do not go with them:
        // the search by the steps' order will say what is lacked then.
        const Pattern& h = steps_.back().pattern;
        const auto there = [&](uint32_t v) { return v == 0 || v > h.values() || values_[v - 1]; };
        if (left || !std::ranges::all_of(h.code, [&](const Call& c) { return std::ranges::all_of(c.args, there); })) {
            return {};
        }
        Row row;
        LOGOS_TRY(const bool other, other_head(row));
        if (!other) {
            missed(*without_, true);
            over_ = miss_ && miss_->only;
        }
        return {};
    }
    if (!left) {
        Row row;
        LOGOS_TRY(const bool other, other_head(row));
        if (!other) {
            over_ = !found_(met_, row);
        }
        else if (in_order_) {
            keep(steps_.size() - 1, true, parts_.size(), false);
        }
        return {};
    }
    if (best == parts_.size()) {
        return make_error(ErrorCode::INTERNAL, "a rule's conditions wait for each other");
    }
    const Part& part = parts_[best];
    done_[best] = 1;
    Expected<void> st{};
    if (part.computes) {
        st = compute(best);
    }
    else if (const PlanStep& s = steps_[part.step]; s.pattern.kind == Pattern::absent) {
        Row row;
        for (size_t c = 0; c < s.pattern.columns.size(); c++) {
            row.push_back(*known(s, c));
        }
        looked_++;
        if (weight_of(*part.table.orders[0].rows, row) == 0) {
            met_[part.step] = std::move(row);
            st = next();
            met_[part.step].clear();
        }
        else if (in_order_) {
            missed(best, false);
        }
    }
    else {
        st = match(*how);
    }
    done_[best] = 0;
    return st;
}

Expected<void> Search::compute(size_t part)
{
    const PlanStep& s = steps_[parts_[part].step];
    LOGOS_TRY(const Rows rows, evaluate(s));
    bool any = false;
    for (const auto& f: rows.frames()) {
        for (size_t i = 0; i < f.rows() && !over_; i++) {
            std::vector<size_t> trail;
            bool good = true;
            for (size_t c = 0; good && c < rows.columns(); c++) {
                good = set(s.pattern.values() + c, f.view().column(c)[i], trail);
            }
            Expected<void> st{};
            if (good) {
                any = true;
                st = next();
            }
            for (const size_t v: trail) {
                values_[v].reset();
            }
            LOGOS_TRY_VOID(std::move(st));
        }
    }
    if (!any && in_order_ && !cut_) {
        missed(part, false);
    }
    return {};
}

Expected<void> Search::match(const Way& way)
{
    const size_t step = parts_[way.part].step;
    const PlanStep& s = steps_[step];
    Expected<void> st{};
    bool any = false;
    // Whether to go on.
    const auto take = [&](const Row& row) {
        if (looked_ >= limit_) {
            cut_ = over_ = true;
            return false;
        }
        looked_++;
        std::vector<size_t> trail;
        if (this->take(s, row, trail) && takes_(step, row)) {
            any = true;
            met_[step] = row;
            st = next();
            met_[step].clear();
        }
        for (const size_t v: trail) {
            values_[v].reset();
        }
        return st && !over_;
    };
    if (way.rows) {
        for (const Row& row: *way.rows) {
            if (!take(row)) {
                break;
            }
        }
        if (!any && in_order_ && !cut_) {
            missed(way.part, false);
        }
        return st;
    }
    Row prefix;
    for (size_t i = 0; i < way.key; i++) {
        prefix.push_back(*known(s, way.order->columns[i]));
    }
    Row row(s.pattern.columns.size());
    rows_with(*way.order->rows, prefix, [&](std::span<const Word> in, int64_t) {
        for (size_t i = 0; i < row.size(); i++) {
            row[way.order->columns[i]] = in[i];
        }
        return take(row);
    });
    if (!any && in_order_ && !cut_) {
        missed(way.part, false);
    }
    return st;
}

}
