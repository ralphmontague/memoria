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

// What a service says of itself, told: against the calls in a text, as rows, as a document
// (docs/reeve-services-design.md, "SV2 in detail").

#include "reeve.hpp"
#include "services.hpp"

#include <memoria/sql/errors.hpp>
#include <memoria/sql/json.hpp>
#include <memoria/sql/numeric.hpp>

#include <algorithm>
#include <format>
#include <optional>
#include <ranges>
#include <set>

namespace memoria::sql::reeve {

namespace {

using service::Description;
using service::Presence;
using WireField = service::Field;
using WireSchema = service::Schema;
using WireType = service::Type;

// ---- A call's document as it is written

// What is known of a value before the run; none: nothing.
std::optional<std::string_view> written(const Expr& e) noexcept
{
    switch (e.k) {
        case EK::null_: return "null";
        case EK::bool_: return "a boolean";
        case EK::int_: case EK::num: return "a number";
        case EK::neg: return e.a && (e.a->k == EK::int_ || e.a->k == EK::num) ? std::optional<std::string_view>("a number") : std::nullopt;
        case EK::str: return "a text";
        case EK::doc: return "a document";
        case EK::array: case EK::comp: return "an array";
        case EK::fn: return "a function";
        default: return std::nullopt;
    }
}
std::optional<Numeric> number(const Expr& e, TextPool& pool)
{
    const Expr& x = e.k == EK::neg ? *e.a : e;
    const std::string sign = e.k == EK::neg ? "-" : "";
    auto n = Numeric::parse(sign + (x.k == EK::int_ ? std::to_string(x.i) : x.text), pool);
    return n ? std::optional(*n) : std::nullopt;
}

class CallCheck {
public:
    CallCheck(const Description& d, std::string who): d_(d), who_(std::move(who)) {}
    std::vector<Diag> found;

    void value(const WireType& t, const Expr& e, const std::string& path, bool may_be_left = false)
    {
        const auto is = written(e);
        if (!is) return;
        if (t.kind == WireType::any) {
            if (e.k == EK::fn) wrong(t, e, path);
            return;
        }
        if (t.kind == WireType::option) {
            if (e.k != EK::null_) value(t.args[0], e, path);
            return;
        }
        if (e.k == EK::null_) return wrong(t, e, path, may_be_left ? "a field that is left out has its default" : "");
        switch (t.kind) {
            case WireType::boolean: if (e.k != EK::bool_) wrong(t, e, path); return;
            case WireType::real: if (*is != "a number") wrong(t, e, path); return;
            case WireType::integer: {
                if (*is != "a number") return wrong(t, e, path);
                TextPool pool;
                const auto n = number(e, pool);
                if (!n) return;
                const auto i = n->integral();
                if (!i) return wrong(t, e, path, "`x as int` rounds it");
                const i128 most = t.sign ? (i128(1) << (t.bits - 1)) - 1 : (i128(1) << t.bits) - 1, least = t.sign ? -most - 1 : 0;
                if (*i < least || *i > most) put(e.pos, std::format("{}: {} is out of the range of {}", at(path), n->text(), d_.shown(t)));
                return;
            }
            case WireType::text:       // a number with a point is a `numeric`, and goes as its text
                if (e.k != EK::str && e.k != EK::num && !(e.k == EK::neg && e.a->k == EK::num)) wrong(t, e, path, *is == "a number" || e.k == EK::bool_ ? "\"${x}\" is the text of a value" : "");
                return;
            case WireType::seq:
                if (*is != "an array") return wrong(t, e, path);
                for (size_t i = 0; e.k == EK::array && i < e.items.size(); i++) {
                    if (e.items[i].key.empty()) value(t.args[0], *e.items[i].value, std::format("{}[{}]", path, i));
                }
                return;
            case WireType::dict:
                if (e.k != EK::doc) return wrong(t, e, path);
                for (const auto& i: e.items) if (!i.key.empty()) value(t.args[0], *i.value, field(path, i.key));
                return;
            case WireType::schema:
                if (e.k != EK::doc) return wrong(t, e, path);
                return document(d_.schemas[size_t(t.of)], e, path);
            case WireType::sum: return variant(t, e, path);
            default: wrong(t, e, path);
        }
    }
    // `beside`: the streams that it takes with it.
    void document(const WireSchema& s, const Expr& e, const std::string& path, std::span<const service::Channel> beside = {})
    {
        bool open = false;
        for (const auto& i: e.items) {
            open |= i.key.empty();
            if (i.key.empty()) continue;
            if (const auto* f = s.field(i.key)) value(f->type, *i.value, field(path, i.key), f->presence == Presence::by_default);
            else if (const auto c = std::ranges::find(beside, i.key, &service::Channel::name); c != beside.end()) stream(*c, *i.value);
            else put(i.pos, std::format("{}: there is no such field", at(field(path, i.key))), near(i.key, s, beside));
        }
        if (open) return;
        for (const auto& c: beside) {
            if (std::ranges::none_of(e.items, [&](const auto& i) { return i.key == c.name; })) {
                put(e.pos, std::format("{}: missing, a stream of {} expected", at(c.name), d_.shown(c.type)), "an empty array, `@[]`, is an empty stream");
            }
        }
        for (const auto& f: s.fields) {
            if (f.needed() && std::ranges::none_of(e.items, [&](const auto& i) { return i.key == f.name; })) {
                put(e.pos, std::format("{}: missing, {} expected", at(field(path, f.name)), d_.shown(f.type)));
            }
        }
    }
    void put(Pos p, std::string what, std::string hint = {}) { found.push_back({p, std::move(what), std::move(hint)}); }

private:
    const Description& d_;
    const std::string who_;

