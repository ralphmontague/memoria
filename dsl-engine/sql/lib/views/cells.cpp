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

#include "cells.hpp"

#include <memoria/flow/batch.hpp>
#include <memoria/sql/array.hpp>
#include <memoria/sql/collation.hpp>
#include <memoria/sql/dense_key.hpp>
#include <memoria/sql/dense_row.hpp>

#include <algorithm>
#include <bit>

namespace memoria::sql::views {

namespace {

// As flow::word_of_real, but -0, which SQL shows, is a word of its own, before 0.
Word word_of_float(double v) noexcept
{
    const Word b = std::bit_cast<Word>(v);
    return v != v ? ~Word{0} : b ^ (Word(int64_t(b) >> 63) | flow::SIGN);
}

// Its bytes are the symbol's: Datalog's symbols are the same then.
bool is_text(TypeId t) noexcept { return t == TypeId::text || t == TypeId::varchar; }

}

ee::Kind cell_kind(const SqlType& t) noexcept
{
    return !dense::in_slot(t.id) ? ee::Kind::symbol : is_float(t.id) ? ee::Kind::float_ : ee::Kind::number;
}

bool equal_as_cells(const SqlType& a, const SqlType& b, uint16_t coll) noexcept
{
    if (is_integer(a.id) && is_integer(b.id)) {
        return true;
    }
    if (is_text(a.id) && is_text(b.id)) {
        return !collate_nondeterministic(coll);
    }
    if (a.id != b.id) {
        return false;
    }
    switch (a.id) {
        case TypeId::boolean: case TypeId::date: case TypeId::time: case TypeId::timestamp: case TypeId::timestamptz: case TypeId::oid:
        case TypeId::uuid: case TypeId::bytea:
            return true;
        default: return false;                   // 1.0 = 1.00, -0.0 = 0.0, '1 day' = '24:00'
    }
}

bool same_cell(const SqlType& from, const SqlType& to) noexcept
{
    const auto size = [](TypeId t) { return t == TypeId::int2 ? 2 : t == TypeId::int4 ? 4 : 8; };
    return (is_integer(from.id) && is_integer(to.id) && size(from.id) <= size(to.id)) || (is_float(from.id) && to.id == TypeId::float8)
           || (is_text(from.id) && is_text(to.id) && to.mod < 0);
}

Layout Layout::of(std::span<const SqlType> types, const std::vector<bool>& nullable)
{
    Layout l;
    l.add(types, nullable);
    return l;
}

void Layout::add(std::span<const SqlType> types, const std::vector<bool>& nullable)
{
    const size_t first = columns.size();
    for (const SqlType& t: types) {
        columns.push_back({t, kinds.size(), {}});
        kinds.push_back(cell_kind(t));
    }
    size_t nulls = 0;
    for (size_t i = 0; i < types.size(); i++) {
        if (!nullable[i]) {
            continue;
        }
        if (nulls % NULLS_A_CELL == 0) {
            kinds.push_back(ee::Kind::unsigned_);
        }
        columns[first + i].null = NullBit{kinds.size() - 1, uint8_t(nulls++ % NULLS_A_CELL)};
    }
    shown = kinds.size();
}

void Layout::is_set()
{
    for (size_t i = 0; i < kinds.size(); i++) {
        ids.push_back(i);
    }
}

Word Cells::word(const SqlType& t, const Value& v)
{
    if (dense::in_slot(t.id)) {
        return is_float(t.id) ? word_of_float(v.f) : flow::word_of_int(t.id == TypeId::boolean ? int64_t(v.b) : v.i);
    }
    if (v.type != TypeId::numeric && v.type != TypeId::interval) {
        return symbols_.intern(v.s);
    }
    bytes_.clear();
    dense::encode(std::span(&t, 1), std::span(&v, 1), bytes_);
    return symbols_.intern({reinterpret_cast<const char*>(bytes_.data()), bytes_.size()});
}

Word Cells::null(ee::Kind k)
{
    return k == ee::Kind::symbol ? symbols_.intern("\xff") : k == ee::Kind::float_ ? flow::word_of_real(-5e-324) : flow::word_of_int(INT64_MIN + 1);
}

Word Cells::key(const Value& v, uint16_t coll)
{
    text_.clear();
    const auto string = [&](const Value& of, std::string& out) {
        std::string_view s = of.s;
        while (of.type == TypeId::bpchar && s.ends_with(' ')) {
            s.remove_suffix(1);
        }
        collate_sort_key(coll, s, out);
    };
    if (!v.null && is_string(v.type) && collate_nondeterministic(coll)) {
        text_ = 'c';
        string(v, text_);
    }
    else if (const auto a = !v.null && v.type == TypeId::array && collate_nondeterministic(coll) ? ArrayView::of(v.s) : std::nullopt;
             a && is_string(a->elem())) {
        ArrayBuilder keys(TypeId::bytea);
        std::string one;
        for (const Value& e: *a) {
            one.clear();
            if (!e.null) {
                string(e, one);
            }
            keys.push(e.null ? Value::null_of(TypeId::bytea) : Value::of_text(TypeId::bytea, one));
        }
        keys.set_shape(a->shape());
        const std::string all = std::move(keys).finish();
        dense::key_append(Value::of_text(TypeId::array, all), text_);
    }
    else {
        dense::key_append(v, text_);
    }
    return symbols_.intern(text_);
}

Expected<Value> Cells::value(const SqlType& t, Word w) const
{
    if (dense::in_slot(t.id)) {
        return is_float(t.id)           ? Value::of_float(t.id, flow::real_of_word(w))
               : t.id == TypeId::boolean ? Value::of_bool(flow::int_of_word(w) != 0)
                                         : Value::of_int(t.id, flow::int_of_word(w));
    }
    const std::string_view s = symbols_.text(w);
    if (t.id != TypeId::numeric && t.id != TypeId::interval) {
        return Value::of_text(t.id, s);
    }
    Value v;
    LOGOS_TRY_VOID(dense::decode(std::span(&t, 1), {reinterpret_cast<const uint8_t*>(s.data()), s.size()}, std::span(&v, 1)));
    return v;
}

Expected<void> Cells::values(const Layout& l, std::span<const Word> cells, Row& out) const
{
    out.clear();
    for (const auto& c: l.columns) {
        if (c.null && (cells[c.null->cell] >> c.null->bit & 1)) {
            out.push_back(Value::null_of(c.type.id));
            continue;
        }
        LOGOS_TRY(auto v, value(c.type, cells[c.cell]));
        out.push_back(std::move(v));
    }
    return {};
}

}
