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

#include "value.hpp"

#include "objects.hpp"

#include <memoria/sql/array.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/json.hpp>
#include <memoria/sql/record.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>

namespace memoria::sql::reeve {

Unexpected fail(std::string_view kind, std::string what, std::string_view hint)
{
    return sql_error_detail_hint(kind, std::move(what), {}, hint);
}

Val Val::of_text(std::string s)
{
    auto* o = new TextO;
    o->s = std::move(s);
    return of(VT::text, o);
}

Val scalar(const Value& v, SqlType t)
{
    auto* o = new ScalarO;
    o->type = t;
    o->v = own(v, o->pool);
    return Val::of(VT::scalar, o);
}

std::string kind_of(const Val& v)
{
    switch (v.type()) {
        case VT::null: return "null";
        case VT::boolean: return "a bool";
        case VT::integer: return "an int";
        case VT::real: return "a float";
        case VT::text: return "a text";
        case VT::scalar: {
            const std::string n = type_name(v.as<ScalarO>().type);
            return (std::string_view("aeiou").contains(n[0]) ? "an " : "a ") + n;
        }
        case VT::array: return "an array";
        case VT::doc: return "a document";
        case VT::draft: return "a draft";
        case VT::fn: return "a function";
        case VT::relation: return "a relation";
        case VT::ruleset: return "a set of rules";
        case VT::actor: return "an actor";
        case VT::stream: return "a stream";
        case VT::object: return "an object of a service";
        case VT::bound: return "a value";
    }
    return "a value";
}

namespace {

Expected<std::string> scalar_text(const Val& v)
{
    if (v.is(VT::scalar)) {
        const auto& s = v.as<ScalarO>();
        TextPool pool;
        LOGOS_TRY(auto t, cast(s.v, SqlType{TypeId::text}, pool));
        return std::string(t.s);
    }
    return format(Value::of_float(TypeId::float8, v.d())).value_or("");
}

}

Expected<void> to_json(const Val& v, std::string& out, int depth)
{
    if (depth > 500) return fail("54001", "a document is nested too deeply");
    switch (v.type()) {
        case VT::null: out += "null"; return {};
        case VT::boolean: out += v.b() ? "true" : "false"; return {};
        case VT::integer: out += std::to_string(v.i()); return {};
        case VT::real:
            if (std::isfinite(v.d())) {
                LOGOS_TRY(auto t, scalar_text(v));
                out += t;
            }
            else json_escape(out, std::isnan(v.d()) ? "NaN" : v.d() > 0 ? "Infinity" : "-Infinity");
            return {};
        case VT::text: json_escape(out, v.text()); return {};
        case VT::scalar: {
            LOGOS_TRY(auto t, scalar_text(v));
            const auto& s = v.as<ScalarO>();
            const bool number = s.type.id == TypeId::numeric && t != "NaN" && !t.contains("Infinity");
            if (number) out += t;
            else {
                // A time in JSON is ISO 8601's, with a T.
                if ((s.type.id == TypeId::timestamp || s.type.id == TypeId::timestamptz) && t.size() > 10 && t[10] == ' ') t[10] = 'T';
                json_escape(out, t);
            }
            return {};
        }
        case VT::array: {
            out += '[';
            bool first = true;
            for (const auto& x: v.as<ArrayO>().v) {
                if (!std::exchange(first, false)) out += ", ";
                LOGOS_TRY_VOID(to_json(x, out, depth + 1));
            }
            out += ']';
            return {};
        }
        case VT::doc: case VT::draft: {
            const auto& d = v.as<DocO>();
            out += '{';
            for (size_t i = 0; i < d.v.size(); i++) {
                if (i) out += ", ";
                json_escape(out, d.shape->names[i]);
                out += ": ";
                LOGOS_TRY_VOID(to_json(d.v[i], out, depth + 1));
            }
            out += '}';
            return {};
        }
        case VT::actor: {
            const auto& a = v.as<ActorO>();
            json_escape(out, a.id);
            return {};
        }
        default:
            return fail("0A000", std::format("{} cannot be stored or sent", kind_of(v)), v.is(VT::relation) ? "its rows can: `rows(q)`" : v.is(VT::stream) ? StreamHint : v.is(VT::object) ? ObjectHint : "");
    }
}

Expected<std::string> show(const Val& v)
{
    switch (v.type()) {
        case VT::null: return std::string("null");
        case VT::text: return v.text();
        case VT::actor: return v.as<ActorO>().id;
        case VT::real: case VT::scalar: return scalar_text(v);
        case VT::fn: case VT::relation: case VT::ruleset: case VT::stream: case VT::object: return "<" + kind_of(v) + ">";
        default: {
            std::string r;
            LOGOS_TRY_VOID(to_json(v, r));
            return r;
        }
    }
}

namespace {

class Build final: public JsonEvents {
public:
    Val root;