    std::string at(const std::string& path) const { return path.empty() ? who_ : who_ + ": " + path; }
    static std::string field(const std::string& path, std::string_view name) { return path.empty() ? std::string(name) : path + "." + std::string(name); }
    void wrong(const WireType& t, const Expr& e, const std::string& path, std::string hint = {})
    {
        put(e.pos, std::format("{}: {}, {} expected", at(path), *written(e), d_.shown(t)), std::move(hint));
    }
    void stream(const service::Channel& c, const Expr& e)
    {
        const auto is = written(e);
        if (!is) return;
        if (*is != "an array") return put(e.pos, std::format("{}: {}, a stream of {} expected", at(c.name), *is, d_.shown(c.type)), "it is an array or a query");
        for (size_t i = 0; e.k == EK::array && i < e.items.size(); i++) {
            if (e.items[i].key.empty()) value(c.type, *e.items[i].value, std::format("{}[{}]", c.name, i));
        }
    }
    static std::string near(const std::string& name, const WireSchema& s, std::span<const service::Channel> beside)
    {
        std::vector<std::string> all;
        for (const auto& f: s.fields) all.push_back(f.name);
        for (const auto& c: beside) all.push_back(c.name);
        std::string list;
        for (const auto& n: all) list += (list.empty() ? "`" : ", `") + n + "`";
        const auto n = nearest(name, all);
        return !n.empty() ? std::format("is `{}` meant?", n) : list.empty() ? std::string("it has no fields") : "its fields: " + list;
    }
    void variant(const WireType& t, const Expr& e, const std::string& path)
    {
        const auto& s = d_.sums[size_t(t.of)];
        std::string list;
        std::vector<std::string> all;
        for (const auto& v: s.variants) {
            all.push_back(v.name);
            list += (list.empty() ? "`" : ", `") + v.name + "`";
        }
        if (e.k == EK::doc && std::ranges::any_of(e.items, [](const auto& i) { return i.key.empty(); })) return;
        if (e.k != EK::doc || e.items.size() != 1) return wrong(t, e, path, std::format("a `{}` is a document with one field, its variant: {}", s.name, list));
        const auto& i = e.items[0];
        const auto v = std::ranges::find(s.variants, i.key, &service::Variant::name);
        if (v == s.variants.end()) {
            const auto n = nearest(i.key, all);
            return put(i.pos, std::format("{}: `{}` has no variant `{}`", at(path), s.name, i.key), n.empty() ? "its variants: " + list : std::format("is `{}` meant?", n));
        }
        const auto is = written(*i.value);
        if (!is || i.value->k == EK::null_) return;
        const std::string here = field(path, i.key);
        if (i.value->k != EK::doc) return put(i.value->pos, std::format("{}: {}, a document expected", at(here), *is));
        document(d_.schemas[size_t(v->schema)], *i.value, here);
    }
};

// The interfaces of the objects that `i` gives, and of those that these give.
std::vector<const service::Interface*> objects_of(const Description& d, const service::Interface& i)
{
    std::vector<const service::Interface*> all{&i};
    std::vector<bool> seen(d.schemas.size());
    const auto look = [&](this const auto& self, const WireType& t) -> void {
        const auto in = [&](int schema) {
            if (seen[size_t(schema)]) return;
            seen[size_t(schema)] = true;
            for (const auto& f: d.schemas[size_t(schema)].fields) self(f.type);
        };
        if (t.kind == WireType::ref) {
            if (const auto* x = d.interface(t.name); x && std::ranges::find(all, x) == all.end()) all.push_back(x);
        }
        else if (t.kind == WireType::schema) in(t.of);
        else if (t.kind == WireType::sum) for (const auto& v: d.sums[size_t(t.of)].variants) in(v.schema);
        for (const auto& x: t.args) self(x);
    };
    for (size_t k = 0; k < all.size(); k++) {
        for (const auto& m: all[k]->methods) {
            look(m.result);
            for (const auto& c: m.outputs) look(c.type);
        }
    }
    all.erase(all.begin());
    return all;
}

// ---- As rows

struct Rows {
    const Description& d;
    const std::string& service;
    std::vector<std::vector<SessionCell>>& out;
    std::set<int> inside{};               // the schemas that the path goes through
    size_t most{};                        // documents in documents are shown up to so many rows

