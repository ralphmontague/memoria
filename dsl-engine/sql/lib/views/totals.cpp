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

#include "totals.hpp"

#include "../exec/compile.hpp"

#include <memoria/circuit/exact.hpp>
#include <memoria/sql/datetime.hpp>
#include <memoria/sql/dense_row.hpp>
#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <set>

namespace memoria::sql::views {

namespace {

using circuit::Grouping;
using Parts = std::span<const Grouping::Part>;

// A total's parts, numbered from 0: the group has those of all its totals.
class Out {
public:
    Out(Grouping::Parts& to, Word first): to_(to), first_(first) {}
    void add(size_t which, Word part, int64_t times = 1) { to_.add(first_ | which, part, times); }
    void extreme(size_t number, Word value) { to_.extreme(number, value); }

private:
    Grouping::Parts& to_;
    Word first_;
};
constexpr int PLACE = 8;                         // bits for the numbers of a total's parts
size_t which(const Grouping::Part& p) { return size_t(p.which & ((Word{1} << PLACE) - 1)); }

struct Column {
    Layout::Column is;
    bool null(std::span<const Word> row) const { return is.null && (row[is.null->cell] >> is.null->bit & 1); }
    Word word(std::span<const Word> row) const { return row[is.cell]; }
};

// The value of a group, a cell of it: none is NULL.
using Result = Expected<std::optional<Word>>;

class Each {
public:
    virtual ~Each() = default;
    virtual Expected<void> parts(std::span<const Word> row, Out to) = 0;
    // `rows`: how many the group has.
    virtual Result value(Parts parts, int64_t rows, std::span<const std::optional<Word>> extremes) = 0;
};

// The sum of a number that parts have as two digits.
struct Whole {
    int64_t low{}, high{};
    static void add(Out& to, size_t which, int64_t v)
    {
        to.add(which, 0, int64_t(uint64_t(v) & 0xffffffff));
        to.add(which, 1, v >> 32);
    }
    void take(const Grouping::Part& p) { (p.part ? high : low) += p.times; }
    __int128 value() const { return __int128(low) + (__int128(high) << 32); }
};

class Count final: public Each {
public:
    explicit Count(std::optional<Column> c): c_(std::move(c)) {}
    Expected<void> parts(std::span<const Word> row, Out to) override
    {
        if (c_ && !c_->null(row)) {
            to.add(0, 0);
        }
        return {};
    }
    Result value(Parts parts, int64_t rows, std::span<const std::optional<Word>>) override
    {
        return flow::word_of_int(!c_ ? rows : parts.empty() ? 0 : parts[0].times);
    }

private:
    std::optional<Column> c_;                    // none: count(*)
};

class Truth final: public Each {
public:
    Truth(Column c, bool all): c_(std::move(c)), all_(all) {}
    Expected<void> parts(std::span<const Word> row, Out to) override
    {
        if (!c_.null(row)) {
            to.add(0, c_.word(row));
        }
        return {};
    }
    Result value(Parts parts, int64_t, std::span<const std::optional<Word>>) override
    {
        if (parts.empty()) {
            return std::nullopt;
        }
        const Word yes = flow::word_of_int(1);
        return flow::word_of_int(all_ ? std::ranges::all_of(parts, [&](const auto& p) { return p.part == yes; })
                                      : std::ranges::any_of(parts, [&](const auto& p) { return p.part == yes; }));
    }

private:
    Column c_;
    bool all_;
};

// The least or the greatest of words that are in their values' order.
class End final: public Each {
public:
    End(Column c, size_t number): c_(std::move(c)), number_(number) {}
    Expected<void> parts(std::span<const Word> row, Out to) override
    {
        if (!c_.null(row)) {
            to.extreme(number_, c_.word(row));
        }
        return {};
    }
    Result value(Parts, int64_t, std::span<const std::optional<Word>> extremes) override { return extremes[number_]; }

private:
    Column c_;
    size_t number_;
};

// The different values there are.
class Values: public Each {
public:
    Values(Column c, Scalars& s): c_(std::move(c)), s_(s) {}
    Expected<void> parts(std::span<const Word> row, Out to) override
    {
        if (!c_.null(row)) {
            to.add(0, c_.word(row));
        }
        return {};
    }

protected:
    Column c_;
    Scalars& s_;