    Expected<void> object_start() override
    {
        stack_.push_back({});
        stack_.back().shape = std::make_shared<Shape>();
        return {};
    }
    Expected<void> object_end() override
    {
        auto* d = new DocO;
        // Of a key given twice the last value, as jsonb has it.
        d->shape = std::move(stack_.back().shape);
        d->v = std::move(stack_.back().v);
        stack_.pop_back();
        return put(Val::of(VT::doc, d));
    }
    Expected<void> array_start() override
    {
        stack_.push_back({});
        return {};
    }
    Expected<void> array_end() override
    {
        auto* a = new ArrayO;
        a->v = std::move(stack_.back().v);
        stack_.pop_back();
        return put(Val::of(VT::array, a));
    }
    Expected<void> key(std::string_view k) override
    {
        stack_.back().shape->names.emplace_back(k);
        return {};
    }
    Expected<void> scalar(JsonScalar k, std::string_view s) override
    {
        switch (k) {
            case JsonScalar::null: return put(Val());
            case JsonScalar::true_: return put(Val::of(true));
            case JsonScalar::false_: return put(Val::of(false));
            case JsonScalar::string: return put(Val::of_text(std::string(s)));
            case JsonScalar::number: {
                int64_t i{};
                if (auto r = std::from_chars(s.data(), s.data() + s.size(), i); r.ec == std::errc{} && r.ptr == s.data() + s.size()) return put(Val::of_literal(i));
                TextPool pool;
                LOGOS_TRY(auto v, parse_value(s, SqlType{TypeId::numeric}, pool));
                return put(reeve::scalar(v, SqlType{TypeId::numeric}));
            }
        }
        return {};
    }

private:
    struct Open {
        std::shared_ptr<Shape> shape;
        std::vector<Val> v;
    };
    std::vector<Open> stack_;
    Expected<void> put(Val v)
    {
        if (stack_.empty()) root = std::move(v);
        else {
            auto& o = stack_.back();
            if (o.shape) {
                const auto& n = o.shape->names;
                for (size_t i = 0; i + 1 < n.size(); i++) {
                    if (n[i] != n.back()) continue;
                    o.shape->names.pop_back();
                    o.v[i] = std::move(v);
                    return {};
                }
            }
            o.v.push_back(std::move(v));
        }
        return {};
    }
};

}

Expected<Val> from_json(std::string_view text)
{
    Build b;
    LOGOS_TRY_VOID(json_parse(text, &b, true));
    return std::move(b.root);
}

Expected<Val> from_sql(const Value& v, SqlType t)
{
    if (v.null) return Val();
    const TypeId id = v.type == TypeId::unknown ? t.id : v.type;
    switch (id) {
        case TypeId::boolean: return Val::of(v.b);
        case TypeId::int2: case TypeId::int4: case TypeId::int8: return Val::of_int(v.i, id);
        case TypeId::float4: case TypeId::float8: return Val::of(v.f);
        case TypeId::unknown: case TypeId::text: case TypeId::varchar: case TypeId::name: return Val::of_text(std::string(v.s));
        case TypeId::bpchar: {
            TextPool pool;
            LOGOS_TRY(auto x, cast(v, SqlType{TypeId::text}, pool));
            return Val::of_text(std::string(x.s));
        }
        case TypeId::json: return from_json(v.s);
        case TypeId::jsonb: {
            LOGOS_TRY(auto text, jsonb_out(v.s));
            return from_json(text);
        }
        case TypeId::array: {
            auto a = ArrayView::of(v.s);
            if (!a) return fail("XX000", "the value is no array");
            if (a->ndim() > 1) return fail("0A000", "an array of several dimensions is not known here", "cast it to jsonb: to_jsonb(..)");
            auto* o = new ArrayO;
            Val r = Val::of(VT::array, o);
            const SqlType e{a->elem(), t.id == TypeId::array ? t.mod : -1};
            o->elem = e;
            for (const Value& x: *a) {
                LOGOS_TRY(auto y, from_sql(x, e));
                o->v.push_back(std::move(y));
            }
            return r;
        }
        case TypeId::record: {
            const auto fs = record_fields(v.s);
            const auto named = record_shape_fields(t.id == TypeId::record ? t.mod : -1);
            auto* d = new DocO;
            Val r = Val::of(VT::doc, d);
            auto s = std::make_shared<Shape>();
            for (size_t i = 0; i < fs.size(); i++) {
                s->names.push_back(i < named.size() ? named[i].name : std::format("f{}", i + 1));
                LOGOS_TRY(auto x, from_sql(fs[i], i < named.size() ? named[i].type : SqlType{fs[i].type}));
                d->v.push_back(std::move(x));
            }
            d->shape = std::move(s);
            return r;
        }
        default: return scalar(v, t.id == id ? t : SqlType{id});
    }
}

Expected<Value> to_jsonb(const Val& v, TextPool& pool)
{
    std::string text;
    LOGOS_TRY_VOID(to_json(v, text));
    LOGOS_TRY(auto image, jsonb_in(text));
    return Value::of_text(TypeId::jsonb, pool.keep(std::move(image)));
}

namespace {

int rank(TypeId t) noexcept
{
    switch (t) {
        case TypeId::int2: return 1;
        case TypeId::int4: return 2;
        case TypeId::int8: return 3;
        case TypeId::numeric: return 4;
        case TypeId::float8: return 5;
        default: return 0;
    }
}
// The one type of two in a column or an array; unknown: none.
SqlType joined(SqlType a, SqlType b) noexcept
{
    if (a.id == TypeId::unknown) return b;
    if (b.id == TypeId::unknown || (a.id == b.id && a.elem == b.elem)) return a;
    if (rank(a.id) && rank(b.id)) return SqlType{rank(a.id) > rank(b.id) ? a.id : b.id};
    return SqlType{};
}
SqlType type_of(const Val& v) noexcept
{
    switch (v.type()) {
        case VT::null: return SqlType{};
        case VT::boolean: return SqlType{TypeId::boolean};
        case VT::integer: return SqlType{v.int_type()};
        case VT::real: return SqlType{TypeId::float8};
        case VT::text: return SqlType{TypeId::text};
        case VT::actor: return SqlType{TypeId::uuid};
        case VT::scalar: return SqlType{v.as<ScalarO>().type.id};
        default: return SqlType{TypeId::jsonb};
    }
}

}

Expected<SqlArg> to_sql(const Val& v, TextPool& pool)
{
    switch (v.type()) {
        case VT::null: return SqlArg{Value(), SqlType{}};
        case VT::boolean: return SqlArg{Value::of_bool(v.b()), SqlType{TypeId::boolean}};
        case VT::integer: return SqlArg{Value::of_int(v.int_type(), v.i()), SqlType{v.int_type()}};
        case VT::real: return SqlArg{Value::of_float(TypeId::float8, v.d()), SqlType{TypeId::float8}};
        case VT::text: return SqlArg{Value::of_text(TypeId::text, v.text()), SqlType{TypeId::text}};
        case VT::scalar: return SqlArg{v.as<ScalarO>().v, v.as<ScalarO>().type};
        case VT::actor: {
            LOGOS_TRY(const auto id, parse_value(v.as<ActorO>().id, SqlType{TypeId::uuid}, pool));
            return SqlArg{id, SqlType{TypeId::uuid}};
        }
        case VT::array: {
            const auto& a = v.as<ArrayO>();
            SqlType e{};
            bool one = true;
            for (const auto& x: a.v) {
                if (x.null()) continue;
                const SqlType t = type_of(x);
                const SqlType j = joined(e, t);
                if (j.id == TypeId::unknown || t.id == TypeId::jsonb) { one = false; break; }
                e = j;
            }
            if (a.v.empty()) e = a.elem;
            if (!a.rows && one && e.id == TypeId::unknown && a.v.empty()) return SqlArg{Value::of_text(TypeId::unknown, "{}"), SqlType{}};
            if (one && !a.rows) {
                if (e.id == TypeId::unknown) e = SqlType{TypeId::text};
                ArrayBuilder b(e.id);
                for (const auto& x: a.v) {
                    LOGOS_TRY(auto y, to_sql(x, pool));
                    if (y.v.null) { b.push(Value::null_of(e.id)); continue; }
                    if (y.v.type != e.id) { LOGOS_TRY(y.v, cast(y.v, e, pool)); }
                    b.push(y.v);
                }
                return SqlArg{std::move(b).value(pool), SqlType::array_of(e)};
            }
            break;
        }
        case VT::doc: case VT::draft: break;
        default: return fail("42804", std::format("{} is no value of SQL", kind_of(v)), v.is(VT::relation) ? "it can stand in FROM; its one value is `value(q)`" : v.is(VT::stream) ? StreamHint : v.is(VT::object) ? ObjectHint : "");
    }
    LOGOS_TRY(auto j, to_jsonb(v, pool));
    return SqlArg{j, SqlType{TypeId::jsonb}};
}

std::string sql_type_name(SqlType t)
{
    return type_name(t);
}

Expected<ShapeP> columns_of(const ArrayO& a)
{
    if (a.rows && !a.rows->types.empty()) return a.rows;
    auto s = std::make_shared<Shape>();
    const Shape* last = nullptr;
    for (const auto& x: a.v) {
        if (!x.is(VT::doc)) {
            return fail("42809", std::format("an array of documents is a relation; here is {} in it", kind_of(x)), "an array of texts or numbers is `unnest($a)`, or `= any($a)`");
        }
        const auto& d = x.as<DocO>();
        for (size_t i = 0; i < d.v.size(); i++) {
            int at = d.shape.get() == last && i < s->names.size() && s->names[i] == d.shape->names[i] ? int(i) : s->find(d.shape->names[i]);
            if (at < 0) {
                at = int(s->names.size());
                s->names.push_back(d.shape->names[i]);
                s->types.emplace_back();
            }
            if (d.v[i].null()) continue;
            SqlType t = type_of(d.v[i]);
            SqlType& c = s->types[size_t(at)];
            const SqlType j = joined(c, t);
            c = j.id == TypeId::unknown ? SqlType{TypeId::jsonb} : j;
        }
        last = d.shape.get();
    }
    if (s->names.empty()) return fail("42703", "an empty array has no columns", "check it as a schema: `list as [Item]`, or look at `len(list)` first");
    for (auto& t: s->types) if (t.id == TypeId::unknown) t = SqlType{TypeId::text};
    return ShapeP(std::move(s));
}

Expected<bool> equal(const Val& a, const Val& b)
{
    if (a.null() || b.null()) return a.null() && b.null();
    if (a.type() == b.type()) {
        switch (a.type()) {
            case VT::boolean: case VT::integer: return a.i() == b.i();
            case VT::real: return a.d() == b.d() || (std::isnan(a.d()) && std::isnan(b.d()));
            case VT::text: return a.text() == b.text();
            case VT::actor: return a.as<ActorO>().id == b.as<ActorO>().id;
            case VT::object: return same_object(a.as<ObjectO>(), b.as<ObjectO>());
            case VT::array: {
                const auto &x = a.as<ArrayO>().v, &y = b.as<ArrayO>().v;
                if (x.size() != y.size()) return false;
                for (size_t i = 0; i < x.size(); i++) {
                    LOGOS_TRY(bool same, equal(x[i], y[i]));
                    if (!same) return false;
                }
                return true;
            }
            case VT::doc: case VT::draft: {
                const auto &x = a.as<DocO>(), &y = b.as<DocO>();
                if (x.v.size() != y.v.size()) return false;
                for (size_t i = 0; i < x.v.size(); i++) {
                    const int j = y.shape->find(x.shape->names[i]);
                    if (j < 0) return false;
                    LOGOS_TRY(bool same, equal(x.v[i], y.v[size_t(j)]));
                    if (!same) return false;
                }
                return true;
            }
            case VT::scalar: {
                const auto &x = a.as<ScalarO>(), &y = b.as<ScalarO>();
                if (x.type.id == y.type.id) return compare(x.v, y.v) == 0;
                break;
            }
            default: return a.obj() == b.obj();
        }
    }
    if (a.is(VT::actor) || b.is(VT::actor)) {     // the other one a uuid or a text
        const Val& o = a.is(VT::actor) ? b : a;
        if (!o.is(VT::text) && type_of(o).id != TypeId::uuid) return false;
        LOGOS_TRY(const auto t, show(o));
        return t == (a.is(VT::actor) ? a : b).as<ActorO>().id;
    }
    // Numbers of two types by their value, a scalar and a text by the scalar's type.
    TextPool pool;
    const SqlType ta = type_of(a), tb = type_of(b);
    if (rank(ta.id) && rank(tb.id)) {
        const SqlType j = joined(ta, tb);
        LOGOS_TRY(auto x, to_sql(a, pool));
        LOGOS_TRY(auto y, to_sql(b, pool));
        LOGOS_TRY(auto cx, cast(x.v, j, pool));
        LOGOS_TRY(auto cy, cast(y.v, j, pool));
        return compare(cx, cy) == 0;
    }
    if ((a.is(VT::scalar) && b.is(VT::text)) || (a.is(VT::text) && b.is(VT::scalar))) {
        const auto& s = (a.is(VT::scalar) ? a : b).as<ScalarO>();
        const auto& t = (a.is(VT::text) ? a : b).text();
        auto v = parse_value(t, s.type, pool);
        return v && compare(*v, s.v) == 0;
    }
    return false;
}

}
