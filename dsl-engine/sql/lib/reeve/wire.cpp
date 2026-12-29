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

#include "wire.hpp"

#include "streams.hpp"
#include "vm.hpp"

#include <memoria/core/tools/writ_documents.hpp>
#include <memoria/sql/binary_codec.hpp>
#include <memoria/sql/errors.hpp>

#include <logos/writ/compound_types.hpp>
#include <logos/writ/typed_array.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <ranges>

namespace memoria::sql::reeve {

using service::Description;
using service::Presence;
using service::Sum;
using service::Variant;
using WireType = service::Type;
using WireSchema = service::Schema;
using WireField = service::Field;
namespace lw = logos::writ;
namespace tc = logos::writ::tc;

namespace {

constexpr std::string_view Ok = "Ok", Err = "Err";
constexpr uint64_t ActorOfReeve = 0x7265657665'616374;     // "reeveact"
// Bytes, about: a message of HRPC has 64 MiB at most, and one that is larger ends the session, with all calls on it.
constexpr size_t MostCommand = 63 << 20;
// Values in one another: Writ copies 4096 at most, and who reads them has a stack that is no larger than ours.
constexpr int MostDeep = 1000;
// What goes into a call's streams is made before the call.
constexpr size_t MostInputs = 1 << 30;

// Where a value stands in its document, "order.items[2].sku": a chain on the stack, made a text only
// for an error.
struct Path {
    const Path* up{};
    std::string_view name{};
    int64_t item{-1};

    bool empty() const noexcept { return !up; }
    std::string text() const
    {
        std::vector<const Path*> all;
        for (const Path* p = this; p->up; p = p->up) all.push_back(p);
        std::string r;
        for (const Path* p: std::views::reverse(all)) {
            if (r.size() > 300) return r + "..";
            if (p->item >= 0) r += std::format("[{}]", p->item);
            else {
                if (!r.empty()) r += '.';
                size_t n = std::min<size_t>(p->name.size(), 100);
                while (n < p->name.size() && n > 0 && (uint8_t(p->name[n]) & 0xC0) == 0x80) n--;      // whole letters
                r += p->name.substr(0, n);
            }
        }
        return r;
    }
};
Path field_path(const Path& path, std::string_view name) noexcept { return {&path, name}; }
Path item_path(const Path& path, size_t i) noexcept { return {&path, {}, int64_t(i)}; }

std::vector<std::string> names_of(const WireSchema& s)
{
    std::vector<std::string> r;
    for (const auto& f: s.fields) r.push_back(f.name);
    return r;
}
std::vector<std::string> names_of(const Sum& s)
{
    std::vector<std::string> r;
    for (const auto& v: s.variants) r.push_back(v.name);
    return r;
}
void add_names(std::vector<std::string>& to, std::span<const service::Channel> all)
{
    for (const auto& c: all) to.push_back(c.name);
}
std::string listed(const std::vector<std::string>& all)
{
    std::string r;
    for (const auto& n: all) r += (r.empty() ? "`" : ", `") + n + "`";
    return r;
}
std::string meant(std::string_view name, const std::vector<std::string>& all, std::string_view what)
{
    if (const auto near = nearest(name, all); !near.empty()) return std::format("is `{}` meant?", near);
    return all.empty() ? std::format("it has no {}", what) : std::format("its {}: {}", what, listed(all));
}

// Element `i` for a `t`: where a plain value is wanted, a row of one column is that column's.
const Val& element(const ArrayO& a, size_t i, const WireType& t)
{
    const Val& v = a.v[i];
    if (!a.rows || a.rows->names.size() != 1 || !(v.is(VT::doc) || v.is(VT::draft))) return v;
    const auto kind = t.kind == WireType::option ? t.args[0].kind : t.kind;
    switch (kind) {
        case WireType::boolean: case WireType::integer: case WireType::real: case WireType::text: case WireType::bytes: break;
        default: return v;
    }
    const auto& d = v.as<DocO>();
    return d.v.size() == 1 ? d.v[0] : v;
}

// ---- A program's values into a document

class Writer {
public:
    // `beside`: what the outermost document may have, and is not in it.
    Writer(const Description& d, const std::string& who, const MarkHere& mark, WireObjects* objects, std::span<const service::Channel> beside = {}): d_(d), who_(who), mark_(mark), objects_(objects), beside_(beside) {}

    Expected<Image> image(Expected<lw::AnyVal> root)
    {
        if (!root) return Unexpected(std::move(root.error()));
        doc_.set_root(*root);
        LOGOS_TRY(const auto done, writ_image(doc_, WritImageMode::COMPACT));
        const auto bytes = writ_image_bytes(done);
        return Image(bytes.begin(), bytes.end());
    }
    Expected<void> begin()
    {
        LOGOS_TRY(doc_, lw::WritCtr::make(4096, lw::ArenaMode::MultiChunk));
        return {};
    }