    // Which of two equal values that look different is shown: always the same one, whichever came first.
    bool before(Word a, Word b) const
    {
        const auto& symbols = s_.cells().symbols();
        return cell_kind(c_.is.type) == ee::Kind::symbol ? symbols.text(a) < symbols.text(b) : a < b;
    }
};

class Shown final: public Values {
public:
    using Values::Values;
    Result value(Parts parts, int64_t, std::span<const std::optional<Word>>) override
    {
        std::optional<Word> r;
        for (const auto& p: parts) {
            r = r && !before(p.part, *r) ? *r : p.part;
        }
        return r;
    }
};

class Compared final: public Values {
public:
    Compared(Column c, Scalars& s, bool greatest): Values(std::move(c), s), greatest_(greatest) {}
    Result value(Parts parts, int64_t, std::span<const std::optional<Word>>) override
    {
        std::optional<Word> r;
        Value best;
        for (const auto& p: parts) {
            LOGOS_TRY(const Value v, s_.cells().value(c_.is.type, p.part));
            const int c = r ? compare(v, best, c_.is.type.coll) : 0;
            if (!r || (greatest_ ? c > 0 : c < 0) || (c == 0 && before(p.part, *r))) {
                r = p.part;
                best = v;
            }
        }
        return r;
    }

private:
    bool greatest_;
};

// The value of the only row.
class Single final: public Each {
public:
    explicit Single(Column c): c_(std::move(c)) {}
    Expected<void> parts(std::span<const Word> row, Out to) override
    {
        c_.null(row) ? to.add(1, 0) : to.add(0, c_.word(row));
        return {};
    }
    Result value(Parts parts, int64_t rows, std::span<const std::optional<Word>>) override
    {
        if (rows > 1) {
            return sql_error("21000", "more than one row returned by a subquery used as an expression");
        }
        return parts.empty() || which(parts[0]) ? std::nullopt : std::optional(parts[0].part);
    }

private:
    Column c_;
};

// ---- Sums

class Sum: public Each {
public:
    Sum(Column c, SqlType to, bool mean, Scalars& s): c_(std::move(c)), to_(to), mean_(mean), s_(s) {}

protected:
    enum: size_t { COUNT, FIRST };               // the values that are not NULL; then what a sum is of
    Column c_;
    SqlType to_;
    bool mean_;
    Scalars& s_;

