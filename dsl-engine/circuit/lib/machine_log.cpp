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

#include "machine_log.hpp"

#include <memoria/circuit/machine.hpp>
#include <memoria/ee/pack.hpp>

#include <algorithm>
#include <bit>
#include <set>
#include <string>
#include <unordered_map>

namespace memoria::circuit {

// ---- Declarations

namespace {

void pack(PackWriter& w, const std::vector<ee::Attr>& attrs)
{
    w.number(attrs.size());
    for (const auto& a: attrs) {
        w.text(a.name);
        w.number(uint64_t(a.kind));
        w.text(a.type_name);
        w.text(a.record);
        w.text(a.domain);
    }
}

std::string string_of(PackReader& r) { return std::string(r.text()); }

std::vector<ee::Attr> attrs_of(PackReader& r)
{
    std::vector<ee::Attr> out;
    for (size_t n = r.count(); n > 0 && r.ok; n--) {
        ee::Attr& a = out.emplace_back();
        a.name = string_of(r);
        a.kind = ee::Kind(r.number());
        a.type_name = string_of(r);
        a.record = string_of(r);
        a.domain = string_of(r);
    }
    return out;
}

void pack(PackWriter& w, ee::Loc l)
{
    w.number(l.line);
    w.number(l.column);
}
ee::Loc loc_of(PackReader& r)
{
    const auto line = uint32_t(r.number());
    return {line, uint32_t(r.number())};
}

}

void pack(PackWriter& w, const ee::RelDecl& d)
{
    w.text(d.name);
    pack(w, d.attrs);
    w.number(uint64_t(d.input) | uint64_t(d.output) << 1 | uint64_t(d.printsize) << 2 | uint64_t(d.demand) << 3 | uint64_t(d.single) << 4 | uint64_t(d.open) << 5 | uint64_t(!d.key.empty()) << 6 | uint64_t(d.said) << 7 | uint64_t(d.dated) << 8 | uint64_t(d.circular) << 9 | uint64_t(d.best < 0) << 10 | uint64_t(d.best > 0) << 11 | uint64_t(d.hidden) << 12);
    if (!d.key.empty()) {
        w.number(d.key.size());
        for (const int c: d.key) {
            w.number(uint64_t(c));
        }
    }
    w.number(uint64_t(d.is));
    pack(w, d.loc);
}

ee::RelDecl unpack_relation(PackReader& r)
{
    ee::RelDecl d;
    d.name = string_of(r);
    d.attrs = attrs_of(r);
    const uint64_t flags = r.number();
    d.input = flags & 1;
    d.output = flags & 2;
    d.printsize = flags & 4;
    d.demand = flags & 8;
    d.single = flags & 16;
    d.open = flags & 32;
    d.said = flags & 128;
    d.dated = flags & 256;
    d.circular = flags & 512;
    d.best = int8_t(flags & 1024 ? -1 : flags & 2048 ? 1 : 0);
    d.hidden = flags & 4096;
    if (flags & 64) {
        for (uint64_t n = r.number(); n > 0 && r.ok; n--) {
            const uint64_t c = r.number();
            r.ok = r.ok && c < d.attrs.size();
            d.key.push_back(int(c));
        }
    }
    d.is = ee::RelKind(r.number());
    d.loc = loc_of(r);
    return d;
}

void pack(PackWriter& w, const ee::Program& p)
{
    w.text(p.file);
    w.number(p.rels.size());
    for (const auto& d: p.rels) {
        pack(w, d);
    }
    w.number(p.phases.size());
    for (const auto& f: p.phases) {
        w.text(f);
    }
    w.number(p.budgets.size());
    for (const auto& b: p.budgets) {
        w.text(b.rel);
        w.number(b.levels);
        pack(w, b.loc);
    }
    w.number(p.records.size());
    for (const auto& [name, fields]: p.records) {
        w.text(name);
        pack(w, fields);
    }
    w.number(p.adts.size());
    for (const auto& [name, branches]: p.adts) {
        w.text(name);
        w.number(branches.size());
        for (const auto& b: branches) {
            w.text(b);
        }
    }
    w.number(p.types.size());
    for (const auto& [name, is]: p.types) {
        w.text(name);
        pack(w, std::vector{is});
    }
}

ee::Program unpack_program(PackReader& r)
{
    ee::Program p;
    p.file = string_of(r);
    for (size_t n = r.count(); n > 0 && r.ok; n--) {
        p.add_rel(unpack_relation(r));
    }
    for (size_t n = r.count(); n > 0 && r.ok; n--) {
        p.phases.push_back(string_of(r));
    }
    for (size_t n = r.count(); n > 0 && r.ok; n--) {
        ee::Program::Budget& b = p.budgets.emplace_back();
        b.rel = string_of(r);
        b.levels = r.number();
        b.loc = loc_of(r);
    }
    for (size_t n = r.count(); n > 0 && r.ok; n--) {
        std::string name = string_of(r);
        p.records.emplace(std::move(name), attrs_of(r));
    }
    for (size_t n = r.count(); n > 0 && r.ok; n--) {
        auto& branches = p.adts[string_of(r)];
        for (size_t k = r.count(); k > 0 && r.ok; k--) {
            branches.push_back(string_of(r));
        }
    }
    for (size_t n = r.count(); n > 0 && r.ok; n--) {
        std::string name = string_of(r);
        if (auto is = attrs_of(r); is.size() == 1) {
            p.types.emplace(std::move(name), std::move(is[0]));
        }
        else {
            r.ok = false;
        }
    }
    return p;
}

void pack_definitions(PackWriter& w, const ee::Program& p)
{
    if (p.components.size() == 0 && p.uses.size() == 0) {
        return;
    }
    w.number(p.components.size());
    for (const auto& [name, c]: p.components) {
        w.text(name);
        w.text(c.text);
        w.text(c.file);
        pack(w, c.loc);
    }
    w.number(p.uses.size());
    for (const auto& [name, text]: p.uses) {
        w.text(name);
        w.text(text);
    }
}

void unpack_definitions(PackReader& r, ee::Program& p)
{
    if (!r.ok || !r.more()) {
        return;
    }
    for (size_t n = r.count(); n > 0 && r.ok; n--) {
        std::string name = string_of(r), text = string_of(r), file = string_of(r);
        p.components.emplace(std::move(name), ee::Program::Component{std::move(text), std::move(file), loc_of(r)});
    }
    for (size_t n = r.count(); n > 0 && r.ok; n--) {
        std::string name = string_of(r);
        p.uses.emplace(std::move(name), string_of(r));
    }
}

// ---- A row's cells

namespace {

// The fields of a record type, of an ADT's branch by its tag; null: the type is neither, or an ADT without fields, which is a number.
struct Type {
    const ee::Program& p;
    const std::vector<std::string>* branches{};
    const std::vector<ee::Attr>* fields{};
    bool fact{};                        // of the type `fact`: its fields go by the relation's name