    Expected<lw::AnyVal> put(const WireType& t, const Val& v, const Path& path)
    {
        const Level level(depth_);
        LOGOS_TRY_VOID(deep());
        LOGOS_TRY_VOID(spend(8));
        if (v.null()) {
            if (t.kind == WireType::option || t.kind == WireType::unit || t.kind == WireType::any) return lw::AnyVal{};
            return wrong(t, v, path);
        }
        switch (t.kind) {
            case WireType::unit: return wrong(t, v, path, "the method gives nothing");
            case WireType::boolean:
                if (!v.is(VT::boolean)) return wrong(t, v, path);
                return lw::AnyVal::pod(v.b(), uint8_t(tc::WA_BOOL));
            case WireType::integer: return integer(t, v, path);
            case WireType::real: return real(t, v, path);
            case WireType::text: return text(t, v, path);
            case WireType::bytes: return bytes(t, v, path);
            case WireType::any: return any(v, path);
            case WireType::ref: {
                const auto as = [&](const Ref& ref) { return octets({reinterpret_cast<const char*>(ref.data()), ref.size()}); };
                if (v.is(VT::actor)) {
                    if (!mark_) return fail("0A000", std::format("{}: an actor cannot be given here", at(path)));
                    LOGOS_TRY(const auto mark, mark_());
                    return as(ref_of(v.as<ActorO>().id, mark));
                }
                if (objects_) {
                    LOGOS_TRY(const auto ref, objects_->given(v, t.name, at(path) + ": "));
                    if (ref) return as(*ref);
                }
                return wrong(t, v, path, "an actor can be given, `self`, or an object that this service gave");
            }
            case WireType::option: return put(t.args[0], v, path);
            case WireType::result: return result(t, v, path);
            case WireType::seq: {
                if (!v.is(VT::array)) return wrong(t, v, path, v.is(VT::relation) ? "`rows(q)` makes an array of a query" : v.is(VT::stream) ? StreamHint : v.is(VT::object) ? ObjectHint : "");
                const auto& a = v.as<ArrayO>();
                LOGOS_TRY(auto to, doc_.make_array(std::max<size_t>(a.v.size(), 1)));
                for (size_t i = 0; i < a.v.size(); i++) {
                    LOGOS_TRY(const auto x, put(t.args[0], element(a, i, t.args[0]), item_path(path, i)));
                    LOGOS_TRY_VOID(to.push_back(x));
                }
                return to.to_anyval();
            }
            case WireType::dict: {
                if (!document(v)) return wrong(t, v, path);
                const auto& d = v.as<DocO>();
                LOGOS_TRY(auto to, doc_.make_object_map(std::max<size_t>(d.v.size(), 1)));
                for (size_t i = 0; i < d.v.size(); i++) {
                    LOGOS_TRY(const auto x, put(t.args[0], d.v[i], field_path(path, d.shape->names[i])));
                    LOGOS_TRY_VOID(spend(d.shape->names[i].size()));
                    LOGOS_TRY_VOID(to.put(d.shape->names[i], x));
                }
                return to.to_anyval();
            }
            case WireType::schema: {
                if (!document(v)) return wrong(t, v, path);
                return schema(d_.schemas[size_t(t.of)], v.as<DocO>(), path);
            }
            case WireType::sum: {
                const auto& s = d_.sums[size_t(t.of)];
                const std::string hint = std::format("a `{}` is a document with one field, its variant: {}", s.name, listed(names_of(s)));
                if (!document(v) || v.as<DocO>().v.size() != 1) return wrong(t, v, path, hint);
                const auto& d = v.as<DocO>();
                return variant(s, d.shape->names[0], d.v[0], path);
            }
        }
        return wrong(t, v, path);
    }

    Expected<lw::AnyVal> variant(const Sum& s, const std::string& name, const Val& v, const Path& path)
    {
        const auto i = std::ranges::find(s.variants, name, &Variant::name);
        if (i == s.variants.end()) return fail("42703", std::format("{}: `{}` has no variant `{}`", at(path), s.name, name), meant(name, names_of(s), "variants"));
        const auto& of = d_.schemas[size_t(i->schema)];
        if (v.null()) return schema(of, DocO{}, field_path(path, name));
        if (!document(v)) return fail("42804", std::format("{}: {}, a document expected", at(field_path(path, name)), kind_of(v)));
        return schema(of, v.as<DocO>(), field_path(path, name));
    }

    Expected<lw::AnyVal> schema(const WireSchema& s, const DocO& d, const Path& path)
    {
        LOGOS_TRY(auto to, doc_.make_tiny_map_view(std::max<size_t>(s.fields.size(), 1)));
        to.set_schema_type_code(s.code);
        size_t seen = 0;
        for (const auto& f: s.fields) {
            const int k = d.shape ? d.shape->find(f.name) : -1;
            if (k < 0) {
                if (!f.needed()) continue;
                const auto near = d.shape ? nearest(f.name, d.shape->names) : std::string();
                return fail("42703", std::format("{}: missing, {} expected", at(field_path(path, f.name)), d_.shown(f.type)),
                            near.empty() || s.field(near) ? "" : std::format("the document has `{}`", near));
            }
            seen++;
            const Val& v = d.v[size_t(k)];
            const Path here = field_path(path, f.name);
            if (v.null() && f.presence == Presence::by_default) return fail("42804", std::format("{}: null, {} expected", at(here), d_.shown(f.type)), "a field that is left out has its default");
            LOGOS_TRY(const auto x, put(f.type, v, here));
            if (!x.is_null()) { LOGOS_TRY_VOID(to.put(f.key, x)); }
        }
        if (d.shape && seen != d.v.size()) {
            const auto beside = path.empty() ? beside_ : std::span<const service::Channel>();
            for (const auto& n: d.shape->names) {
                if (s.field(n) || std::ranges::contains(beside, n, &service::Channel::name)) continue;
                auto all = names_of(s);
                add_names(all, beside);
                return fail("42703", std::format("{}: there is no such field", at(field_path(path, n))), meant(n, all, "fields"));
            }
        }
        return to.to_anyval();
    }

private:
    const Description& d_;
    const std::string& who_;
    const MarkHere& mark_;
    WireObjects* const objects_;
    std::span<const service::Channel> beside_;
    lw::WritCtr doc_;
    size_t left_{MostCommand};
    int depth_{};