    void row(const std::string& method, const std::string& path, const std::string& type, bool required, const char* direction)
    {
        out.push_back({service, method, path.empty() ? SessionCell{} : SessionCell{path}, type, required, std::string(direction)});
    }
    void fields(const std::string& method, const WireSchema& s, const std::string& path, const char* direction)
    {
        for (const auto& f: s.fields) {
            const std::string here = path.empty() ? f.name : path + "." + f.name;
            row(method, here, d.shown(f.type), f.needed(), direction);
            within(method, f.type, here, direction);
        }
    }
    void within(const std::string& method, const WireType& t, const std::string& path, const char* direction)
    {
        if (out.size() >= most) return;
        switch (t.kind) {
            case WireType::option: return within(method, t.args[0], path, direction);
            case WireType::seq: return within(method, t.args[0], path + "[]", direction);
            case WireType::dict: return within(method, t.args[0], path + ".*", direction);
            case WireType::schema:
                if (!inside.insert(t.of).second) return;
                fields(method, d.schemas[size_t(t.of)], path, direction);
                inside.erase(t.of);
                return;
            case WireType::sum:
                for (const auto& v: d.sums[size_t(t.of)].variants) {
                    const std::string here = path.empty() ? v.name : path + "." + v.name;
                    row(method, here, d.schemas[size_t(v.schema)].name, false, direction);
                    within(method, WireType{.kind = WireType::schema, .of = v.schema}, here, direction);
                }
                return;
            default: return;
        }
    }
    void method(const service::Method& m, const std::string& of)
    {
        const std::string name = of + m.name;
        most = out.size() + 1000;         // schemas that name one another many times over have more ways through them than can be shown
        fields(name, m.command, "", "in");
        for (const auto& [all, direction]: {std::pair{&m.inputs, "stream in"}, {&m.outputs, "stream out"}}) {
            for (const auto& c: *all) {
                row(name, c.name, d.shown(c.type), true, direction);
                within(name, c.type, c.name, direction);
            }
        }
        const bool refuses = m.result.kind == WireType::result;
        const auto& r = refuses ? m.result.args[0] : m.result;
        row(name, "", d.shown(r), r.kind != WireType::option, "out");
        within(name, r, "", "out");
        if (!refuses) return;
        row(name, "", d.shown(m.result.args[1]), false, "error");
        within(name, m.result.args[1], "", "error");
    }
};

// ---- As a document

struct Json {
    const Description& d;
    std::string out{};