    static int64_t counted(Parts& parts)
    {
        if (parts.empty()) {
            return 0;
        }
        const int64_t n = parts[0].times;        // it is the first, and there if any is
        parts = parts.subspan(1);
        return n;
    }
    Result number(Expected<Numeric> sum, int64_t n)
    {
        LOGOS_TRY(sum, mean_ ? div(*sum, Numeric::of_int(n), s_.pool()) : checked(*sum, s_.pool()));
        return s_.cells().word(to_, Value::of_numeric(*sum));
    }
};

class Integers final: public Sum {
public:
    using Sum::Sum;
    Expected<void> parts(std::span<const Word> row, Out to) override
    {
        if (!c_.null(row)) {
            to.add(COUNT, 0);
            Whole::add(to, FIRST, flow::int_of_word(c_.word(row)));
        }
        return {};
    }
    Result value(Parts parts, int64_t, std::span<const std::optional<Word>>) override
    {
        const int64_t n = counted(parts);
        if (!n) {
            return std::nullopt;
        }
        Whole sum;
        for (const auto& p: parts) {
            sum.take(p);
        }
        const __int128 v = sum.value();
        if (to_.id != TypeId::numeric) {
            if (v > INT64_MAX || v < INT64_MIN) {
                return sql_error("22003", "bigint out of range");
            }
            return flow::word_of_int(int64_t(v));
        }
        return number(Numeric::of_i128(v, s_.pool()), n);
    }
};

class Floats final: public Sum {
public:
    using Sum::Sum;
    Expected<void> parts(std::span<const Word> row, Out to) override
    {
        if (c_.null(row)) {
            return {};
        }
        to.add(COUNT, 0);
        LOGOS_TRY(const Value v, s_.cells().value(c_.is.type, c_.word(row)));
        if (!std::isfinite(v.f)) {
            to.add(std::isnan(v.f) ? NONE : v.f > 0 ? PLUS : MINUS, 0);
            return {};
        }
        if (v.f == 0) {
            if (std::signbit(v.f)) {
                to.add(ZEROS, 0);
            }
            return {};
        }
        int64_t digits[3];
        const size_t first = circuit::exact::split(v.f, digits);
        for (size_t i = 0; i < 3; i++) {
            to.add(DIGITS, first + i, digits[i]);
        }
        return {};
    }
    Result value(Parts parts, int64_t, std::span<const std::optional<Word>>) override
    {
        const int64_t n = counted(parts);
        if (!n) {
            return std::nullopt;
        }
        digits_.fill(0);
        bool plus = false, minus = false, none = false, zeros = false;
        for (const auto& p: parts) {
            switch (which(p)) {
                case PLUS: plus = true; break;
                case MINUS: minus = true; break;
                case NONE: none = true; break;
                case ZEROS: zeros = p.times == n; break;
                default: digits_[size_t(p.part)] += p.times;
            }
        }
        constexpr double INF = std::numeric_limits<double>::infinity();
        double r;
        if (none || (plus && minus)) {
            r = std::numeric_limits<double>::quiet_NaN();
        }
        else if (plus || minus) {
            r = plus ? INF : -INF;
        }
        else {
            const long double sum = circuit::exact::sum(digits_);
            r = zeros && !mean_ ? -0.0 : double(mean_ && !std::isfinite(double(sum)) ? sum / static_cast<long double>(n) : sum);
            r = mean_ && std::isfinite(double(sum)) ? r / double(n) : r;
            r = to_.id == TypeId::float4 ? double(float(r)) : r;
            if (!std::isfinite(r)) {
                return sql_error("22003", "value out of range: overflow");
            }
        }
        return s_.cells().word(to_, Value::of_float(to_.id, r));
    }

private:
    // ZEROS: how many are -0. The sum of nothing else is -0, SQL's mean of them 0.
    enum: size_t { PLUS = FIRST, MINUS, NONE, ZEROS, DIGITS };
    std::array<int64_t, circuit::exact::DIGITS> digits_{};
};

// Digits of base 10^9 on both sides of the point, and which scales there are.
class Decimals final: public Sum {
public:
    using Sum::Sum;
    Expected<void> parts(std::span<const Word> row, Out to) override
    {
        if (c_.null(row)) {
            return {};
        }
        to.add(COUNT, 0);
        LOGOS_TRY(const Value v, s_.cells().value(c_.is.type, c_.word(row)));
        const Numeric& x = v.n;
        if (x.is_special()) {
            to.add(x.is_nan() ? NONE : x.sign() > 0 ? PLUS : MINUS, 0);
            return {};
        }
        to.add(SCALE, flow::word_of_int(x.scale));
        const auto digit = [&](int64_t place, int64_t d) { to.add(DIGITS, flow::word_of_int(place), d); };
        if (x.is_short() && x.scale >= 0) {
            const int64_t sign = x.coef < 0 ? -1 : 1;
            auto rest = x.coef < 0 ? -static_cast<unsigned __int128>(x.coef) : static_cast<unsigned __int128>(x.coef);
            const int64_t over = x.scale % NINE;
            int64_t place = -(x.scale / NINE);
            if (over) {
                place--;
                const uint64_t low = POWERS[size_t(over)];
                digit(place++, sign * int64_t(uint64_t(rest % low) * POWERS[size_t(NINE - over)]));
                rest /= low;
            }
            for (; rest; rest /= BASE) {
                digit(place++, sign * int64_t(uint64_t(rest % BASE)));
            }
            return {};
        }
        std::string text = x.text();
        const int64_t sign = text.starts_with('-') ? -1 : 1;
        text.erase(0, sign < 0 ? 1 : 0);
        const size_t point = std::min(text.find('.'), text.size());
        for (size_t at = point, place = 0; at > 0; place++) {
            const size_t from = at > size_t(NINE) ? at - size_t(NINE) : 0;
            digit(int64_t(place), sign * std::stoll(text.substr(from, at - from)));
            at = from;
        }
        for (size_t at = point + 1, place = 1; at < text.size(); at += size_t(NINE), place++) {
            std::string d = text.substr(at, size_t(NINE));
            d.resize(size_t(NINE), '0');
            digit(-int64_t(place), sign * std::stoll(d));
        }
        return {};
    }
    Result value(Parts parts, int64_t, std::span<const std::optional<Word>>) override
    {
        const int64_t n = counted(parts);
        if (!n) {
            return std::nullopt;
        }
        bool plus = false, minus = false, none = false;
        int64_t scale = 0;
        std::map<int64_t, int64_t> digits;
        for (const auto& p: parts) {
            switch (which(p)) {
                case PLUS: plus = true; break;
                case MINUS: minus = true; break;
                case NONE: none = true; break;
                case SCALE: scale = std::max(scale, flow::int_of_word(p.part)); break;
                default: digits.emplace(flow::int_of_word(p.part), p.times);
            }
        }
        if (none || (plus && minus)) {
            return number(Numeric::nan(), n);
        }
        if (plus || minus) {
            return number(plus ? Numeric::pinf() : Numeric::ninf(), n);
        }
        return number(sum_of(digits, scale), n);
    }

private:
    enum: size_t { PLUS = FIRST, MINUS, NONE, SCALE, DIGITS };
    static constexpr int64_t NINE = 9;
    static constexpr uint64_t BASE = 1'000'000'000;
    static constexpr uint64_t POWERS[] = {1, 10, 100, 1'000, 10'000, 100'000, 1'000'000, 10'000'000, 100'000'000, 1'000'000'000};

