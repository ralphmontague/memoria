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

// Reeve's types at run time (docs/reeve-design.md, 5): what a call takes, `as`, schemas.

#include "vm_impl.hpp"

#include "wire.hpp"

#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <optional>
#include <span>

namespace memoria::sql::reeve {

namespace {

struct Known { std::string_view name; TypeId id; };
constexpr Known Scalars[] = {{"bool", TypeId::boolean}, {"int", TypeId::int4}, {"bigint", TypeId::int8}, {"float", TypeId::float8}, {"numeric", TypeId::numeric},
                             {"text", TypeId::text}, {"bytes", TypeId::bytea}, {"uuid", TypeId::uuid}, {"date", TypeId::date}, {"time", TypeId::time},
                             {"timestamp", TypeId::timestamp}, {"timestamptz", TypeId::timestamptz}, {"interval", TypeId::interval}};

std::string at(const Path& path) { return path.empty() ? std::string() : path.text() + ": "; }
const Path Top;

Unexpected too_deep() { return fail("54001", "a document is nested too deeply"); }

}

std::optional<SqlType> scalar_type(std::string_view name) noexcept
{
    for (const auto& k: Scalars) if (k.name == name) return SqlType{k.id};
    return std::nullopt;
}

Expected<std::pair<const Program*, const Schema*>> Run::schema_of(const Program& p, std::string_view name)
{
    if (const int k = p.schema(name); k >= 0) return std::pair{&p, &p.module->schemas[size_t(k)]};
    if (const size_t dot = name.find('.'); dot != std::string_view::npos) {
        for (const auto& u: p.module->uses) {
            if (u.as != name.substr(0, dot) || u.service) continue;
            LOGOS_TRY(auto q, module_named(ctx_, u.name));
            const Program& o = hold(std::move(q));
            const int k = o.schema(name.substr(dot + 1));
            if (k < 0) break;
            const Schema& s = o.module->schemas[size_t(k)];
            if (!s.pub) return fail("42501", std::format("the schema `{}` is closed in the module `{}`", s.name, u.name), "`pub` before it opens it");
            return std::pair{&o, &s};
        }
    }
    return fail("42704", std::format("there is no type `{}`", name));
}

Expected<SqlType> Run::column_type(const Program& p, const Type& t)
{
    if (t.elem) {
        LOGOS_TRY(auto e, column_type(p, *t.elem));
        return e.id == TypeId::jsonb || e.id == TypeId::array ? SqlType{TypeId::jsonb} : SqlType::array_of(e);
    }
    if (auto s = scalar_type(t.name)) return *s;
    return SqlType{TypeId::jsonb};
}

// The columns of a schema's documents as a relation (an open one's: those that are named).
Expected<ShapeP> Run::shape_of(const Program& p, const Schema& s)
{
    if (auto it = shapes_.find(&s); it != shapes_.end()) return it->second;
    auto r = std::make_shared<Shape>();
    for (const auto& f: s.fields) {
        r->names.push_back(f.name);
        LOGOS_TRY(auto t, column_type(p, f.type));
        r->types.push_back(t);
    }
    shapes_.emplace(&s, r);
    return ShapeP(std::move(r));
}

Expected<Val> Run::as_scalar(Val v, SqlType t, How how, const Path& path, const std::string& name)
{
    auto wrong = [&](std::string_view hint = {}) {
        std::string shown;
        if (v.type() <= VT::scalar) {
            if (auto s = show(v); s && s->size() <= 40) shown = v.is(VT::text) ? std::format(" (\"{}\")", *s) : std::format(" ({})", *s);
        }
        return fail("42804", std::format("{}{}{}, {} expected", at(path), kind_of(v), shown, name), hint);
    };
    if (v.type() > VT::scalar && !v.is(VT::actor)) {
        if (v.is(VT::relation)) return wrong("a query's one value is `value(q)`");
        return wrong();
    }
    const TypeId have = v.is(VT::boolean) ? TypeId::boolean : v.is(VT::integer) ? v.int_type() : v.is(VT::real) ? TypeId::float8 : v.is(VT::scalar) ? v.as<ScalarO>().type.id : TypeId::text;
    if (have == t.id) return v;
    if (t.id == TypeId::text && v.is(VT::actor)) return Val::of_text(v.as<ActorO>().id);
    const bool to_int = t.id == TypeId::int4 || t.id == TypeId::int8;
    if (to_int && v.is(VT::integer)) {
        if (t.id == TypeId::int4 && (v.i() > INT32_MAX || v.i() < INT32_MIN)) return fail("22003", std::format("{}{} is out of the range of int", at(path), v.i()), "`bigint` holds it");
        return Val::of_int(v.i(), t.id);
    }
    const bool number = v.is(VT::integer) || v.is(VT::real) || have == TypeId::numeric;
    if (number && (to_int || t.id == TypeId::float8 || t.id == TypeId::numeric)) {
        TextPool pool;
        LOGOS_TRY(auto x, to_sql(v, pool));
        LOGOS_TRY(auto y, cast(x.v, t, pool));
        LOGOS_TRY(auto r, from_sql(y, t));
        if (how != How::cast && to_int) {   // 2.0 is an int, 2.7 is none
            LOGOS_TRY(const bool same, equal(v, r));
            if (!same) return wrong("`x as int` rounds it");
        }
        return r;
    }
    const bool from_text = v.is(VT::text) && how != How::call && (how == How::cast || (t.id != TypeId::boolean && !to_int && t.id != TypeId::float8 && t.id != TypeId::numeric));
    const bool times = (have == TypeId::date || have == TypeId::timestamp || have == TypeId::timestamptz) && (t.id == TypeId::timestamptz || t.id == TypeId::timestamp);
    if (!from_text && !(how == How::cast) && !times) return wrong(v.is(VT::text) && how == How::call && t.id != TypeId::boolean ? std::format("`{} as {}` reads the text", path.empty() || path.text() == "the result" ? "x" : path.text(), name) : "");
    if (t.id == TypeId::text) {
        LOGOS_TRY(auto s, show(v));
        return Val::of_text(std::move(s));
    }
    auto r = scalar_sql(std::format("select cast($1 as {})", sql_type_name(t)), {&v, 1});
    if (!r && has_sqlstate(r.error())) return fail(sqlstate(r.error()), at(path) + sql_message(r.error()));
    return r;
}

Expected<void> Run::make(size_t values)
{
    constexpr size_t Most = size_t(1) << 30;
    made_ += 96 + values * sizeof(Val);
    if (made_ > Most) return fail("54000", std::format("a value of a type takes more than {} MiB", Most >> 20), "a part that stands in many places in it becomes one of its own in each");
    return poll();
}

Deep<Expected<Val>> Run::as_schema(HeapStack& stack, const Program& p, const Val& v, const Schema& s, const Path& path)
{
    if (!v.is(VT::doc) && !v.is(VT::draft)) {
        co_return fail("42804", std::format("{}{}, {} expected", at(path), kind_of(v), s.name), v.is(VT::relation) ? "`row(q)` is a query's one row, `rows(q) as [T]` all of them" : "");
    }
    const auto& d = v.as<DocO>();
    co_await make(s.fields.size());
    auto shape = co_await shape_of(p, s);
    auto* o = new DocO;
    Val r = Val::of(VT::doc, o);
    o->v.reserve(s.fields.size());
    size_t seen = 0;
    for (size_t i = 0; i < s.fields.size(); i++) {
        const auto& f = s.fields[i];
        const int k = i < d.shape->names.size() && d.shape->names[i] == f.name ? int(i) : d.shape->find(f.name);
        const Path here = field_path(path, f.name);
        if (k < 0) {
            if (f.type.opt) {
                o->v.emplace_back();
                continue;
            }
            const auto near = nearest(f.name, d.shape->names);
            co_return fail("42703", std::format("{}: missing, {} expected", here.text(), type_text(f.type)), near.empty() ? std::format("`{}?` in the schema `{}` allows that", type_text(f.type), s.name) : std::format("the document has `{}`", near));
        }
        seen++;
        const Val& x = d.v[size_t(k)];
        if (auto one = as_one(p, x, f.type, How::inside, here)) o->v.push_back(co_await std::move(*one));
        else o->v.push_back(co_await co_await as_parts(stack, p, x, f.type, How::inside, here));
    }
    o->shape = std::move(shape);
    if (seen == d.v.size()) co_return r;
    std::shared_ptr<Shape> more;
    for (size_t k = 0; k < d.v.size(); k++) {
        const auto& n = d.shape->names[k];
        if (std::ranges::any_of(s.fields, [&](const auto& f) { return f.name == n; })) continue;
        if (!s.open) {
            std::vector<std::string> all;
            for (const auto& f: s.fields) all.push_back(f.name);
            const auto near = nearest(n, all);
            co_return fail("42703", std::format("{}the schema `{}` has no field `{}`", at(path), s.name, n), near.empty() ? "`..` at its end allows other fields" : std::format("is `{}` meant? `..` at its end allows other fields", near));
        }
        if (!more) more = std::make_shared<Shape>(Shape{o->shape->names, {}});
        more->names.push_back(n);
        o->v.push_back(d.v[k]);
    }
    if (more) o->shape = std::move(more);
    co_return r;
}

// A value that is taken as a whole. None: it has parts, each with a type.
std::optional<Expected<Val>> Run::as_one(const Program& p, const Val& v, const Type& t, How how, const Path& path)
{
    if (!t.given() || t.name == "any") return v;
    if (v.null()) {
        if (t.opt) return v;
        return fail("22004", std::format("{}null, {} expected", at(path), type_text(t)), std::format("`{}?` takes a null", type_text(t)));
    }
    if (t.elem) {
        if (!v.is(VT::array)) return fail("42804", std::format("{}{}, {} expected", at(path), kind_of(v), type_text(t)), v.is(VT::relation) ? "`rows(q)` makes an array of a query" : v.is(VT::stream) ? StreamHint : v.is(VT::object) ? ObjectHint : "");
        if (!t.elem->given() || t.elem->name == "any") return v;
        return std::nullopt;
    }
    if (auto s = scalar_type(t.name)) return as_scalar(v, *s, how, path, t.name);
    if (t.name == "relation") {
        if (v.is(VT::relation) || v.is(VT::array)) return v;
        return fail("42804", std::format("{}{}, a relation expected", at(path), kind_of(v)), v.is(VT::ruleset) ? "take one of its relations: `routes(q).reach`" : v.is(VT::text) ? "`table(name)` is the table of a name" : "");
    }
    if (t.name == "fn") {
        if (v.is(VT::fn)) return v;
        return fail("42804", std::format("{}{}, a function expected", at(path), kind_of(v)));
    }
    if (t.name == "actor") {
        if (v.is(VT::actor)) return v;
        if (v.is(VT::scalar) && v.as<ScalarO>().type.id == TypeId::uuid) {   // as a table keeps it
            LOGOS_TRY(auto id, show(v));
            return actor_value(std::move(id));
        }
        return fail("42804", std::format("{}{}, an actor expected", at(path), kind_of(v)));
    }
    return std::nullopt;
}

Deep<Expected<Val>> Run::as_parts(HeapStack& stack, const Program& p, const Val& v, const Type& t, How how, const Path& path)
{
    if (!t.elem) {
        const auto s = co_await schema_of(p, t.name);
        co_return co_await as_schema(stack, *s.first, v, *s.second, path);
    }
    const auto& a = v.as<ArrayO>();
    const Type& e = *t.elem;
    ShapeP rows;
    if (!e.elem && !scalar_type(e.name)) {
        const auto s = co_await schema_of(p, e.name);
        rows = co_await shape_of(*s.first, *s.second);
    }
    co_await make(a.v.size());
    auto* o = new ArrayO;
    Val r = Val::of(VT::array, o);
    o->rows = std::move(rows);
    if (!e.elem) o->elem = scalar_type(e.name).value_or(SqlType{});
    o->v.reserve(a.v.size());
    if (how == How::cast) how = How::inside;
    for (size_t i = 0; i < a.v.size(); i++) {
        const Path here = item_path(path, i);
        if (auto one = as_one(p, a.v[i], e, how, here)) o->v.push_back(co_await std::move(*one));
        else o->v.push_back(co_await co_await as_parts(stack, p, a.v[i], e, how, here));
    }
    co_return r;
}

Expected<Val> Run::as_type(const Program& p, const Val& v, const Type& t, How how, std::string_view what)
{
    const Path named = field_path(Top, what);
    const Path& path = what.empty() ? Top : named;
    if (auto one = as_one(p, v, t, how, path)) return std::move(*one);
    alignas(HeapStack::Align) std::byte first [[indeterminate]][2048];
    HeapStack stack{std::span<std::byte>(first)};
    made_ = 0;
    auto r = as_parts(stack, p, v, t, how, path).run();
    if (!r) return too_deep();
    return std::move(*r);
}

// ---- A service's (served.cpp)

bool sent_as_text(TypeId t) noexcept
{
    switch (t) {
        case TypeId::numeric: case TypeId::date: case TypeId::time: case TypeId::timestamp: case TypeId::timestamptz: case TypeId::interval: case TypeId::uuid: return true;
        default: return false;
    }
}
bool sent_as_schema(const std::string& module, const Schema& s) noexcept
{
    return !s.open && s.fields.size() <= 52 && module + "." + s.name != ErrorSchema;      // a tiny map has 52 keys
}

// True: it has parts, with types of theirs.
Expected<bool> Run::one_of_text(const Program& p, Val& v, const Type& t, const Path& path)
{
    if (v.null()) return false;
    if (t.elem) return v.is(VT::array);
    if (const auto s = scalar_type(t.name)) {
        if (!v.is(VT::text) || !sent_as_text(s->id)) return false;
        LOGOS_TRY(v, as_scalar(std::move(v), *s, How::cast, path, t.name));
        return false;
    }
    if (!v.is(VT::doc) || !t.given() || t.name == "any" || t.name == "actor" || t.name == "relation" || t.name == "fn") return false;
    LOGOS_TRY(const auto s, schema_of(p, t.name));
    return sent_as_schema(s.first->module->name, *s.second);
}

// In its place: nobody else has it yet.
Deep<Expected<void>> Run::parts_of_text(HeapStack& stack, const Program& p, Val& v, const Type& t, const Path& path)
{
    if (t.elem) {
        auto& all = v.as<ArrayO>().v;
        for (size_t i = 0; i < all.size(); i++) {
            const Path here = item_path(path, i);
            const bool parts = co_await one_of_text(p, all[i], *t.elem, here);
            if (parts) co_await co_await parts_of_text(stack, p, all[i], *t.elem, here);
        }
        co_return Expected<void>();
    }
    const auto s = co_await schema_of(p, t.name);
    auto& d = v.as<DocO>();
    for (const auto& f: s.second->fields) {
        const int k = d.shape->find(f.name);
        if (k < 0) continue;
        const Path here = field_path(path, f.name);
        const bool parts = co_await one_of_text(*s.first, d.v[size_t(k)], f.type, here);
        if (parts) co_await co_await parts_of_text(stack, *s.first, d.v[size_t(k)], f.type, here);
    }
    co_return Expected<void>();
}

Expected<Val> Run::of_text(const Program& p, Val v, const Type& t, const std::string& what)
{
    const Path path = field_path(Top, what);
    LOGOS_TRY(const bool parts, one_of_text(p, v, t, path));
    if (!parts) return v;
    HeapStack stack;
    auto r = parts_of_text(stack, p, v, t, path).run();
    if (!r) return too_deep();
    if (!*r) return Unexpected(std::move(r->error()));
    return v;
}

}