    struct Level {
        int& of;
        explicit Level(int& d): of(d) { of++; }
        ~Level() { of--; }
        Level(const Level&) = delete;
    };
    Expected<void> deep() const
    {
        if (stack_too_deep()) return stack_depth_error();
        if (depth_ > MostDeep) return fail("54001", std::format("{}: the document has more than {} values in one another", who_, MostDeep));
        return {};
    }

    // A part that stands in many places is written for each of them.
    Expected<void> spend(size_t n)
    {
        if (n > left_) return fail("54000", std::format("{}: the document has more than {} MiB", who_, MostCommand >> 20));
        left_ -= n;
        return {};
    }
    Expected<lw::AnyVal> string(std::string_view s)
    {
        LOGOS_TRY_VOID(spend(s.size()));
        return lw::make_str_in(doc_.arena(), s);
    }
    static bool document(const Val& v) { return v.is(VT::doc) || v.is(VT::draft); }
    std::string at(const Path& path) const { return path.empty() ? who_ : who_ + ": " + path.text(); }
    Unexpected wrong(const WireType& t, const Val& v, const Path& path, std::string_view hint = {}) const
    {
        std::string shown;
        if (!v.null() && v.type() <= VT::scalar) {
            if (auto s = show(v); s && s->size() <= 40) shown = v.is(VT::text) ? std::format(" (\"{}\")", *s) : std::format(" ({})", *s);
        }
        return fail("42804", std::format("{}: {}{}, {} expected", at(path), kind_of(v), shown, d_.shown(t)), hint);
    }

    // The whole number that a value is; none: it is no number, or has a fraction.
    static std::optional<i128> whole(const Val& v)
    {
        if (v.is(VT::integer)) return v.i();
        if (v.is(VT::real) && std::abs(v.d()) <= 9007199254740992.0 && v.d() == std::trunc(v.d())) return i128(v.d());
        if (v.is(VT::scalar) && v.as<ScalarO>().type.id == TypeId::numeric) return v.as<ScalarO>().v.n.integral();
        return std::nullopt;
    }
    static bool number(const Val& v) { return v.is(VT::integer) || v.is(VT::real) || (v.is(VT::scalar) && v.as<ScalarO>().type.id == TypeId::numeric); }

