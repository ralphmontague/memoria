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

#include "steps.hpp"

#include <algorithm>
#include <optional>

namespace memoria::sql {

using circuit::Word;
using Field = circuit::Records::Field;

namespace {

// The number a field has if it is a record's.
int64_t ref_of(const Value& v) noexcept { return v.i; }
int64_t ref_of(const Field& f) noexcept { return flow::int_of_word(f.word); }

}

Steps::Steps(const ee::Program& program, DlState& dl, std::vector<circuit::Relation> relations, size_t rounds):
    program_(program), dl_(dl), circuit_(std::move(relations), {.rounds = rounds})
{}

Expected<std::unique_ptr<Steps>> Steps::make(const ee::Program& program, DlState& dl, size_t rounds)
{
    std::vector<circuit::Relation> relations;
    for (const auto& r: program.rels) {
        circuit::Relation is{r.name, {}};
        for (const auto& a: r.attrs) {
            is.kinds.push_back(a.kind);
        }
        relations.push_back(std::move(is));
    }
    std::unique_ptr<Steps> s(new Steps(program, dl, std::move(relations), rounds));
    // ord() is a symbol's number, so the engine's symbols come first and in its order.
    std::vector<std::string_view> symbols(dl.ordinals.size());
    for (const auto& [text, n]: dl.ordinals) {
        symbols[size_t(n)] = text;
    }
    for (const auto text: symbols) {
        s->circuit_.symbols().intern(text);
    }
    for (const auto& r: program.rules) {
        if (r.body.empty() && std::ranges::all_of(r.head.args, [](const auto& x) { return x->op == ee::ExprOp::constant; })) {
            continue;
        }
        if (auto took = s->circuit_.change_rule(r, 1); !took) {
            return make_error(error_code(took.error()), "{}:{}", program.file, took.error().message());
        }
    }
    return s;
}

// The fields of the record `ref` of this type; none if the value is what it is: no record, an
// enumeration's, nil, or a number that no such record has.
template<class Get>
auto Steps::fields_of(const std::string& type, int64_t ref, Get&& get) const -> const Fields*
{
    if (type.empty() || program_.is_enum(type)) {
        return nullptr;
    }
    const Fields* fields = nullptr;
    if (const auto a = program_.adts.find(type); a != program_.adts.end()) {
        const auto tag = get(ref, 0);
        if (!tag || ref_of(*tag) < 0 || size_t(ref_of(*tag)) >= a->second.size()) {
            return nullptr;
        }
        fields = &program_.records.at("$" + a->second[size_t(ref_of(*tag))]);
    }
    else if (const auto r = program_.records.find(type); r != program_.records.end() && ref != 0) {
        fields = &r->second;
    }
    return fields && (fields->empty() || get(ref, fields->size() - 1)) ? fields : nullptr;
}

// A value of the one side made on the other, a record's fields first. A loop over the records
// open: a list may be many thousands long.
template<class From, class To, class Get, class Plain, class Make>
To Steps::over(const std::string& type, const From& v, Seen<int64_t>& seen, Get&& get, Plain&& plain, Make&& make)
{
    struct Open {
        const Fields* fields;
        int64_t ref;
        std::vector<To> made;
    };
    std::vector<Open> open;
    const auto begin = [&](const std::string& t, const From& x) -> std::optional<To> {
        const Fields* fields = fields_of(t, ref_of(x), get);
        if (!fields) {
            return plain(x);
        }
        if (const auto it = seen.find({fields, ref_of(x)}); it != seen.end()) {
            return make.number(it->second);
        }
        open.push_back({fields, ref_of(x), {}});
        return std::nullopt;
    };
    std::optional<To> got = begin(type, v);
    while (!open.empty()) {
        Open& o = open.back();
        if (got) {
            o.made.push_back(*std::exchange(got, std::nullopt));
        }
        if (const size_t i = o.made.size(); i < o.fields->size()) {
            got = begin((*o.fields)[i].record, *get(o.ref, i));     // `o` is not used after it
            continue;
        }
        const int64_t n = make.record(o.made);
        seen.emplace(std::pair{o.fields, o.ref}, n);
        open.pop_back();
        got = make.number(n);
    }
    return *got;
}

Field Steps::word_of(const Value& v)
{
    switch (v.type) {
        case TypeId::text: return {ee::Kind::symbol, circuit_.symbols().intern(v.s)};
        case TypeId::float8: return {ee::Kind::float_, flow::word_of_real(v.f)};
        case TypeId::ubigint: return {ee::Kind::unsigned_, Word(v.i)};
        default: return {ee::Kind::number, flow::word_of_int(v.i)};
    }
}

Value Steps::value_of(Field f)
{
    switch (f.kind) {
        case ee::Kind::symbol: return Value::of_text(TypeId::text, circuit_.symbols().text(f.word));
        case ee::Kind::float_: return Value::of_float(TypeId::float8, flow::real_of_word(f.word));
        case ee::Kind::unsigned_: return Value::of_int(TypeId::ubigint, int64_t(f.word));
        default: return Value::of_int(TypeId::int8, flow::int_of_word(f.word));
    }
}

Word Steps::in(const std::string& type, const Value& v)
{
    struct {
        circuit::Records& records;
        Field number(int64_t n) const { return {ee::Kind::number, flow::word_of_int(n)}; }
        int64_t record(const std::vector<Field>& fields) const { return flow::int_of_word(records.intern(fields)); }
    } make{circuit_.records()};
    return over<Value, Field>(type, v, in_, [&](int64_t ref, size_t i) { return dl_.field(ref, i); },
                              [&](const Value& x) { return word_of(x); }, make).word;
}

Value Steps::out(const std::string& type, Field f)
{
    struct {
        DlState& dl;
        Value number(int64_t n) const { return Value::of_int(TypeId::int8, n); }
        int64_t record(const std::vector<Value>& fields) const { return dl.pack(fields.data(), fields.size()); }
    } make{dl_};
    return over<Field, Value>(type, f, out_, [&](int64_t ref, size_t i) { return circuit_.records().field(flow::word_of_int(ref), i); },
                              [&](const Field& x) { return value_of(x); }, make);
}

Expected<void> Steps::change(int rel, RowRef row, int weight)
{
    const auto& attrs = program_.rels[size_t(rel)].attrs;
    words_.clear();
    for (size_t i = 0; i < row.size(); i++) {
        words_.push_back(in(attrs[i].record, row[i]));
    }
    return circuit_.change(size_t(rel), words_, weight);
}

Expected<void> Steps::step()
{
    // The circuit may give the numbers of what is gone to others.
    in_.clear();
    out_.clear();
    return circuit_.step();
}

RowRef Steps::row_of(int rel, std::span<const Word> words)
{
    const auto& attrs = program_.rels[size_t(rel)].attrs;
    values_.clear();
    for (size_t i = 0; i < words.size(); i++) {
        values_.push_back(out(attrs[i].record, {attrs[i].kind, words[i]}));
    }
    return values_;
}

void Steps::changes(int rel, const std::function<void(RowRef, int64_t)>& fn)
{
    circuit_.changes(size_t(rel), [&](auto words, int64_t w) { fn(row_of(rel, words), w); });
}

void Steps::rows(int rel, const std::function<void(RowRef)>& fn)
{
    circuit_.rows(size_t(rel), [&](auto words) { fn(row_of(rel, words)); });
}

}