    void text(std::string_view s) { json_escape(out, s); }
    void name(std::string_view s)
    {
        text(s);
        out += ": ";
    }
    void fields(const WireSchema& s)
    {
        out += "{";
        bool first = true;
        for (const auto& f: s.fields) {
            if (!std::exchange(first, false)) out += ", ";
            name(f.name);
            std::string t = d.shown(f.type);
            if (const auto* b = std::get_if<bool>(&f.value)) t += *b ? " = true" : " = false";
            else if (const auto* i = std::get_if<int64_t>(&f.value)) t += std::format(" = {}", *i);
            else if (const auto* x = std::get_if<double>(&f.value)) t += std::format(" = {}", *x);
            else if (const auto* q = std::get_if<std::string>(&f.value)) {
                t += " = ";
                json_escape(t, *q);
            }
            text(t);
        }
        out += "}";
    }
    void channels(std::string_view label, const std::vector<service::Channel>& all)
    {
        if (all.empty()) return;
        out += ", ";
        name(label);
        out += "{";
        for (size_t i = 0; i < all.size(); i++) {
            if (i) out += ", ";
            name(all[i].name);
            text(d.shown(all[i].type));
        }
        out += "}";
    }
    void interface(const service::Interface& i)
    {
        out += "{";
        for (size_t k = 0; k < i.methods.size(); k++) {
            const auto& m = i.methods[k];
            const bool refuses = m.result.kind == WireType::result;
            if (k) out += ", ";
            name(m.name);
            out += "{\"takes\": ";
            fields(m.command);
            channels("streams_in", m.inputs);
            channels("streams_out", m.outputs);
            out += ", \"gives\": ";
            text(d.shown(refuses ? m.result.args[0] : m.result));
            if (refuses) {
                out += ", \"error\": ";
                text(d.shown(m.result.args[1]));
            }
            out += "}";
        }
        out += "}";
    }
};

}

namespace {

// The interface whose method a call in a text is; null: that is not known.
const service::Interface* interface_of(const ForeignServer& s, const Reference& call)
{
    const auto* i = s.interface();
    for (const auto& name: call.by) {
        const auto* m = i ? i->method(name) : nullptr;
        if (!m || !m->outputs.empty()) return nullptr;
        const WireType* t = &m->result;
        while (t->kind == WireType::result || t->kind == WireType::option) t = &t->args[0];
        i = t->kind == WireType::ref ? s.described->read->interface(t->name) : nullptr;
    }
    return i;
}

}

std::optional<std::string> called_of(const ForeignServer& s, const Reference& call)
{
    if (call.by.empty()) return s.name;
    const auto* i = interface_of(s, call);
    return i ? std::optional(shown_object(s.name, i->name)) : std::nullopt;
}

std::vector<Diag> call_problems(const ForeignServer& s, const Reference& call)
{
    const auto* i = interface_of(s, call);
    if (!i) return {};
    const std::string of = *called_of(s, call), who = of + "." + call.name;
    CallCheck c(*s.described->read, who);
    const auto m = method_of(call.by.empty() ? std::format("the service `{}`", of) : std::format("a `{}`", of), *i, call.name);
    if (!m) c.put(call.pos, sql_message(m.error()), sql_hint(m.error()));
    else if (call.args > 1) c.put(call.pos, std::format("`{}` takes one document, {} arguments given", who, call.args), std::format("`{}(@{{name: value}})`", who));
    else {
        const Expr none{};
        const Expr* a = call.argument;
        const bool nothing = !a || a->k == EK::null_;
        if (nothing || a->k == EK::doc) {
            const size_t before = c.found.size();
            c.document((*m)->command, nothing ? none : *a, "", (*m)->inputs);
            if (nothing) for (size_t k = before; k < c.found.size(); k++) c.found[k].pos = call.pos;
        }
        else if (const auto is = written(*a)) c.put(a->pos, std::format("{}: {}, a document expected", who, *is));
        if (const size_t n = (*m)->outputs.size(); n > 1) c.put(call.pos, std::format("`{}` sends {} streams at once, and a program reads one", who, n));
        else if (n && call.alone) c.put(call.pos, std::format("`{}` gives a stream, and nobody reads it here", who), std::format("`for x in {}(..) {{ .. }}` goes through it, `rows({}(..))` takes it whole", who, who));
    }
    return std::move(c.found);
}

Expected<void> check_service_calls(const Definition& d, std::string_view text, const Session& session, const SessionCatalog& cat)
{
    std::vector<Diag> all;
    std::string service;
    for (const auto& x: d.module->references) {
        if (x.kind != "service") continue;
        const auto s = cat.server(x.module);
        if (!s || !session.may_use(*s)) continue;
        for (auto& p: call_problems(*s, x)) all.push_back(std::move(p));
        if (service.empty() && !all.empty()) service = s->name;
    }
    if (all.empty()) return {};
    std::ranges::stable_sort(all, {}, &Diag::pos);
    const Error e = told(text, all).error();
    const std::string detail(sql_detail(e));
    auto r = sql_error_detail_hint(sqlstate(e), sql_message(e), std::format("{}{}This is by what the service said when it was asked last. `SELECT reeve_service('{}', true)` asks again.", detail, detail.empty() ? "" : "\n", service), sql_hint(e));
    return Unexpected(with_position(std::move(r.error()), all[0].pos));
}

std::vector<std::vector<SessionCell>> method_rows(const SessionCatalog& cat, const Session& session)
{
    std::vector<std::vector<SessionCell>> r;
    for (const auto& s: cat.servers()) {
        const auto* i = s->interface();
        if (!i || !session.may_use(*s)) continue;
        Rows rows{*s->described->read, s->name, r};
        for (const auto& m: i->methods) rows.method(m, "");
        // Those of the objects that it gives: "Snapshot.users".
        for (const auto* x: objects_of(*s->described->read, *i)) {
            for (const auto& m: x->methods) rows.method(m, x->name.substr(x->name.rfind('.') + 1) + ".");
        }
    }
    return r;
}

namespace {

// `beside`: a module's actors, a service's objects, called `others`.
std::string described(std::string_view what, std::string_view name, const ServiceDescription& by, const service::Interface& i, std::string_view others,
                      const std::vector<const service::Interface*>& beside)
{
    const auto& d = *by.read;
    Json j{d};
    j.out = std::format("{{\"{}\": ", what);
    j.text(name);
    j.out += ", \"interface\": ";
    j.text(i.name);
    std::string digest;
    for (const uint8_t b: by.digest) digest += std::format("{:02x}", b);
    j.out += ", \"digest\": \"" + digest + "\", \"methods\": ";
    j.interface(i);
    if (!beside.empty() || others == "actors") {
        j.out += std::format(", \"{}\": {{", others);
        bool first = true;
        for (const auto* x: beside) {
            if (!std::exchange(first, false)) j.out += ", ";
            j.name(x->name);
            j.interface(*x);
        }
        j.out += "}";
    }
    j.out += ", \"schemas\": {";
    for (size_t i = 0; i < d.schemas.size(); i++) {
        if (i) j.out += ", ";
        j.name(d.schemas[i].name);
        j.fields(d.schemas[i]);
    }
    j.out += "}, \"enums\": {";
    for (size_t i = 0; i < d.sums.size(); i++) {
        if (i) j.out += ", ";
        j.name(d.sums[i].name);
        j.out += "{";
        for (size_t k = 0; k < d.sums[i].variants.size(); k++) {
            const auto& v = d.sums[i].variants[k];
            if (k) j.out += ", ";
            j.name(v.name);
            j.text(d.schemas[size_t(v.schema)].name);
        }
        j.out += "}";
    }
    j.out += "}}";
    return std::move(j.out);
}

}

std::string description_json(const ForeignServer& s) { return described("service", s.name, *s.described, *s.interface(), "objects", objects_of(*s.described->read, *s.interface())); }
std::string description_json(std::string_view module, const ServiceDescription& d)
{
    std::vector<const service::Interface*> actors;
    for (const auto& i: d.read->interfaces | std::views::drop(1)) actors.push_back(&i);
    return described("module", module, d, d.read->interfaces.at(0), "actors", actors);
}

}