    Type(const ee::Program& program, const std::string& name): p(program)
    {
        if (name.empty()) {
            return;
        }
        if (name == ee::Program::FACT) {
            fact = true;
        }
        else if (const auto a = p.adts.find(name); a != p.adts.end()) {
            branches = p.is_enum(name) ? nullptr : &a->second;
        }
        else if (const auto r = p.records.find(name); r != p.records.end()) {
            fields = &r->second;
        }
    }
    const std::vector<ee::Attr>* branch(int64_t tag) const
    {
        return tag < 0 || size_t(tag) >= branches->size() ? nullptr : p.records.get("$" + (*branches)[size_t(tag)]);
    }
    const std::vector<ee::Attr>* of(std::string_view relation) const { return p.records.get(ee::Program::fact_type(relation)); }
    explicit operator bool() const noexcept { return branches || fields || fact; }
};

constexpr uint64_t NIL = 0, NEW = 1, AGAIN = 2;         // of a record; the last and more: one that the row had already

// A record may be as deep as it likes, so nothing here calls itself.
void put_cells(PackWriter& w, const ee::Program& p, const flow::Symbols& symbols, const Records& records, const std::vector<ee::Attr>& attrs,
               std::span<const Word> row)
{
    struct Cell {
        const std::string* type;
        ee::Kind kind;
        Word word;
        bool nested;
    };
    std::vector<Cell> todo;
    std::unordered_map<Word, uint64_t> had;
    for (size_t i = row.size(); i-- > 0;) {
        todo.push_back({&attrs[i].record, attrs[i].kind, row[i], false});
    }
    while (!todo.empty()) {
        const Cell c = todo.back();
        todo.pop_back();
        if (c.nested) {
            w.number(uint64_t(c.kind));
        }
        if (const Type type(p, *c.type); type) {
            const auto tag = type.branches || type.fact ? records.field(c.word, 0) : std::nullopt;
            const auto* const fields = type.fact ? (tag && tag->kind == ee::Kind::symbol ? type.of(symbols.text(tag->word)) : nullptr)
                                     : !type.branches ? type.fields : tag ? type.branch(flow::int_of_word(tag->word)) : nullptr;
            if (c.word == Records::NIL || !fields) {
                w.number(NIL);
                continue;
            }
            const auto [again, first] = had.emplace(c.word, had.size());
            if (!first) {
                w.number(AGAIN + again->second);
                continue;
            }
            w.number(NEW);
            if (tag && type.fact) {
                w.text(symbols.text(tag->word));
            }
            else if (tag) {
                put_int(w, flow::int_of_word(tag->word));
            }
            for (size_t i = fields->size(); i-- > (tag ? 1u : 0u);) {
                const auto f = records.field(c.word, i).value_or(Records::Field{ee::Kind::number, Records::NIL});
                todo.push_back({&(*fields)[i].record, f.kind, f.word, true});
            }
            continue;
        }
        switch (c.kind) {
            case ee::Kind::symbol: w.text(symbols.used(c.word) ? symbols.text(c.word) : std::string_view{}); break;
            case ee::Kind::float_: w.fixed(std::bit_cast<uint64_t>(flow::real_of_word(c.word))); break;
            case ee::Kind::unsigned_: w.number(c.word); break;
            default: put_int(w, flow::int_of_word(c.word));
        }
    }
}

std::vector<Word> get_cells(PackReader& r, const ee::Program& p, flow::Symbols& symbols, Records& records, const std::vector<ee::Attr>& attrs)
{
    struct Open {
        const std::vector<ee::Attr>* fields;
        std::vector<Records::Field> got;
        size_t number;                      // among the records of the row
        ee::Kind kind;                      // that it is a cell of
    };
    std::vector<Word> row, had;
    std::vector<Open> open;
    while (r.ok && (row.size() < attrs.size() || !open.empty())) {
        const ee::Attr& a = open.empty() ? attrs[row.size()] : (*open.back().fields)[open.back().got.size()];
        const ee::Kind kind = open.empty() ? a.kind : ee::Kind(r.number());
        std::optional<Word> word;
        if (const Type type(p, a.record); type) {
            const uint64_t is = r.number();
            if (is >= AGAIN) {
                r.ok = r.ok && is - AGAIN < had.size();
                word = r.ok ? had[is - AGAIN] : Records::NIL;
            }
            else if (is == NIL) {
                word = Records::NIL;
            }
            else {
                std::vector<Records::Field> got;
                const auto* fields = type.fields;
                if (type.branches) {
                    const int64_t tag = get_int(r);
                    fields = type.branch(tag);
                    got.push_back({ee::Kind::number, flow::word_of_int(tag)});
                }
                else if (type.fact) {
                    const std::string relation = string_of(r);
                    fields = type.of(relation);
                    got.push_back({ee::Kind::symbol, symbols.intern(relation)});
                }
                r.ok = r.ok && fields;
                if (!r.ok) {
                    break;
                }
                open.push_back({fields, std::move(got), had.size(), kind});
                had.push_back(Records::NIL);
            }
        }
        else {
            switch (kind) {
                case ee::Kind::symbol: word = symbols.intern(r.text()); break;
                case ee::Kind::float_: word = flow::word_of_real(std::bit_cast<double>(r.fixed())); break;
                case ee::Kind::unsigned_: word = r.number(); break;
                default: word = flow::word_of_int(get_int(r));
            }
        }
        for (ee::Kind of = kind;;) {
            if (word) {
                if (open.empty()) {
                    row.push_back(*word);
                    break;
                }
                open.back().got.push_back({of, *word});
            }
            if (open.empty() || open.back().got.size() < open.back().fields->size()) {
                break;
            }
            word = had[open.back().number] = records.intern(open.back().got);
            of = open.back().kind;
            open.pop_back();
        }
    }
    return row;
}

// An entry: what it is, how long, and that.
void entry(PackWriter& w, uint8_t is, const PackWriter& of)
{
    w.byte(is);
    w.number(of.out.size());
    w.out.insert(w.out.end(), of.out.begin(), of.out.end());
}

std::span<const uint8_t> octets(std::string_view s) { return {reinterpret_cast<const uint8_t*>(s.data()), s.size()}; }

}

// ---- What another machine had

Expected<Machine::Former> Machine::of_former(const Machine& from, const std::function<bool(const std::string&)>& but)
{
    const ee::Program &was = from.user_, &is = user_;
    const auto same_attrs = [](const std::vector<ee::Attr>& a, const std::vector<ee::Attr>& b) {
        return std::ranges::equal(a, b, [](const ee::Attr& x, const ee::Attr& y) { return x.name == y.name && x.kind == y.kind && x.record == y.record && x.domain == y.domain; });
    };
    // What is in the columns' records too.
    const auto same_types = [&](const std::vector<ee::Attr>& attrs) {
        std::set<std::string> seen;
        std::vector<const std::vector<ee::Attr>*> todo{&attrs};
        while (!todo.empty()) {
            const auto& of = *todo.back();
            todo.pop_back();
            for (const auto& a: of) {
                if (a.record.empty() || a.record == ee::Program::FACT || !seen.insert(a.record).second) continue;
                const auto *x = was.adts.get(a.record), *y = is.adts.get(a.record);
                if ((x || y) && !(x && y && *x == *y)) return false;
                std::vector<std::string> names;
                if (x) for (const auto& b: *x) names.push_back("$" + b);
                else names.push_back(a.record);
                for (const auto& n: names) {
                    const auto *f = was.records.get(n), *g = is.records.get(n);
                    if ((f || g) && !(f && g && same_attrs(*f, *g))) return false;
                    if (f) todo.push_back(f);
                }
            }
        }
        return true;
    };
    // What texts have declared there stays declared, as it does when a text goes: one may rest on what another brought that is not there any more.
    if (from.program_texts_ && program_texts_) {
        ee::Program types, rels;
        for (const auto& [name, fields]: was.records.own()) if (!is.records.contains(name) && !ee::Program::is_fact_type(name)) types.records.emplace(name, fields);
        for (const auto& [name, branches]: was.adts.own()) if (!is.adts.contains(name)) types.adts.emplace(name, branches);
        for (const auto& [name, of]: was.types.own()) if (!is.types.contains(name)) types.types.emplace(name, of);
        for (const auto& [name, c]: was.components.own()) if (!is.components.contains(name)) types.components.emplace(name, c);
        LOGOS_TRY_VOID(declare(types));
        for (size_t i = was.rels.below(); i < was.rels.size(); i++) {
            const ee::RelDecl& d = was.rels[i];
            const std::string_view of = ee::is_dates(d.name) ? std::string_view(d.name).substr(ee::DATED.size()) : std::string_view(d.name);
            if (is_beside(d.name) || d.hidden || is.find_rel(of) >= 0 || !same_types(d.attrs)) continue;
            rels.add_rel(d);
        }
        LOGOS_TRY_VOID(declare(rels));
    }
    ee::Program facts;                          // of relations that both have: their rows may be in others as values
    for (const auto& [name, fields]: was.records) {
        if (!ee::Program::is_fact_type(name) || is.records.contains(name)) continue;
        std::string of = name.substr(ee::Program::FACT.size() + 1);
        if (of.starts_with('!')) of.erase(0, 1);
        const int a = was.find_rel(of), b = is.find_rel(of);
        if (a >= 0 && b >= 0 && same_attrs(was.rels[size_t(a)].attrs, is.rels[size_t(b)].attrs)) facts.records.emplace(name, ee::Program::fact_fields(is.rels[size_t(b)]));
    }
    if (!facts.records.empty()) { LOGOS_TRY_VOID(declare(facts)); }

    Former r;
    for (size_t i = 0; i < was.rels.size(); i++) {
        const ee::RelDecl& d = was.rels[i];
        const std::string name = d.name.starts_with("not ") ? d.name.substr(4) : d.name;     // what is known not to be so: rows of r
        if ((d.is != ee::RelKind::state && d.is != ee::RelKind::timer) || d.hidden || but(name)) continue;
        std::vector<std::vector<uint8_t>> rows;
        from.rows(i, [&](std::span<const Word> row) {
            PackWriter w;
            put_cells(w, was, from.program_.circuit().symbols(), from.program_.circuit().records(), d.attrs, row);
            rows.push_back(std::move(w.out));
        });
        std::ranges::sort(rows);
        const int at = is.find_rel(d.name);
        const bool fits = at >= 0 && is.rels[size_t(at)].is == d.is && same_attrs(d.attrs, is.rels[size_t(at)].attrs) && same_types(d.attrs);
        for (const auto& bytes: rows) {
            PackReader of(bytes);
            Row row;
            if (fits) row = get_cells(of, is, symbols(), records(), is.rels[size_t(at)].attrs);
            if (fits && of.ok) r.rows.emplace_back(size_t(at), std::move(row));
            else r.left[name]++;                 // or it has a fact of a relation that is not the same any more
        }
    }
    return r;
}

// ---- What is done

void MachineLog::declared(const ee::Program& p)
{
    PackWriter of;
    pack(of, p);
    pack_definitions(of, p);
    const size_t from = w_.out.size();
    entry(w_, DECLARE, of);
    for (Mark& m: marks_) {
        m.declared.emplace_back(from, w_.out.size());
    }
}

void MachineLog::rule(std::string_view packed, const std::string& file, int weight)
{
    PackWriter of;
    of.text(packed);
    of.text(file);
    entry(w_, weight > 0 ? RULE : NO_RULE, of);
}

void MachineLog::row(const ee::Program& p, flow::Symbols& symbols, const Records& records, size_t relation, std::span<const Word> row, int weight)
{
    PackWriter of;
    of.number(relation);
    put_cells(of, p, symbols, records, p.rels[relation].attrs, row);
    entry(w_, weight > 0 ? ROW : NO_ROW, of);
}

void MachineLog::step(int64_t time, uint64_t rows)
{
    PackWriter of;
    put_int(of, time);
    entry(w_, STEP, of);
    steps_++;
    rows_ += rows;
}

void MachineLog::back(uint64_t rows)
{
    entry(w_, BACK, {});
    past_ = past_ || steps_ == 0;
    steps_ -= steps_ > 0;
    rows_ += rows;
}

void MachineLog::take_back() { entry(w_, TAKE_BACK, {}); }

void MachineLog::suppose()
{
    marks_.push_back({w_.out.size(), {}, steps_});
    entry(w_, SUPPOSE, {});
}

void MachineLog::drop()
{
    const Mark m = std::move(marks_.back());
    marks_.pop_back();
    std::vector<uint8_t> declared;
    for (const auto& [from, to]: m.declared) {
        declared.insert(declared.end(), w_.out.begin() + ptrdiff_t(from), w_.out.begin() + ptrdiff_t(to));
    }
    for (Mark& outer: marks_) {
        std::erase_if(outer.declared, [&](const auto& d) { return d.first >= m.at; });
        size_t at = m.at;
        for (const auto& [from, to]: m.declared) {
            outer.declared.emplace_back(at, at + to - from);
            at += to - from;
        }
    }
    w_.out.resize(m.at);
    w_.out.insert(w_.out.end(), declared.begin(), declared.end());
    steps_ = m.steps;
}

void MachineLog::keep()
{
    marks_.pop_back();
    entry(w_, KEEP, {});
}

// What a load of many rules needed is not kept for the records of steps.
void MachineLog::slim() noexcept
{
    constexpr size_t LEAST = 4096;
    if (w_.out.empty() && w_.out.capacity() > LEAST) {
        decltype(w_.out)().swap(w_.out);
    }
}

void MachineLog::taken(size_t bytes)
{
    w_.out.erase(w_.out.begin(), w_.out.begin() + ptrdiff_t(bytes));
    slim();
    taken_ += bytes;
    for (Mark& m: marks_) {
        m.at -= bytes;
        for (auto& [from, to]: m.declared) {
            from -= bytes;
            to -= bytes;
        }
    }
}

void MachineLog::image_made(size_t bytes, std::set<uint64_t> rules) noexcept
{
    w_.out.clear();
    slim();
    steps_ = rows_ = 0;
    taken_ = bytes;
    past_ = false;
    rules_ = std::move(rules);
}

// ---- Once more

namespace {

struct Did {
    uint8_t is;
    std::span<const uint8_t> of;
};

// The next entry; nothing at the end, or if there is none.
std::optional<Did> next(PackReader& r)
{
    if (!r.more()) {
        return std::nullopt;
    }
    const uint8_t is = r.byte();
    const auto of = octets(r.text());
    return r.ok ? std::optional(Did{is, of}) : std::nullopt;
}

}

size_t MachineLog::history_for(std::span<const uint8_t> bytes)
{
    // Of each step there still is, how many there were at most since it was made.
    std::vector<size_t> most;
    size_t need = 0;
    PackReader r(bytes);
    while (const auto e = next(r)) {
        if (e->is == STEP) {
            most.push_back(most.size() + 1);
        }
        else if (e->is == BACK && !most.empty()) {
            const size_t was = most.back();
            most.pop_back();
            need = std::max(need, was - most.size());
            if (!most.empty()) {
                most.back() = std::max(most.back(), was);
            }
        }
    }
    return need;
}

Expected<void> MachineLog::replay(Machine& m, std::span<const uint8_t> bytes)
{
    m.set_history(history_for(bytes));
    PackReader r(bytes);
    const auto broken = [] { return make_error(ErrorCode::CORRUPT_DATA, "the record of what was done to the machine cannot be read"); };
    while (const auto e = next(r)) {
        PackReader of(e->of);
        switch (e->is) {
            case DECLARE: {
                auto p = unpack_program(of);
                unpack_definitions(of, p);
                if (!of.ok) {
                    return broken();
                }
                LOGOS_TRY_VOID(m.declare(p));
                break;
            }
            case RULE:
            case NO_RULE: {
                const auto packed = of.text();
                const std::string file(of.text());
                if (!of.ok) {
                    return broken();
                }
                if (e->is == RULE) {
                    LOGOS_TRY(const auto notes, m.add(ee::unpack(packed), file));
                    (void)notes;
                }
                else {
                    LOGOS_TRY_VOID(m.remove(ee::unpack(packed), file));
                }
                break;
            }
            case ROW:
            case NO_ROW: {
                const uint64_t relation = of.number();
                if (!of.ok || relation >= m.declared().rels.size()) {
                    return broken();
                }
                const auto row = get_cells(of, m.declared(), m.symbols(), m.records(), m.declared().rels[relation].attrs);
                if (!of.ok) {
                    return broken();
                }
                LOGOS_TRY_VOID(m.change(relation, row, e->is == ROW ? 1 : -1));
                break;
            }
            case STEP: {
                const int64_t time = get_int(of);
                if (!of.ok) {
                    return broken();
                }
                LOGOS_TRY_VOID(m.step(time));
                break;
            }
            case BACK: {
                LOGOS_TRY_VOID(m.back());
                break;
            }
            case TAKE_BACK: {
                LOGOS_TRY_VOID(m.take_back());
                break;
            }
            case SUPPOSE: {
                LOGOS_TRY_VOID(m.suppose());
                break;
            }
            case KEEP: {
                LOGOS_TRY_VOID(m.keep());
                break;
            }
            default: return broken();
        }
    }
    return r.ok ? Expected<void>{} : broken();
}

}
