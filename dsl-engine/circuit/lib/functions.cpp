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

#include "functions.hpp"

#include "levels.hpp"

#include <memoria/ee/chance.hpp>
#include <memoria/ee/path.hpp>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <limits>

namespace memoria::circuit {

using ee::Kind;
using flow::int_of_word;
using flow::Op;
using flow::real_of_word;
using flow::SelectOp;
using flow::word_of_int;
using flow::word_of_real;

namespace {

const std::map<std::string_view, Fn>& functions()
{
    static const std::map<std::string_view, Fn> all{
        {"=", Fn::eq}, {"!=", Fn::ne}, {"<", Fn::lt}, {"<=", Fn::le}, {">", Fn::gt}, {">=", Fn::ge},
        {"+", Fn::add}, {"-", Fn::sub}, {"*", Fn::mul}, {"/", Fn::div}, {"%", Fn::mod}, {"^", Fn::pow},
        {"min", Fn::min}, {"max", Fn::max}, {"neg", Fn::neg},
        {"band", Fn::band}, {"bor", Fn::bor}, {"bxor", Fn::bxor}, {"bshl", Fn::bshl}, {"bshr", Fn::bshr},
        {"bshru", Fn::bshru}, {"bnot", Fn::bnot},
        {"land", Fn::land}, {"lor", Fn::lor}, {"lxor", Fn::lxor}, {"lnot", Fn::lnot},
        {"cat", Fn::cat}, {"strlen", Fn::strlen}, {"substr", Fn::substr}, {"ord", Fn::ord},
        {"to_number", Fn::to_number}, {"to_string", Fn::to_string}, {"to_unsigned", Fn::to_unsigned},
        {"to_float", Fn::to_float}, {"match", Fn::match}, {"contains", Fn::contains},
        {"true", Fn::yes}, {"false", Fn::no}, {"not", Fn::not_}, {"bits", Fn::bits}, {"lot", Fn::lot},
        {"path", Fn::path}, {"steps", Fn::steps}, {"len", Fn::len}, {"up", Fn::up}, {"common", Fn::common},
        {"@pack", Fn::pack}, {"@rf", Fn::field}, {"range", Fn::range}, {"@outside", Fn::outside}, {"@text", Fn::shown},
        {"@least", Fn::least}, {"@greatest", Fn::greatest}, {"@onward", Fn::onward},
    };
    return all;
}

}

static std::atomic<ValueText> value_text{};
void set_value_text(ValueText fn) noexcept { value_text.store(fn, std::memory_order_release); }

std::optional<Fn> function_of(std::string_view name) noexcept
{
    const auto it = functions().find(name);
    return it == functions().end() ? std::nullopt : std::optional(it->second);
}

std::string_view name_of(Fn fn) noexcept
{
    for (const auto& [name, f]: functions()) {
        if (f == fn) {
            return name;
        }
    }
    return "and";
}

const std::regex* World::regex(std::string_view pattern)
{
    Regexes& all = lent ? *lent : regexes;
    auto it = all.find(pattern);
    if (it == all.end()) {
        if (all.size() == 4096) {
            all.clear();                // patterns made by rules: no more than so many are kept
        }
        std::optional<std::regex> re;
        try {
            re.emplace(std::string(pattern));
        }
        catch (const std::regex_error&) {
        }
        it = all.emplace(std::string(pattern), std::move(re)).first;
    }
    return it->second ? &*it->second : nullptr;
}

std::optional<std::vector<SelectOp>> as_select(std::span<const Call> code)
{
    std::vector<SelectOp> ops;
    for (const Call& c: code) {
        const Kind k = c.kinds.empty() ? Kind::symbol : c.kinds[0];
        const bool f = k == Kind::float_, n = k == Kind::number, two = c.args.size() == 2;
        const bool ordered = f || n || k == Kind::unsigned_;
        const uint32_t a = c.args.empty() ? 0 : c.args[0], b = two ? c.args[1] : 0;
        switch (c.fn) {
            case Fn::eq: ops.push_back({Op::eq, a, b}); continue;
            case Fn::ne: ops.push_back({Op::ne, a, b}); continue;
            case Fn::lt: if (ordered) { ops.push_back({Op::lt, a, b}); continue; } break;
            case Fn::le: if (ordered) { ops.push_back({Op::le, a, b}); continue; } break;
            case Fn::gt: if (ordered) { ops.push_back({Op::lt, b, a}); continue; } break;
            case Fn::ge: if (ordered) { ops.push_back({Op::le, b, a}); continue; } break;
            case Fn::add: if (f || n) { ops.push_back({f ? Op::fadd : Op::iadd, a, b}); continue; } break;
            case Fn::sub: if (f || n) { ops.push_back({f ? Op::fsub : Op::isub, a, b}); continue; } break;
            case Fn::mul: if (f || n) { ops.push_back({f ? Op::fmul : Op::imul, a, b}); continue; } break;
            case Fn::div: if (f) { ops.push_back({Op::fdiv, a, b}); continue; } break;
            case Fn::to_float: if (n) { ops.push_back({Op::itof, a, 0}); continue; } break;
            case Fn::not_: ops.push_back({Op::bnot, a, 0}); continue;
            case Fn::both: ops.push_back({Op::band, a, b}); continue;
            default: break;
        }
        return std::nullopt;
    }
    return ops;
}

namespace {

template <typename T>
bool integer(Fn fn, T a, T b, T& out) noexcept
{
    using U = std::make_unsigned_t<T>;
    switch (fn) {
        case Fn::add: out = T(U(a) + U(b)); return true;
        case Fn::sub: out = T(U(a) - U(b)); return true;
        case Fn::mul: out = T(U(a) * U(b)); return true;
        case Fn::div:
        case Fn::mod:
            if (b == 0) {
                return false;
            }
            if constexpr (std::is_signed_v<T>) {
                if (a == std::numeric_limits<T>::min() && b == -1) {
                    return false;
                }
            }
            out = fn == Fn::div ? a / b : a % b;
            return true;
        case Fn::pow: {
            if constexpr (std::is_signed_v<T>) {
                if (b < 0) {
                    out = a == 1 ? 1 : a == -1 ? (b % 2 == 0 ? 1 : -1) : 0;
                    return true;
                }
            }
            U base = U(a), r = 1;
            for (U e = U(b); e != 0; e >>= 1) {
                r = e & 1 ? U(r * base) : r;
                base = U(base * base);
            }
            out = T(r);
            return true;
        }
        case Fn::min: out = std::min(a, b); return true;
        case Fn::max: out = std::max(a, b); return true;
        case Fn::band: out = a & b; return true;
        case Fn::bor: out = a | b; return true;
        case Fn::bxor: out = a ^ b; return true;
        case Fn::bshl: out = T(U(a) << (U(b) & 63)); return true;
        case Fn::bshr: out = T(a >> (U(b) & 63)); return true;
        case Fn::bshru: out = T(U(a) >> (U(b) & 63)); return true;
        case Fn::land: out = a != 0 && b != 0; return true;
        case Fn::lor: out = a != 0 || b != 0; return true;
        case Fn::lxor: out = (a != 0) != (b != 0); return true;
        default: return false;
    }
}

bool real(Fn fn, double a, double b, double& out) noexcept
{
    switch (fn) {
        case Fn::add: out = a + b; return true;
        case Fn::sub: out = a - b; return true;
        case Fn::mul: out = a * b; return true;
        case Fn::div: out = a / b; return true;
        case Fn::mod: out = std::fmod(a, b); return true;
        case Fn::pow: out = std::pow(a, b); return true;
        case Fn::min: out = std::min(a, b); return true;
        case Fn::max: out = std::max(a, b); return true;
        default: return false;
    }
}

std::string written(Kind k, Word w)
{
    if (k == Kind::float_) {
        char s[512];
        const double v = real_of_word(w);
        std::snprintf(s, sizeof(s), "%f", v != v ? std::fabs(v) : v);     // Soufflé's
        return s;
    }
    return k == Kind::unsigned_ ? std::to_string(w) : std::to_string(int_of_word(w));
}

// A value as another kind of number; false when it is none.
bool convert(Kind from, Kind to, Word w, const flow::Symbols& symbols, Word& out)
{
    if (from == to) {
        out = w;
        return true;
    }
    if (from == Kind::symbol) {
        ee::SymbolTable none;
        const auto v = ee::parse(to, symbols.text(w), none);
        if (!v) {
            return false;
        }
        out = to == Kind::number ? word_of_int(ee::as_i64(*v)) : to == Kind::float_ ? word_of_real(ee::as_f64(*v)) : *v;
        return true;
    }
    if (to == Kind::float_) {
        out = word_of_real(from == Kind::unsigned_ ? double(w) : double(int_of_word(w)));
        return true;
    }
    if (from == Kind::float_) {
        const double d = real_of_word(w);
        if (to == Kind::number) {
            if (!(d >= -0x1p63 && d < 0x1p63)) {
                return false;
            }
            out = word_of_int(int64_t(d));
            return true;
        }
        if (!(d > -1.0 && d < 0x1p64)) {
            return false;
        }
        out = uint64_t(d);
        return true;
    }
    out = to == Kind::number ? word_of_int(int64_t(w)) : Word(int_of_word(w));
    return true;
}

// One call; false when it fails. Not of a function from outside.
bool call(const Call& c, std::span<const Word> a, World& world, Word& out)
{
    auto text = [&](size_t i) { return world.symbols.text(a[i]); };
    const Kind k = c.kinds.empty() ? Kind::boolean : c.kinds[0];
    switch (c.fn) {
        case Fn::yes: out = 1; return true;
        case Fn::no: out = 0; return true;
        case Fn::not_: out = a[0] ^ 1; return true;
        case Fn::both: out = a[0] & a[1]; return true;
        case Fn::eq: out = a[0] == a[1]; return true;
        case Fn::ne: out = a[0] != a[1]; return true;
        case Fn::lt: out = k == Kind::symbol ? text(0) < text(1) : a[0] < a[1]; return true;
        case Fn::le: out = k == Kind::symbol ? text(0) <= text(1) : a[0] <= a[1]; return true;
        case Fn::gt: out = k == Kind::symbol ? text(0) > text(1) : a[0] > a[1]; return true;
        case Fn::ge: out = k == Kind::symbol ? text(0) >= text(1) : a[0] >= a[1]; return true;
        case Fn::contains: out = text(1).find(text(0)) != std::string_view::npos; return true;
        case Fn::match: {
            const std::regex* re = world.regex(text(0));
            if (!re) {
                return false;
            }
            const auto t = text(1);
            out = std::regex_match(t.begin(), t.end(), *re);
            return true;
        }
        case Fn::strlen: out = word_of_int(int64_t(text(0).size())); return true;
        case Fn::ord: out = word_of_int(int64_t(a[0])); return true;
        case Fn::substr: {
            const auto t = text(0);
            const int64_t from = int_of_word(a[1]), n = int_of_word(a[2]);
            const bool in = from >= 0 && uint64_t(from) <= t.size() && n >= 0;
            out = world.symbols.intern(in ? std::string(t.substr(size_t(from), size_t(n))) : std::string());
            return true;
        }
        case Fn::shown: {
            const auto fn = value_text.load(std::memory_order_acquire);
            auto t = fn ? fn(text(1), text(0)) : std::nullopt;
            if (!t) {
                return false;
            }
            out = world.symbols.intern(*t);
            return true;
        }
        case Fn::to_string: out = k == Kind::symbol ? a[0] : world.symbols.intern(written(k, a[0])); return true;
        case Fn::to_number:
        case Fn::to_unsigned:
        case Fn::to_float: return convert(k, c.result, a[0], world.symbols, out);
        case Fn::pack: {
            std::vector<Records::Field> fields;
            for (size_t i = 0; i < a.size(); i++) {
                fields.push_back({c.kinds[i], a[i]});
            }
            out = world.records.intern(fields);
            return true;
        }
        case Fn::field: {
            const auto f = world.records.field(a[0], size_t(int_of_word(a[1])));
            if (!f || f->kind != c.result) {
                return false;
            }
            out = f->word;
            return true;
        }
        case Fn::bits:
        case Fn::lot: {
            std::optional<int64_t> v;
            if (c.fn == Fn::bits) {
                v = ee::code_length(int_of_word(a[0]), int_of_word(a[1]));
            }
            else {
                ee::Lot lot;
                for (size_t i = 1; i < a.size(); i++) {
                    switch (c.kinds[i]) {
                        case Kind::symbol: lot.text(text(i)); break;
                        case Kind::float_: lot.real(real_of_word(a[i])); break;
                        case Kind::unsigned_: lot.unsigned_(a[i]); break;
                        default: lot.number(int_of_word(a[i])); break;
                    }
                }
                v = lot.of(int_of_word(a[0]));
            }
            if (!v) {
                return false;
            }
            out = word_of_int(*v);
            return true;
        }
        case Fn::path:
        case Fn::up:
        case Fn::common: {
            const auto p = c.fn == Fn::up ? ee::path_up(a[0], int_of_word(a[1])) : c.fn == Fn::common ? ee::path_common(a[0], a[1])
                         : a.size() == 1 ? ee::path_of(text(0)) : ee::path_of(int_of_word(a[0]), int_of_word(a[1]));
            out = p.value_or(0);
            return p.has_value();
        }
        case Fn::least:
        case Fn::greatest: out = word_of_int(level_of_best(c.fn == Fn::least ? -1 : 1, int_of_word(a[0]), int_of_word(a[1]))); return true;
        case Fn::onward: out = word_of_int(level_onward(int_of_word(a[0]))); return true;
        case Fn::len: out = a[0] ? word_of_int(ee::path_len(a[0])) : 0; return a[0] != 0;
        case Fn::steps: {
            const auto s = ee::path_steps(a[0]);
            if (!s) {
                return false;
            }
            out = world.symbols.intern(*s);
            return true;
        }
        case Fn::neg: out = k == Kind::float_ ? word_of_real(-real_of_word(a[0]))
                          : k == Kind::unsigned_ ? 0 - a[0] : word_of_int(int64_t(0 - uint64_t(int_of_word(a[0]))));
            return true;
        case Fn::bnot: out = ~a[0]; if (k == Kind::number) out = word_of_int(~int_of_word(a[0])); return true;
        case Fn::lnot: out = k == Kind::number ? word_of_int(int_of_word(a[0]) == 0) : a[0] == 0; return true;
        case Fn::outside:
        case Fn::range: return false;               // the last call, not one of these
        default: break;
    }
    // From the left, of as many as there are.
    if (k == Kind::symbol) {
        if (c.fn == Fn::min || c.fn == Fn::max) {
            out = a[0];
            for (const Word w: a.subspan(1)) {
                const int d = world.symbols.text(w).compare(world.symbols.text(out));
                out = (c.fn == Fn::min ? d < 0 : d > 0) ? w : out;
            }
            return true;
        }
        if (c.fn != Fn::cat && c.fn != Fn::add) {
            return false;
        }
        std::string s;
        for (size_t i = 0; i < a.size(); i++) {
            s += text(i);
        }
        out = world.symbols.intern(s);
        return true;
    }
    if (k == Kind::float_) {
        double v = real_of_word(a[0]);
        for (const Word w: a.subspan(1)) {
            if (!real(c.fn, v, real_of_word(w), v)) {
                return false;
            }
        }
        out = word_of_real(v);
        return true;
    }
    if (k == Kind::unsigned_) {
        uint64_t v = a[0];
        for (const Word w: a.subspan(1)) {
            if (!integer<uint64_t>(c.fn, v, w, v)) {
                return false;
            }
        }
        out = v;
        return true;
    }
    int64_t v = int_of_word(a[0]);
    for (const Word w: a.subspan(1)) {
        if (!integer<int64_t>(c.fn, v, int_of_word(w), v)) {
            return false;
        }
    }
    out = word_of_int(v);
    return true;
}

// range(from, to[, step]): from up or down to, not including, to. A step that leads nowhere
// gives nothing.
template <typename Give>
Expected<void> each_of(Kind k, std::span<const Word> a, Give&& give)
{
    const bool has_step = a.size() == 3;
    if (k == Kind::float_) {
        const double from = real_of_word(a[0]), to = real_of_word(a[1]);
        const double step = has_step ? real_of_word(a[2]) : from <= to ? 1 : -1;
        if (step == 0 && from == to) {
            return give(a[0]);
        }
        for (double x = from; (step > 0 ? x < to : x > to) && x + step != x; x += step) {
            LOGOS_TRY_VOID(give(word_of_real(x)));
        }
        return {};
    }
    const bool u = k == Kind::unsigned_;
    const auto value = [&](Word w) { return u ? __int128(w) : __int128(int_of_word(w)); };
    const __int128 from = value(a[0]), to = value(a[1]);
    const __int128 step = has_step ? value(a[2]) : from <= to ? 1 : -1;
    if (step == 0) {
        return from == to && !u ? give(a[0]) : Expected<void>{};
    }
    for (__int128 x = from; step > 0 ? x < to : x > to; x += step) {
        LOGOS_TRY_VOID(give(u ? Word(x) : word_of_int(int64_t(x))));
    }
    return {};
}

}

Function::Function(size_t columns, std::vector<Call> code, std::optional<uint32_t> keep, std::vector<uint32_t> out):
    columns_(columns), code_(std::move(code)), keep_(keep), out_(std::move(out)),
    registers_(columns + code_.size()), row_(out_.size()), is_(code_.size())
{
    for (size_t c = 0; c < code_.size(); c++) {
        is_[c] = code_[c].result == Kind::symbol && code_[c].fn != Fn::field ? TEXT : 0;
    }
    std::vector<uint32_t> all;
    if (keep_) {
        all.push_back(*keep_);
    }
    while (!all.empty()) {
        const uint32_t at = all.back();
        all.pop_back();
        if (at < columns_) {
            continue;
        }
        is_[at - columns_] |= MUST;
        if (const Call& c = code_[at - columns_]; c.fn == Fn::both) {
            all.insert(all.end(), c.args.begin(), c.args.end());
        }
    }
}

Expected<Rows> Function::run(const Rows& in, World& world, Runner& counted)
{
    Rows out(out_.size());
    const bool many = !code_.empty() && code_.back().fn == Fn::range;
    const size_t calls = code_.size() - many;
    constexpr size_t OFTEN = 4096;
    size_t made = 0, texts = world.symbols.text_bytes();
    auto arguments = [&](const Call& c) {
        args_.clear();
        for (const uint32_t r: c.args) {
            args_.push_back(registers_[r]);
        }
        return std::span<const Word>(args_);
    };
    for (const auto& f: in.frames()) {
        const BatchView v = f.view();
        for (size_t i = 0; i < v.rows(); i++) {
            for (size_t c = 0; c < columns_; c++) {
                registers_[c] = v.column(c)[i];
            }
            bool good = true;
            for (size_t c = 0; good && c < calls; c++) {
                if (code_[c].fn == Fn::outside) {
                    LOGOS_TRY(good, world.outside[code_[c].outside].call(arguments(code_[c]), registers_[columns_ + c]));
                }
                else {
                    good = call(code_[c], arguments(code_[c]), world, registers_[columns_ + c]);
                }
                if (is_[c] & TEXT) {
                    const size_t now = world.symbols.text_bytes();
                    made += (now - texts) / TEXT_A_ROW;
                    texts = now;
                    if (made >= OFTEN) [[unlikely]] {
                        LOGOS_TRY_VOID(counted.count(std::exchange(made, 0)));
                    }
                }
                good = good && (!(is_[c] & MUST) || registers_[columns_ + c]);
            }
            if (!good || (keep_ && !registers_[*keep_])) {
                continue;
            }
            auto give = [&]() -> Expected<void> {
                for (size_t c = 0; c < out_.size(); c++) {
                    row_[c] = registers_[out_[c]];
                }
                return out.append(row_, v.weights()[i]);
            };
            if (many) {
                LOGOS_TRY_VOID(each_of(code_.back().kinds[0], arguments(code_.back()), [&](Word w) -> Expected<void> {
                    registers_.back() = w;
                    if (++made >= OFTEN) [[unlikely]] {
                        LOGOS_TRY_VOID(counted.count(std::exchange(made, 0)));
                    }
                    return give();
                }));
            }
            else {
                LOGOS_TRY_VOID(give());
            }
        }
    }
    LOGOS_TRY_VOID(counted.count(made));
    return out;
}

std::optional<Function::Failure> Function::failure(std::span<const Word> in, World& world)
{
    std::ranges::copy(in, registers_.begin());
    const auto arguments = [&](const Call& c) {
        std::vector<Word> a;
        for (const uint32_t r: c.args) {
            a.push_back(registers_[r]);
        }
        return a;
    };
    for (size_t c = 0; c < code_.size(); c++) {
        if (code_[c].fn == Fn::range) {
            break;
        }
        const bool good = code_[c].fn == Fn::outside ? world.outside[code_[c].outside].call(arguments(code_[c]), registers_[columns_ + c]).value_or(false)
                                                     : call(code_[c], arguments(code_[c]), world, registers_[columns_ + c]);
        if (!good) {
            return Failure{c, arguments(code_[c]), true};
        }
    }
    if (!keep_ || registers_[*keep_]) {
        return {};
    }
    // Down to the side that is false.
    uint32_t at = *keep_;
    while (at >= columns_ && code_[at - columns_].fn == Fn::both) {
        const auto& args = code_[at - columns_].args;
        at = registers_[args[0]] ? args[1] : args[0];
    }
    return at < columns_ ? Failure{code_.size(), {}, false} : Failure{at - columns_, arguments(code_[at - columns_]), false};
}

}