    Expected<Numeric> sum_of(const std::map<int64_t, int64_t>& digits, int64_t scale)
    {
        // From the last place that the scale has on, each digit made one of 0 to 10^9 - 1.
        const int64_t low = -((scale + NINE - 1) / NINE);
        const int64_t high = std::max<int64_t>(digits.empty() ? 0 : digits.rbegin()->first, 0) + 3;
        std::vector<uint32_t> d;
        bool negative = false;
        for (;;) {
            d.clear();
            __int128 carry = 0;
            for (int64_t place = low; place <= high; place++) {
                const auto at = digits.find(place);
                carry += at == digits.end() ? 0 : negative ? -__int128(at->second) : __int128(at->second);
                __int128 x = carry % __int128(BASE);
                x += x < 0 ? BASE : 0;
                d.push_back(uint32_t(x));
                carry = (carry - x) / __int128(BASE);
            }
            if (carry >= 0) {
                break;
            }
            negative = true;
        }
        while (d.size() > size_t(-low) + 1 && d.back() == 0) {
            d.pop_back();
        }
        if (d.size() <= 4) {
            __int128 v = 0;
            for (size_t i = d.size(); i-- > 0;) {
                v = v * __int128(BASE) + d[i];
            }
            v /= POWERS[size_t(-low * NINE - scale)];
            Numeric x;
            x.coef = negative ? -v : v;
            x.scale = int32_t(scale);
            return x;
        }
        std::string text = negative ? "-" : "";
        for (size_t i = d.size(); i-- > 0;) {
            text += std::format("{:09}", d[i]);
            if (int64_t(i) == -low) {
                text += '.';
            }
        }
        text.resize(text.size() - size_t(-low * NINE - scale));
        return Numeric::parse(text, s_.pool());
    }
};

class Intervals final: public Sum {
public:
    using Sum::Sum;
    Expected<void> parts(std::span<const Word> row, Out to) override
    {
        if (c_.null(row)) {
            return {};
        }
        to.add(COUNT, 0);
        LOGOS_TRY(const Value v, s_.cells().value(c_.is.type, c_.word(row)));
        if (!iv_finite(v.iv)) {
            to.add(iv_noend(v.iv) ? PLUS : MINUS, 0);
            return {};
        }
        Whole::add(to, MICROS, v.iv.us);
        to.add(DAYS, 0, v.iv.days);
        to.add(MONTHS, 0, v.iv.months);
        return {};
    }
    Result value(Parts parts, int64_t, std::span<const std::optional<Word>>) override
    {
        const int64_t n = counted(parts);
        if (!n) {
            return std::nullopt;
        }
        bool plus = false, minus = false;
        Whole us;
        int64_t days = 0, months = 0;
        for (const auto& p: parts) {
            switch (which(p)) {
                case PLUS: plus = true; break;
                case MINUS: minus = true; break;
                case MICROS: us.take(p); break;
                case DAYS: days = p.times; break;
                default: months = p.times;
            }
        }
        const auto out = [](auto v, auto least, auto most) { return v < least || v > most; };
        if ((plus && minus) || out(us.value(), INT64_MIN, INT64_MAX) || out(days, INT32_MIN, INT32_MAX) || out(months, INT32_MIN, INT32_MAX)) {
            return sql_error("22008", "interval out of range");
        }
        Interval sum = plus ? IV_NOEND : minus ? IV_NOBEGIN : Interval{int64_t(us.value()), int32_t(days), int32_t(months)};
        if (mean_ && iv_finite(sum)) {
            LOGOS_TRY(sum, interval_div(sum, double(n)));
        }
        return s_.cells().word(to_, Value::of_interval(sum));
    }

private:
    enum: size_t { PLUS = FIRST, MINUS, MICROS, DAYS, MONTHS };
};

// ---- All else: the row engine's aggregate over the group's rows

class Whichever final: public Each {
public:
    Whichever(std::vector<Column> columns, PlanP plan, SqlType to, Scalars& s): columns_(std::move(columns)), plan_(std::move(plan)), to_(to), s_(s)
    {
        for (const Column& c: columns_) {
            types_.push_back(c.is.type);
        }
        values_.resize(types_.size());
    }