    Expected<lw::AnyVal> integer(const WireType& t, const Val& v, const Path& path)
    {
        const auto n = whole(v);
        if (!n) {
            const bool time = v.is(VT::scalar) && (v.as<ScalarO>().type.id == TypeId::timestamptz || v.as<ScalarO>().type.id == TypeId::timestamp || v.as<ScalarO>().type.id == TypeId::date);
            return wrong(t, v, path, time ? "a time as a number is SQL's to make: `value(sql select (extract(epoch from $t) * 1000000)::bigint)`" : number(v) ? "`x as int` rounds it" : "");
        }
        const i128 most = t.sign ? (i128(1) << (t.bits - 1)) - 1 : (i128(1) << t.bits) - 1, least = t.sign ? -most - 1 : 0;
        if (*n < least || *n > most) {
            LOGOS_TRY(const auto shown, show(v));
            return fail("22003", std::format("{}: {} is out of the range of {}", at(path), shown, d_.shown(t)));
        }
        if (t.bits <= 16) {
            const uint64_t code = t.sign ? (t.bits == 8 ? tc::WT_I8 : tc::WT_I16) : (t.bits == 8 ? tc::WT_U8 : tc::WT_U16);
            return lw::AnyVal::pod(int64_t(*n), uint8_t(code));
        }
        if (t.sign) return lw::make_i64_in(doc_.arena(), int64_t(*n));
        return lw::box_in<uint64_t>(doc_.arena(), uint64_t(*n), tc::U64);
    }
    Expected<lw::AnyVal> real(const WireType& t, const Val& v, const Path& path)
    {
        if (!number(v)) return wrong(t, v, path);
        const double x = v.is(VT::integer) ? double(v.i()) : v.is(VT::real) ? v.d() : v.as<ScalarO>().v.n.to_double();
        const bool finite = !v.is(VT::real) || std::isfinite(x);
        if (finite && (!std::isfinite(x) || (t.bits == 32 && std::abs(x) > std::numeric_limits<float>::max()))) {
            LOGOS_TRY(const auto shown, show(v));
            return fail("22003", std::format("{}: {} is out of the range of {}", at(path), shown, d_.shown(t)));
        }
        if (t.bits == 32) return lw::box_in<float>(doc_.arena(), float(x), tc::F32);
        return lw::box_in<double>(doc_.arena(), x, tc::F64);
    }
    Expected<lw::AnyVal> text(const WireType& t, const Val& v, const Path& path)
    {
        const bool has_text = v.is(VT::text) || v.is(VT::actor) || (v.is(VT::scalar) && v.as<ScalarO>().type.id != TypeId::bytea);
        if (!has_text) return wrong(t, v, path, number(v) || v.is(VT::boolean) ? "\"${x}\" is the text of a value" : "");
        LOGOS_TRY(const auto s, show(v));
        return string(s);
    }
    Expected<lw::AnyVal> octets(std::string_view s)
    {
        LOGOS_TRY_VOID(spend(s.size()));
        LOGOS_TRY(auto* a, lw::ArrayU8::create(doc_.arena(), std::max<size_t>(s.size(), 1)));
        for (const char c: s) { LOGOS_TRY_VOID(a->push_back(uint8_t(c), doc_.arena())); }
        lw::AnyVal r;
        r.set_ref(a);
        return r;
    }
    Expected<lw::AnyVal> bytes(const WireType& t, const Val& v, const Path& path)
    {
        if (v.is(VT::scalar) || v.is(VT::actor)) {
            TextPool pool;
            LOGOS_TRY(const auto x, to_sql(v, pool));
            if (x.type.id == TypeId::bytea || x.type.id == TypeId::uuid) return octets(x.v.s);
        }
        return wrong(t, v, path, v.is(VT::text) ? "`value(sql select convert_to($x, 'UTF8'))` are the bytes of a text" : "");
    }
    Expected<lw::AnyVal> result(const WireType& t, const Val& v, const Path& path)
    {
        const auto* d = document(v) ? &v.as<DocO>() : nullptr;
        const int which = d && d->v.size() == 1 ? (d->shape->names[0] == Ok ? 0 : d->shape->names[0] == Err ? 1 : -1) : -1;
        if (which < 0) return wrong(t, v, path, "`@{Ok: ..}` or `@{Err: ..}`");
        return outcome(t, which, d->v[0], field_path(path, d->shape->names[0]));
    }

public:
    Expected<lw::AnyVal> outcome(const WireType& t, int which, const Val& v, const Path& path)
    {
        LOGOS_TRY(const auto x, put(t.args[size_t(which)], v, path));
        return outcome(which, x);
    }
    Expected<lw::AnyVal> outcome(int which, lw::AnyVal x)
    {
        LOGOS_TRY(auto to, doc_.make_tiny_map_view(1));
        LOGOS_TRY_VOID(to.put(uint8_t(which), x));
        return to.to_anyval();
    }

private:
    Expected<lw::AnyVal> any(const Val& v, const Path& path)
    {
        const Level level(depth_);
        LOGOS_TRY_VOID(deep());
        LOGOS_TRY_VOID(spend(8));
        switch (v.type()) {
            case VT::null: return lw::AnyVal{};
            case VT::boolean: return lw::AnyVal::pod(v.b(), uint8_t(tc::WA_BOOL));
            case VT::integer: return lw::make_i64_in(doc_.arena(), v.i());
            case VT::real: return lw::box_in<double>(doc_.arena(), v.d(), tc::F64);
            case VT::text: return string(v.text());
            case VT::scalar: {
                const auto& s = v.as<ScalarO>();
                if (s.type.id == TypeId::bytea) return octets(s.v.s);
                if (s.type.id == TypeId::numeric) {
                    const Numeric& n = s.v.n;
                    const bool minus = n.is_short() && n.coef < 0;
                    const auto coef = n.is_short() ? (minus ? -(unsigned __int128)n.coef : (unsigned __int128)n.coef) : 0;
                    if (!n.is_short() || n.scale < 0 || coef > UINT64_MAX) {
                        return fail("22003", std::format("{}: {} has more digits than a number of a document of any form can have", at(path), n.text()), "\"${x}\" is its text");
                    }
                    LOGOS_TRY(auto* d, lw::Decimal::create(doc_.arena(), uint64_t(coef), uint32_t(n.scale), minus));
                    lw::AnyVal r;
                    r.set_ref(d);
                    return r;
                }
                LOGOS_TRY(const auto t, show(v));
                return string(t);
            }
            case VT::actor: return lw::make_str_in(doc_.arena(), v.as<ActorO>().id);
            case VT::array: {
                const auto& a = v.as<ArrayO>().v;
                LOGOS_TRY(auto to, doc_.make_array(std::max<size_t>(a.size(), 1)));
                for (size_t i = 0; i < a.size(); i++) {
                    LOGOS_TRY(const auto x, any(a[i], item_path(path, i)));
                    LOGOS_TRY_VOID(to.push_back(x));
                }
                return to.to_anyval();
            }
            case VT::doc: case VT::draft: {
                const auto& d = v.as<DocO>();
                LOGOS_TRY(auto to, doc_.make_object_map(std::max<size_t>(d.v.size(), 1)));
                for (size_t i = 0; i < d.v.size(); i++) {
                    LOGOS_TRY(const auto x, any(d.v[i], field_path(path, d.shape->names[i])));
                    LOGOS_TRY_VOID(spend(d.shape->names[i].size()));
                    LOGOS_TRY_VOID(to.put(d.shape->names[i], x));
                }
                return to.to_anyval();
            }
            default: return fail("42804", std::format("{}: {} cannot be sent", at(path), kind_of(v)), v.is(VT::relation) ? "`rows(q)` makes an array of a query, and that can" : v.is(VT::stream) ? StreamHint : v.is(VT::object) ? ObjectHint : "");
        }
    }
};

// ---- A document into a program's values. It came from outside: checked as an image, and here by the description.

class Reader {
public:
    // `shapes`: those of its schemas, kept for the next one. `command`: it is one, and a service reads it.
    Reader(const Description& d, const std::string& who, const MarkHere& mark, WireObjects* objects, std::span<const uint8_t> image, WireShapes* shapes = nullptr, bool command = false):
        d_(d), who_(who), mark_(mark), objects_(objects), command_(command), left_(image.size() * 16 + (64 << 10)), words_((image.size() + 7) / 8), shapes_(shapes ? *shapes : own_)
    {
        std::ranges::copy(image, reinterpret_cast<uint8_t*>(words_.data()));
    }
    Expected<lw::AnyVal> root()
    {
        auto r = writ_image_root(words_);
        if (!r) return bad({}, r.error().message());
        return *r;
    }
    Unexpected bad(const Path& path, std::string_view what) const
    {
        return raised(command_ ? "22023" : "bad_answer", std::format("{}: the {} is not what the interface says: {}{}{}", who_, command_ ? "command" : "answer", path.text(), path.empty() ? "" : ": ", what), {});
    }

