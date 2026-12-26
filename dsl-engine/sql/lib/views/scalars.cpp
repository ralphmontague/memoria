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

#include "scalars.hpp"

#include "../analyze/scalar_ops.hpp"
#include "../exec/compile.hpp"

#include <memoria/sql/datalog.hpp>
#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <format>

namespace memoria::sql::views {

Scalars::Running::Running(Scalars& s, StoreAccess& st): s_(s)
{
    s.ctx_.emplace(&st, s.pool_, s.no_params_);
    s.ctx_->session = st.calls_session;
    s.round_++;
}

Expected<size_t> Scalars::function(Gives gives, const SExpr& e, std::vector<Column> row, const std::shared_ptr<const void>& keeps, uint64_t view)
{
    std::string key = std::format("{}", int(gives));
    for (const auto& c: row) {
        key += std::format(",{}.{}.{}.{}", int(c.type.id), int(c.type.elem), c.type.mod, c.type.coll);
        if (c.null) {
            key += std::format("n{}.{}", c.null->cell, c.null->bit);
        }
    }
    key += ':';
    key_text(*e, key);
    const auto [at, fresh] = numbers_.try_emplace(std::move(key));
    if (!fresh) {
        codes_.at(at->second)->views.insert(view);
        return at->second;
    }
    auto c = std::make_shared<Code>();
    c->gives = gives;
    c->type = e->get_type();
    auto expr = compile(e);
    if (!expr) {
        numbers_.erase(at);
        return Unexpected(std::move(expr.error()));
    }
    c->expr = std::move(*expr);
    c->values.resize(row.size());
    c->row = std::move(row);
    c->keeps = keeps;
    c->views.insert(view);
    at->second = circuit_.add_function({e.doc()->text(e), [this, code = c.get()](std::span<const Word> args, Word& out) { return call(*code, args, out); }, at->first});
    codes_.emplace(at->second, std::move(c));
    return at->second;
}

size_t Scalars::mask(std::vector<Bit> bits, Word always)
{
    std::string key = std::format("mask{}", always);
    for (const auto& b: bits) {
        // By what the function is, not by its number: that is another in another circuit.
        key += b.from ? std::format(",{}<{}.{}", b.bit, b.from->cell, b.from->bit)
                      : std::format(",{}={{{}}}", b.bit, std::ranges::find(numbers_, b.function, [](const auto& n) { return n.second; })->first);
        for (const size_t a: b.args) {
            key += std::format(".{}", a);
        }
    }
    const auto [at, fresh] = numbers_.try_emplace(std::move(key));
    if (!fresh) {
        return at->second;
    }
    struct Asks {
        Bit is;
        std::shared_ptr<Code> code;
    };
    std::vector<Asks> asks;
    for (auto& b: bits) {
        std::shared_ptr<Code> code = b.from ? nullptr : codes_.at(b.function);
        asks.push_back({std::move(b), std::move(code)});
    }
    auto fn = [this, always, asks = std::move(asks), words = std::vector<Word>()](std::span<const Word> args, Word& out) mutable -> Expected<bool> {
        out = always;
        for (const auto& a: asks) {
            bool null = false;
            if (a.is.from) {
                null = args[a.is.from->cell] >> a.is.from->bit & 1;
            }
            else {
                words.clear();
                for (const size_t i: a.is.args) {
                    words.push_back(args[i]);
                }
                LOGOS_TRY_VOID(run(*a.code, words));
                null = a.code->null;
            }
            out |= Word{null} << a.is.bit;
        }
        return true;
    };
    at->second = circuit_.add_function({"NULL", std::move(fn), at->first});
    return at->second;
}

size_t Scalars::instead(uint8_t bit, const std::string& key, std::function<Word()> word)
{
    const auto [at, fresh] = numbers_.try_emplace(std::format("instead{}:{}", bit, key));
    if (fresh) {
        at->second = circuit_.add_function({"or", [bit, word = std::move(word)](std::span<const Word> args, Word& out) -> Expected<bool> {
            out = args[1] >> bit & 1 ? word() : args[0];
            return true;
        }, at->first});
    }
    return at->second;
}

size_t Scalars::trimmed(std::optional<uint8_t> null)
{
    const auto [at, fresh] = numbers_.try_emplace(null ? std::format("trimmed{}", *null) : "trimmed");
    if (fresh) {
        at->second = circuit_.add_function({"trim_scale", [this, null](std::span<const Word> args, Word& out) -> Expected<bool> {
            if (null && (args[1] >> *null & 1)) {
                out = args[0];
                return true;
            }
            const size_t mark = pool_.mark();
            LOGOS_TRY(const Value v, cells_.value(SqlType{TypeId::numeric}, args[0]));
            LOGOS_TRY(const Value is, to_datalog(TypeId::numeric, v, pool_));
            out = cells_.symbols().intern(is.s);
            pool_.release(mark);
            return true;
        }, at->first});
    }
    return at->second;
}

void Scalars::forget(uint64_t view)
{
    for (auto& [number, c]: codes_) {
        c->views.erase(view);
    }
}

Unexpected Scalars::failed(const Error& e, const std::set<uint64_t>& views) const
{
    std::string names;
    for (const uint64_t view: views) {
        names += std::format("{}\"{}\"", names.empty() ? "" : ", ", views_(view));
    }
    return sql_error_fields(sqlstate(e), sql_message(e), sql_detail(e), sql_hint(e),
                            std::format("{} {}", views.size() > 1 ? "one of the incremental materialized views" : "incremental materialized view", names));
}

Expected<void> Scalars::run(Code& c, std::span<const Word> args)
{
    if (c.round == round_ && std::ranges::equal(c.asked, args)) {
        return {};
    }
    c.round = 0;
    for (size_t i = 0; i < c.row.size(); i++) {
        const Column& x = c.row[i];
        if (x.null && (args[x.null->cell] >> x.null->bit & 1)) {
            c.values[i] = Value::null_of(x.type.id);
            continue;
        }
        LOGOS_TRY(c.values[i], cells_.value(x.type, args[i]));
    }
    const size_t mark = pool_.mark();
    auto v = eval(*c.expr, c.values, *ctx_);
    if (!v) [[unlikely]] {
        pool_.release(mark);
        return failed(v.error(), c.views);
    }
    c.null = v->null;
    c.word = c.gives == Gives::truth                                ? Word(!v->null && v->b)
             : c.gives == Gives::key || c.gives == Gives::key_or_null ? cells_.key(*v, c.type.coll)
             : v->null                                              ? cells_.null(cell_kind(c.type))
                                                                    : cells_.word(c.type, *v);
    pool_.release(mark);
    c.asked.assign(args.begin(), args.end());
    c.round = round_;
    return {};
}

Expected<bool> Scalars::call(Code& c, std::span<const Word> args, Word& out)
{
    LOGOS_TRY_VOID(run(c, args));
    out = c.word;
    return c.gives == Gives::truth ? c.word != 0 : c.gives == Gives::cell || c.gives == Gives::key_or_null || !c.null;
}

}