    static constexpr int TABLE = 1;              // the plan's only one

    Expected<void> parts(std::span<const Word> row, Out to) override
    {
        for (size_t i = 0; i < columns_.size(); i++) {
            if (columns_[i].null(row)) {
                values_[i] = Value::null_of(types_[i].id);
                continue;
            }
            LOGOS_TRY(values_[i], s_.cells().value(types_[i], columns_[i].word(row)));
        }
        bytes_.clear();
        dense::encode(types_, values_, bytes_);
        to.add(0, s_.cells().symbols().intern({reinterpret_cast<const char*>(bytes_.data()), bytes_.size()}));
        return {};
    }

    Result value(Parts parts, int64_t, std::span<const std::optional<Word>>) override
    {
        // By their bytes, so that what the call leaves open is the same each time.
        std::vector<std::pair<std::string_view, int64_t>> all;
        for (const auto& p: parts) {
            all.emplace_back(s_.cells().symbols().text(p.part), p.times);
        }
        std::ranges::sort(all);
        Rows rows(types_);
        for (const auto& [bytes, times]: all) {
            LOGOS_TRY_VOID(dense::decode(types_, {reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()}, values_));
            for (int64_t i = 0; i < times; i++) {
                LOGOS_TRY(const auto n, rows.append(values_));
                (void)n;
            }
        }
        Ctx& ctx = s_.context();
        ctx.worktables[TABLE] = {&rows, 0, rows.size()};
        std::optional<Word> r;
        auto ran = run(*plan_, ctx, [&](RowRef row) -> Expected<bool> {
            if (!row[0].null) {
                r = s_.cells().word(to_, row[0]);
            }
            return true;
        });
        ctx.worktables.erase(TABLE);
        if (!ran) {
            return Unexpected(std::move(ran.error()));
        }
        return r;
    }

private:
    std::vector<Column> columns_;
    std::vector<SqlType> types_;
    PlanP plan_;
    SqlType to_;
    Scalars& s_;
    Row values_;
    std::vector<uint8_t> bytes_;
};

// ---- A grouping

class Groups {
public:
    Groups(const Part& p, GroupCells cells, Scalars& s, uint64_t view): cells_(std::move(cells)), sides_(p.sides), s_(s), views_{view} {}