    Expected<Val> get(const WireType& t, const lw::AnyVal& v, const Path& path)
    {
        if (stack_too_deep()) return stack_depth_error();
        const lw::Object o(v, nullptr);
        if (v.is_null()) {
            if (t.kind == WireType::option || t.kind == WireType::unit || t.kind == WireType::any) return Val();
            return other(t, v, path);
        }
        LOGOS_TRY_VOID(spend(8, path));
        switch (t.kind) {
            case WireType::unit: return Val();
            case WireType::boolean:
                if (const auto b = o.as_bool()) return Val::of(*b);
                return other(t, v, path);
            case WireType::integer: {
                if (!o.is_int()) return other(t, v, path);
                const auto i = o.as_i64();
                const auto u = o.as_u64();
                const i128 n = i ? i128(*i) : i128(*u);
                const i128 most = t.sign ? (i128(1) << (t.bits - 1)) - 1 : (i128(1) << t.bits) - 1, least = t.sign ? -most - 1 : 0;
                if (n < least || n > most) return bad(path, std::format("a number out of the range of {}", d_.shown(t)));
                if (i) return Val::of_int(*i, t.bits + !t.sign <= 32 ? TypeId::int4 : TypeId::int8);
                return big(*u);
            }
            case WireType::real:
                if (!o.is_float()) return other(t, v, path);
                return Val::of(o.as_f64().value_or(0));
            case WireType::text:
                if (!o.is_string()) return other(t, v, path);
                return text(v, path);
            case WireType::bytes:
                if (!lw::is_ref_of(v, tc::ARRAY_U8)) return other(t, v, path);
                return octets(v, path);
            case WireType::any: return any(v, path);
            case WireType::ref: {
                if (!lw::is_ref_of(v, tc::ARRAY_U8)) return other(t, v, path);
                const auto* a = reinterpret_cast<const lw::ArrayU8*>(v.resolve());
                Ref ref{};
                if (a->size() != ref.size()) return bad(path, std::format("{} bytes, and a `Ref` has {}", a->size(), ref.size()));
                for (size_t i = 0; i < ref.size(); i++) ref[i] = *const_cast<lw::ArrayU8*>(a)->slot(i);
                const std::string here = who_ + ": " + path.text() + (path.empty() ? "" : ": ");
                const auto is = actor_in(ref);
                if (is && mark_) {
                    LOGOS_TRY(const auto mark, mark_());
                    if (is->mark == mark) return actor_value(is->id);
                }
                if (objects_) return objects_->taken(ref, t.name, here);
                if (!is) return fail("0A000", here + "an object, and only the service that gave it knows it");
                return fail("0A000", here + "an actor of another database, and it does not say where that is", "its uuid as a text can be given, and kept");
            }
            case WireType::option: return get(t.args[0], v, path);
            case WireType::result: {
                const auto m = lw::as_tinymap_ref(v, nullptr);
                const bool err = m.has_key(1);
                if (m.is_null() || (err && m.has_key(0))) return other(t, v, path);
                const std::string_view name = err ? Err : Ok;
                LOGOS_TRY(auto x, get(t.args[err], m.get(err), field_path(path, name)));
                return one(name, std::move(x));
            }
            case WireType::seq: {
                if (!o.is_array()) return other(t, v, path);
                const auto a = lw::as_array_ref(v, nullptr);
                return array(a, path, [&](const lw::AnyVal& x, const Path& p) { return get(t.args[0], x, p); });
            }
            case WireType::dict:
                if (!o.is_map()) return other(t, v, path);
                return map(v, path, [&](const lw::AnyVal& x, const Path& p) { return get(t.args[0], x, p); });
            case WireType::schema: {
                const auto m = lw::as_tinymap_ref(v, nullptr);
                const auto& s = d_.schemas[size_t(t.of)];
                if (m.is_null() || m.schema_type_code() != s.code) return other(t, v, path);
                return document(s, m, path);
            }
            case WireType::sum: {
                const auto m = lw::as_tinymap_ref(v, nullptr);
                const auto& s = d_.sums[size_t(t.of)];
                if (m.is_null()) return other(t, v, path);
                const auto i = s.by_code.find(m.schema_type_code());
                if (i == s.by_code.end()) return bad(path, std::format("no variant of {}", s.name));
                const auto& is = s.variants[size_t(i->second)];
                LOGOS_TRY(auto x, document(d_.schemas[size_t(is.schema)], m, field_path(path, is.name)));
                return one(is.name, std::move(x));
            }
        }
        return other(t, v, path);
    }

    Expected<Val> document(const WireSchema& s, const lw::TinyMapRef& m, const Path& path)
    {
        auto* d = new DocO;
        Val r = Val::of(VT::doc, d);
        auto& shape = shapes_[&s];
        if (!shape) {
            auto x = std::make_shared<Shape>();
            x->names = names_of(s);
            shape = std::move(x);
        }
        d->shape = shape;
        d->v.reserve(s.fields.size());
        for (const auto& f: s.fields) {
            const auto v = m.get(f.key);
            const Path here = field_path(path, f.name);
            if (!v.is_null()) {
                LOGOS_TRY(auto x, get(f.type, v, here));
                d->v.push_back(std::move(x));
            }
            else if (f.needed()) return bad(here, std::format("missing, {} expected", d_.shown(f.type)));
            else {
                if (const auto* s = std::get_if<std::string>(&f.value)) { LOGOS_TRY_VOID(spend(s->size(), here)); }
                LOGOS_TRY(auto x, by_default(f));
                d->v.push_back(std::move(x));
            }
        }
        return r;
    }

private:
    const Description& d_;
    const std::string& who_;
    const MarkHere& mark_;
    WireObjects* const objects_;
    const bool command_;
    size_t left_;                          // what may still be made of it: a node that many refer to is read by each
    std::vector<uint64_t> words_;
    WireShapes own_;
    WireShapes& shapes_;