    Expected<void> make(const Part& p, Query& q)
    {
        for (const auto& k: cells_.shown) {
            each_.push_back({std::make_unique<Shown>(Column{k.from}, s_), k.to});
        }
        for (size_t i = 0; i < p.totals.size(); i++) {
            if (p.totals[i].unread) {
                continue;
            }
            LOGOS_TRY(auto e, total(p.totals[i], q));
            each_.push_back({std::move(e), cells_.totals[i]});
        }
        return {};
    }
    const std::vector<uint8_t>& extremes() const noexcept { return extremes_; }

    Expected<void> parts(std::span<const Word> row, Grouping::Parts& to)
    {
        if (cells_.always && row[*cells_.always]) {
            to.add(0, ALWAYS);
            return {};
        }
        to.add(0, sides_ ? row[cells_.columns[0].cell] : ROW);
        const size_t mark = s_.pool().mark();
        for (size_t i = 0; i < each_.size(); i++) {
            if (auto r = each_[i].is->parts(row, Out(to, Word(i + 1) << PLACE)); !r) {
                return s_.failed(r.error(), views_);
            }
        }
        s_.pool().release(mark);
        return {};
    }

    Expected<void> rows(Parts parts, std::span<const std::optional<Word>> extremes, Grouping::Rows& to)
    {
        const size_t g = cells_.group;
        out_.assign(cells_.out.size() - g, 0);
        for (size_t c = 0; c < out_.size(); c++) {
            out_[c] = cells_.out[g + c] == ee::Kind::unsigned_ ? 0 : s_.cells().null(cells_.out[g + c]);
        }
        int64_t rows = 0, left = 0, right = 0;
        for (; !parts.empty() && parts[0].which == 0; parts = parts.subspan(1)) {
            const auto& p = parts[0];
            if (sides_) {
                (flow::int_of_word(p.part) ? right : left) = p.times;
            }
            else if (p.part == ROW) {
                rows = p.times;
            }
        }
        int64_t times = 1;
        if (sides_) {
            const bool both = sides_->first == SetOp::intersect;
            times = both ? std::min(left, right) : sides_->second ? left - right : right ? 0 : left;
            times = sides_->second ? times : std::min<int64_t>(times, 1);
        }
        const size_t mark = s_.pool().mark();
        for (size_t i = 0; i < each_.size(); i++) {
            size_t n = 0;
            while (n < parts.size() && parts[n].which >> PLACE == i + 1) {
                n++;
            }
            const auto r = each_[i].is->value(parts.first(n), rows, extremes);
            parts = parts.subspan(n);
            if (!r) {
                return s_.failed(r.error(), views_);
            }
            const Layout::Column& c = each_[i].to;
            if (*r) {
                out_[c.cell - g] = **r;
                continue;
            }
            out_[c.cell - g] = s_.cells().null(cells_.out[c.cell]);
            if (c.null) {
                out_[c.null->cell - g] |= Word{1} << c.null->bit;
            }
        }
        s_.pool().release(mark);
        for (int64_t i = 0; i < times; i++) {
            if (cells_.copy) {
                out_[*cells_.copy - g] = flow::word_of_int(i);
            }
            to.row(out_);
        }
        return {};
    }

private:
    struct Made {
        std::unique_ptr<Each> is;
        Layout::Column to;
    };
    static constexpr Word ROW = 0, ALWAYS = 1;   // the parts of number 0

    GroupCells cells_;
    std::optional<std::pair<SetOp, bool>> sides_;
    Scalars& s_;
    std::set<uint64_t> views_;
    std::vector<Made> each_;
    std::vector<uint8_t> extremes_;
    std::vector<Word> out_;

    Column column(const SExpr& slot) const { return {cells_.columns[size_t(slot->get_index())]}; }