    Expected<void> spend(size_t n, const Path& path)
    {
        if (n > left_) return bad(path, "one part of it stands in too many places");
        left_ -= n;
        return {};
    }
    Unexpected other(const WireType& t, const lw::AnyVal& v, const Path& path) const
    {
        const lw::Object o(v, nullptr);
        const std::string_view is = o.is_null() ? "nothing" : o.is_bool() ? "a boolean" : o.is_int() ? "a whole number" : o.is_float() ? "a number" : o.is_string() ? "a text"
            : o.is_array() ? "an array" : lw::is_ref_of(v, tc::ARRAY_U8) ? "bytes" : o.is_tiny_map() || o.is_map() || o.is_ordmap() ? "another document" : "another value";
        return bad(path, std::format("{}, {} expected", is, d_.shown(t)));
    }
    static Val one(std::string_view name, Val x)
    {
        auto* d = new DocO;
        Val r = Val::of(VT::doc, d);
        auto s = std::make_shared<Shape>();
        s->names.emplace_back(name);
        d->shape = std::move(s);
        d->v.push_back(std::move(x));
        return r;
    }
    static Expected<Val> big(uint64_t u)
    {
        TextPool pool;
        return scalar(Value::of_numeric(Numeric::of_i128(i128(u), pool)), SqlType{TypeId::numeric});
    }
    static Expected<Val> by_default(const WireField& f)
    {
        const WireType& t = f.type.kind == WireType::option ? f.type.args[0] : f.type;
        if (const auto* b = std::get_if<bool>(&f.value)) return Val::of(*b);
        if (const auto* i = std::get_if<int64_t>(&f.value)) {
            if (t.kind == WireType::real) return Val::of(double(*i));
            return Val::of_int(*i, t.bits + !t.sign <= 32 ? TypeId::int4 : TypeId::int8);
        }
        if (const auto* x = std::get_if<double>(&f.value)) return Val::of(*x);
        if (const auto* s = std::get_if<std::string>(&f.value)) return Val::of_text(*s);
        return Val();
    }
    Expected<Val> text(const lw::AnyVal& v, const Path& path)
    {
        const auto s = lw::as_string_ref(v, nullptr).view();
        LOGOS_TRY_VOID(spend(s.size(), path));
        if (!verify_utf8(s)) return bad(path, "a text that is not UTF-8, or has a zero byte");
        return Val::of_text(std::string(s));
    }
    Expected<Val> octets(const lw::AnyVal& v, const Path& path)
    {
        const auto* a = reinterpret_cast<const lw::ArrayU8*>(v.resolve());
        LOGOS_TRY_VOID(spend(a->size(), path));
        std::string s;
        if (a->size()) s.assign(reinterpret_cast<const char*>(const_cast<lw::ArrayU8*>(a)->slot(0)), a->size());
        return scalar(Value::of_text(TypeId::bytea, s), SqlType{TypeId::bytea});
    }
    template <class Get>
    Expected<Val> array(const lw::ArrayRef& a, const Path& path, Get&& get)
    {
        auto* o = new ArrayO;
        Val r = Val::of(VT::array, o);
        LOGOS_TRY_VOID(spend(a.size() * 8, path));
        for (uint64_t i = 0; i < a.size(); i++) {
            LOGOS_TRY(auto x, get(a.get(i), item_path(path, i)));
            o->v.push_back(std::move(x));
        }
        return r;
    }
    template <class Get>
    Expected<Val> map(const lw::AnyVal& v, const Path& path, Get&& get)
    {
        std::vector<std::pair<std::string, lw::AnyVal>> all;
        lw::as_map(v, nullptr).for_each([&](std::string_view k, lw::AnyVal x) { all.emplace_back(k, x); });
        std::ranges::sort(all, {}, &std::pair<std::string, lw::AnyVal>::first);   // a map of Writ has no order of its own
        return fields(all, path, get);
    }
    template <class Get>
    Expected<Val> fields(const std::vector<std::pair<std::string, lw::AnyVal>>& all, const Path& path, Get&& get)
    {
        auto* d = new DocO;
        Val r = Val::of(VT::doc, d);
        auto s = std::make_shared<Shape>();
        for (const auto& [k, x]: all) {
            LOGOS_TRY_VOID(spend(k.size() + 8, path));
            if (!verify_utf8(k)) return bad(path, "a name that is not UTF-8, or has a zero byte");
            LOGOS_TRY(auto y, get(x, field_path(path, k)));
            s->names.push_back(k);
            d->v.push_back(std::move(y));
        }
        d->shape = std::move(s);
        return r;
    }
    Expected<Val> any(const lw::AnyVal& v, const Path& path)
    {
        if (stack_too_deep()) return stack_depth_error();
        if (v.is_null()) return Val();
        LOGOS_TRY_VOID(spend(8, path));
        const lw::Object o(v, nullptr);
        const auto each = [&](const lw::AnyVal& x, const Path& p) { return any(x, p); };
        if (const auto b = o.as_bool()) return Val::of(*b);
        if (o.is_int()) {
            if (const auto i = o.as_i64()) return Val::of_literal(*i);
            return big(*o.as_u64());
        }
        if (o.is_float()) return Val::of(o.as_f64().value_or(0));
        if (o.is_string()) return text(v, path);
        if (lw::is_ref_of(v, tc::ARRAY_U8)) return octets(v, path);
        if (lw::is_ref_of(v, tc::DECIMAL)) {
            const auto* d = reinterpret_cast<const lw::Decimal*>(v.resolve());
            std::string s = std::format("{}{}e-{}", d->is_neg() ? "-" : "", d->coefficient(), d->scale());
            TextPool pool;
            auto n = Numeric::parse(s, pool);
            if (!n) return bad(path, "a decimal that is no number");
            return scalar(Value::of_numeric(*n), SqlType{TypeId::numeric});
        }
        if (o.is_array()) return array(lw::as_array_ref(v, nullptr), path, each);
        if (o.is_map()) return map(v, path, each);
        if (o.is_tiny_map()) {
            const auto m = lw::as_tinymap_ref(v, nullptr);
            if (const auto s = d_.by_code.find(m.schema_type_code()); s != d_.by_code.end()) return document(d_.schemas[size_t(s->second)], m, path);
            std::vector<std::pair<std::string, lw::AnyVal>> all;
            for (uint8_t k = 0; k < 52; k++) if (m.has_key(k)) all.emplace_back(std::to_string(k), m.get(k));
            return fields(all, path, each);
        }
        return bad(path, "a value of a kind that is not known here");
    }
};

}

Ref ref_of(std::string_view actor, uint64_t mark)
{
    Ref r{};
    size_t n = 0;
    for (const char c: actor) {
        if (c == '-' || n == 32) continue;
        r[n / 2] = uint8_t(r[n / 2] << 4 | (c <= '9' ? c - '0' : c - 'a' + 10));
        n++;
    }
    for (size_t i = 0; i < 8; i++) {
        r[16 + i] = uint8_t(mark >> (56 - 8 * i));
        r[24 + i] = uint8_t(ActorOfReeve >> (56 - 8 * i));
    }
    return r;
}

std::optional<ActorRef> actor_in(std::span<const uint8_t> ref)
{
    if (ref.size() != 32) return std::nullopt;
    const auto word = [&](size_t at) {
        uint64_t x = 0;
        for (size_t i = 0; i < 8; i++) x = x << 8 | ref[at + i];
        return x;
    };
    if (word(24) != ActorOfReeve) return std::nullopt;
    ActorRef r{{}, word(16)};
    for (size_t i = 0; i < 16; i++) r.id += std::format("{}{:02x}", i == 4 || i == 6 || i == 8 || i == 10 ? "-" : "", ref[i]);
    return r;
}

Expected<Image> Wire::command(const Val& argument) const
{
    Writer w(d_, who_, mark_, objects_, m_.inputs);
    LOGOS_TRY_VOID(w.begin());
    if (argument.null()) return w.image(w.schema(m_.command, DocO{}, {}));
    if (!argument.is(VT::doc) && !argument.is(VT::draft)) {
        const std::string first = !m_.command.fields.empty() ? m_.command.fields[0].name : !m_.inputs.empty() ? m_.inputs[0].name : std::string();
        return fail("42804", std::format("{}: {}, a document expected", who_, kind_of(argument)), std::format("`{}(@{{{}}})`", who_, first.empty() ? "" : first + ": .."));
    }
    return w.image(w.schema(m_.command, argument.as<DocO>(), {}));
}

Expected<std::vector<ServiceMessages>> Wire::inputs(const Val& argument, const std::function<Expected<void>()>& poll) const
{
    std::vector<ServiceMessages> all;
    const DocO none{};
    const auto& d = argument.null() ? none : argument.as<DocO>();     // command() has seen it
    size_t bytes = 0;
    for (const auto& c: m_.inputs) {
        const int k = d.shape ? d.shape->find(c.name) : -1;
        const auto expected = [&] { return std::format("a stream of {} expected", d_.shown(c.type)); };
        if (k < 0) {
            const auto near = d.shape ? nearest(c.name, d.shape->names) : std::string();
            return fail("42703", std::format("{}: {}: missing, {}", who_, c.name, expected()),
                        near.empty() || m_.command.field(near) || std::ranges::contains(m_.inputs, near, &service::Channel::name) ? "an empty array, `@[]`, is an empty stream" : std::format("the document has `{}`", near));
        }
        const Val& v = d.v[size_t(k)];
        if (!v.is(VT::array)) {
            return fail("42804", std::format("{}: {}: {}, {}", who_, c.name, kind_of(v), expected()), v.is(VT::stream) ? "`rows(s)` is an array of all that comes" : "it is an array or a query");
        }
        auto& to = all.emplace_back();
        const auto& from = v.as<ArrayO>();
        const Path root;
        const Path here = field_path(root, c.name);
        for (size_t i = 0; i < from.v.size(); i++) {
            if ((i & 255) == 255) { LOGOS_TRY_VOID(poll()); }
            Writer w(d_, who_, mark_, objects_);
            LOGOS_TRY_VOID(w.begin());
            LOGOS_TRY(const auto image, w.image(w.put(c.type, element(from, i, c.type), item_path(here, i))));
            if ((bytes += image.size()) > MostInputs) return fail("54000", std::format("{}: more than {} MiB for its streams", who_, MostInputs >> 20), "give it a part at a time, in calls of their own");
            to.add(image);
        }
    }
    return all;
}

Expected<Val> Wire::message(std::span<const uint8_t> image, size_t n, WireShapes& shapes) const
{
    const auto& c = m_.outputs.at(0);
    Reader r(d_, who_, mark_, objects_, image, &shapes);
    const Path root;
    const Path here = field_path(root, c.name);
    LOGOS_TRY(const auto is, r.root());
    return r.get(c.type, is, item_path(here, n));
}

Expected<Image> Wire::message(const Val& v, size_t n) const
{
    const auto& c = m_.outputs.at(0);
    Writer w(d_, who_, mark_, objects_);
    LOGOS_TRY_VOID(w.begin());
    const Path root;
    const Path here = field_path(root, c.name);
    return w.image(w.put(c.type, v, item_path(here, n)));
}

Expected<Val> Wire::argument(std::span<const uint8_t> image, const std::vector<ServiceMessages>& inputs) const
{
    Reader r(d_, who_, mark_, objects_, image, nullptr, true);
    LOGOS_TRY(const auto root, r.root());
    const auto m = lw::as_tinymap_ref(root, nullptr);
    if (m.is_null() || m.schema_type_code() != m_.command.code) return r.bad({}, "another command");
    LOGOS_TRY(auto v, r.document(m_.command, m, {}));
    if (inputs.empty()) return v;
    auto& d = v.as<DocO>();
    auto shape = std::make_shared<Shape>(*d.shape);
    WireShapes shapes;
    for (size_t k = 0; k < inputs.size(); k++) {
        const auto& c = m_.inputs[k];
        auto* a = new ArrayO;
        Val all = Val::of(VT::array, a);
        const Path top;
        const Path here = field_path(top, c.name);
        for (size_t i = 0; i < inputs[k].size(); i++) {
            Reader x(d_, who_, mark_, objects_, inputs[k][i], &shapes, true);
            LOGOS_TRY(const auto is, x.root());
            LOGOS_TRY(auto one, x.get(c.type, is, item_path(here, i)));
            a->v.push_back(std::move(one));
        }
        shape->names.push_back(c.name);
        d.v.push_back(std::move(all));
    }
    d.shape = std::move(shape);
    return v;
}

Expected<Image> Wire::reply(const Val& v) const
{
    Writer w(d_, who_, mark_, objects_);
    LOGOS_TRY_VOID(w.begin());
    if (m_.result.kind == WireType::result) return w.image(w.outcome(m_.result, 0, v, {}));
    if (m_.result.kind == WireType::unit) return w.image(lw::AnyVal{});     // what a stub's last statement gives is nobody's
    return w.image(w.put(m_.result, v, {}));
}

Expected<Image> Wire::refusal(const std::string& kind, const Val& data) const
{
    Writer w(d_, who_, mark_, objects_);
    LOGOS_TRY_VOID(w.begin());
    const WireType& e = m_.result.args.at(1);
    if (e.kind == WireType::sum) {
        LOGOS_TRY(const auto x, w.variant(d_.sums[size_t(e.of)], kind, data, {}));
        return w.image(w.outcome(1, x));
    }
    return w.image(w.outcome(m_.result, 1, data, {}));
}

bool Wire::fails() const noexcept
{
    return refuses() && m_.result.args[1].kind == WireType::schema && d_.schemas[size_t(m_.result.args[1].of)].name == ErrorSchema;
}

Expected<Image> Wire::failure(const Error& e, bool partly) const
{
    LOGOS_TRY(const auto v, error_value(e));
    const auto& is = v.as<DocO>();
    const auto& s = d_.schemas[size_t(m_.result.args[1].of)];
    auto* d = new DocO;
    const Val doc = Val::of(VT::doc, d);
    auto shape = std::make_shared<Shape>();
    for (const auto& f: s.fields) {
        const int k = is.shape->find(f.name);
        shape->names.push_back(f.name);
        d->v.push_back(k >= 0 ? is.v[size_t(k)] : Val());
        if (f.name == "sqlstate") d->v.back() = Val::of_text(has_sqlstate(e) ? sqlstate(e) : "XX000");
        if (f.name == "partly") d->v.back() = Val::of(partly);
    }
    d->shape = std::move(shape);
    Writer w(d_, who_, mark_, objects_);
    LOGOS_TRY_VOID(w.begin());
    return w.image(w.outcome(m_.result, 1, doc, {}));
}

namespace {

// The error of a module in another database, as it was there.
Unexpected as_there(const std::string& who, const DocO& d)
{
    const auto field = [&](std::string_view name) {
        const int k = d.shape->find(name);
        return k >= 0 ? d.v[size_t(k)] : Val();
    };
    const auto text = [&](std::string_view name) {
        const Val v = field(name);
        return v.is(VT::text) ? v.text() : std::string();
    };
    std::string kind = text("kind");
    Val data = field("data");
    // They speak of the way to a service, and here of the other side's.
    static constexpr std::array Ways{"unavailable", "no_answer", "bad_answer"};
    if (kind.empty() || std::ranges::contains(Ways, kind)) {
        kind = "service_error";
        auto* all = new DocO(d);
        all->refs = 0;
        data = Val::of(VT::doc, all);
    }
    return raised_there(kind, std::format("{}: {}", who, text("message")), data, text("detail"), text("hint"));
}

}

Expected<Val> Wire::answer(std::span<const uint8_t> image, bool* refused) const
{
    Reader r(d_, who_, mark_, objects_, image);
    LOGOS_TRY(const auto root, r.root());
    LOGOS_TRY(auto v, r.get(m_.result, root, {}));
    if (m_.result.kind != WireType::result) return v;
    const auto& d = v.as<DocO>();
    if (d.shape->names[0] == Ok) return d.v[0];
    std::string kind = "service_error";
    Val data = d.v[0];
    if (fails()) {
        const auto& e = data.as<DocO>();
        const int k = e.shape->find("partly");
        if (refused) *refused = k < 0 || !(e.v[size_t(k)].is(VT::boolean) && e.v[size_t(k)].b());
        return as_there(who_, e);
    }
    if (refused) *refused = true;
    if (m_.result.args[1].kind == WireType::sum) {
        const Val sum = data;
        kind = sum.as<DocO>().shape->names[0];
        data = sum.as<DocO>().v[0];
    }
    std::string said;
    if (data.is(VT::text)) said = data.text();
    else if (data.is(VT::doc)) {
        const int k = data.as<DocO>().shape->find("message");
        if (k >= 0 && data.as<DocO>().v[size_t(k)].is(VT::text)) said = data.as<DocO>().v[size_t(k)].text();
    }
    return raised(kind, std::format("{}: {}", who_, said.empty() ? kind : said), data);
}

}