    Expected<std::unique_ptr<Each>> total(const Total& t, Query& q)
    {
        if (t.kind == Total::single) {
            return std::make_unique<Single>(Column{cells_.columns[t.at]});
        }
        const SAgg& a = t.is;
        if (!t.native) {
            return whichever(t, q);
        }
        switch (a.fn) {
            case AggFn::count_star: return std::make_unique<Count>(std::nullopt);
            case AggFn::count: return std::make_unique<Count>(column(a.arg));
            case AggFn::bool_and:
            case AggFn::bool_or: return std::make_unique<Truth>(column(a.arg), a.fn == AggFn::bool_and);
            case AggFn::min:
            case AggFn::max: {
                Column c = column(a.arg);
                if (cell_kind(c.is.type) == ee::Kind::symbol) {
                    return std::make_unique<Compared>(std::move(c), s_, a.fn == AggFn::max);
                }
                extremes_.push_back(a.fn == AggFn::max);
                return std::make_unique<End>(std::move(c), extremes_.size() - 1);
            }
            default: break;
        }
        Column c = column(a.arg);
        const TypeId of = c.is.type.id;
        const bool mean = a.fn == AggFn::avg;
        if (is_integer(of)) {
            return std::make_unique<Integers>(std::move(c), t.type, mean, s_);
        }
        if (is_float(of)) {
            return std::make_unique<Floats>(std::move(c), t.type, mean, s_);
        }
        if (of == TypeId::interval) {
            return std::make_unique<Intervals>(std::move(c), t.type, mean, s_);
        }
        return std::make_unique<Decimals>(std::move(c), t.type, mean, s_);
    }

    Expected<std::unique_ptr<Each>> whichever(const Total& t, Query& q)
    {
        // The columns that it reads, and the aggregate over them.
        SAgg a = t.is;
        std::vector<int> slots;
        const auto each = [&](auto&& fn) {
            for (auto* e: {&a.arg, &a.arg2, &a.filter, &a.raw, &a.raw2}) {
                if (*e) {
                    fn(*e);
                }
            }
            for (auto* es: {&a.order, &a.direct}) {
                std::ranges::for_each(*es, fn);
            }
        };
        each([&](SExpr& e) { slots_of(*e, slots); });
        std::ranges::sort(slots);
        slots.erase(std::ranges::unique(slots).begin(), slots.end());
        std::vector<int> map(cells_.columns.size(), -1);
        std::vector<Column> columns;
        std::vector<SqlType> types;
        std::vector<std::string> names;
        for (const int s: slots) {
            map[size_t(s)] = int(columns.size());
            columns.push_back({cells_.columns[size_t(s)]});
            types.push_back(columns.back().is.type);
            names.emplace_back();
        }
        each([&](SExpr& e) { e = remap(e, map); });
        const BindScope in(q.document());
        std::vector<SAgg> aggs;
        aggs.push_back(std::move(a));
        LOGOS_TRY(auto plan, compile(make::aggregate(make::worktable(Whichever::TABLE, std::move(types), std::move(names)), {}, std::move(aggs))));
        return std::make_unique<Whichever>(std::move(columns), std::move(plan), t.type, s_);
    }
};

}

Expected<circuit::Grouping> grouping(std::string name, const Part& p, GroupCells cells, Query& q, Scalars& scalars, uint64_t view)
{
    Grouping g;
    g.name = std::move(name);
    g.group = cells.group;
    g.values.assign(cells.out.begin() + ptrdiff_t(cells.group), cells.out.end());
    auto of = std::make_shared<Groups>(p, std::move(cells), scalars, view);
    LOGOS_TRY_VOID(of->make(p, q));
    g.extremes = of->extremes();
    g.parts = [of, keeps = q.pool](std::span<const Word> row, Grouping::Parts& to) { return of->parts(row, to); };
    g.rows = [of](std::span<const Word>, Parts parts, std::span<const std::optional<Word>> extremes, Grouping::Rows& to) { return of->rows(parts, extremes, to); };
    return g;
}

}
