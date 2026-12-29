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

#include "interface.hpp"

#include "../types/sql_types.hpp"

#include <memoria/core/tools/writ_documents.hpp>
#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace memoria::sql::service {

namespace {

namespace lw = logos::writ;

Unexpected bad(std::string_view what)
{
    return sql_error("HV000", std::format("the description of the service cannot be read: {}", what));
}

using Numbered = std::unordered_map<std::string, int>;

// A code is a category of 16 bits and a variant of 48. Logos's commands have 9.
constexpr uint64_t VariantMask = (uint64_t(1) << 48) - 1, Commands = uint64_t(9) << 48, Hashed = uint64_t(0x5245) << 48;

uint64_t hashed(std::string_view path) noexcept
{
    uint64_t h = 0xcbf29ce484222325;
    for (const char c: path) h = (h ^ uint8_t(c)) * 0x100000001b3;
    return h & VariantMask;
}

// The names of types as Logos writes them, lifetimes left out.
class TypeNames {
public:
    TypeNames(const Numbered& schemas, const Numbered& sums): schemas_(schemas), sums_(sums) {}
    Expected<Type> read(std::string_view s)
    {
        s_ = s;
        i_ = 0;
        LOGOS_TRY(auto t, type(0));
        ws();
        if (i_ != s_.size()) return unknown();
        return t;
    }

private:
    const Numbered& schemas_;
    const Numbered& sums_;
    std::string_view s_;
    size_t i_{};

    Unexpected unknown() const { return bad(std::format("the type `{}` is not known", s_)); }
    void ws() { while (i_ < s_.size() && s_[i_] == ' ') i_++; }
    bool eat(std::string_view t)
    {
        ws();
        if (!s_.substr(i_).starts_with(t)) return false;
        i_ += t.size();
        return true;
    }
    std::string_view ident()
    {
        ws();
        const size_t from = i_;
        // Reeve's names may have other letters than ASCII's.
        while (i_ < s_.size() && (std::isalnum(uint8_t(s_[i_])) || s_[i_] == '_' || s_[i_] == '.' || (uint8_t(s_[i_]) & 0x80))) i_++;
        return s_.substr(from, i_ - from);
    }
    void lifetime()
    {
        if (eat("'")) ident();
    }
    Expected<Type> type(int depth)
    {
        if (depth > 32) return unknown();
        if (eat("()")) return Type{};
        if (eat("&")) {
            lifetime();
            if (eat("[")) {
                if (ident() != "u8" || !eat("]")) return unknown();
                return Type{.kind = Type::bytes};
            }
            if (ident() != "str") return unknown();
            return Type{.kind = Type::text};
        }
        ws();
        const size_t begin = i_;
        const std::string name(ident());
        if (name.empty()) return unknown();
        std::vector<Type> args;
        if (eat("<")) {
            if (name == "logos.lang.idl.Ref") {
                if (!eat("dyn ")) return unknown();
                Type t{.kind = Type::ref};
                const size_t from = i_;
                for (int open = 1; i_ < s_.size(); i_++) {
                    if (s_[i_] == '<') open++;
                    if (s_[i_] == '>' && --open == 0) break;
                }
                t.name = s_.substr(from, i_ - from);
                if (t.name.empty() || !eat(">")) return unknown();
                return t;
            }
            do {
                LOGOS_TRY(auto a, type(depth + 1));
                args.push_back(std::move(a));
            } while (eat(","));
            if (!eat(">")) return unknown();
        }
        return named(name, s_.substr(begin, i_ - begin), std::move(args));
    }
    // `whole`: with its arguments, as a schema of a generic one is named.
    Expected<Type> named(const std::string& name, std::string_view whole, std::vector<Type> args) const
    {
        struct Number { std::string_view name; Type::Kind kind; uint8_t bits; bool sign; };
        static constexpr std::array Numbers{
            Number{"i8", Type::integer, 8, true}, Number{"i16", Type::integer, 16, true}, Number{"i32", Type::integer, 32, true},
            Number{"i64", Type::integer, 64, true}, Number{"isize", Type::integer, 64, true}, Number{"u8", Type::integer, 8, false},
            Number{"u16", Type::integer, 16, false}, Number{"u32", Type::integer, 32, false}, Number{"u64", Type::integer, 64, false},
            Number{"usize", Type::integer, 64, false}, Number{"f32", Type::real, 32, true}, Number{"f64", Type::real, 64, true}};
        struct Generic { std::string_view name; Type::Kind kind; size_t args; };
        static constexpr std::array Generics{
            Generic{"logos.lang.option.Option", Type::option, 1}, Generic{"logos.lang.result.Result", Type::result, 2},
            Generic{"logos.lang.writ.wmap.WSeq", Type::seq, 1}, Generic{"logos.lang.writ.wmap.WDict", Type::dict, 1}};
        if (args.empty()) {
            if (name == "bool") return Type{.kind = Type::boolean};
            if (name == "logos.mem.string.String") return Type{.kind = Type::text};
            if (name == "logos.lang.writ.anyval.WAny") return Type{.kind = Type::any};
            for (const auto& n: Numbers) if (n.name == name) return Type{.kind = n.kind, .bits = n.bits, .sign = n.sign};
        }
        for (const auto& g: Generics) {
            if (g.name == name && g.args == args.size()) return Type{.kind = g.kind, .args = std::move(args)};
        }
        if (name == "logos.mem.writ.el_ir.WRef" && args.size() == 1) return std::move(args[0]);   // on the wire the node itself
        const std::string of(whole);
        if (const auto i = schemas_.find(of); i != schemas_.end()) return Type{.kind = Type::schema, .of = i->second};
        if (const auto i = sums_.find(of); i != sums_.end()) return Type{.kind = Type::sum, .of = i->second};
        return unknown();
    }
};

// The document comes from outside, and one node of it can stand in many places: what is made of it is
// bounded by its size, and nothing is looked for by going through all of them.
class Reader {
public:
    explicit Reader(size_t bytes): left_(bytes * 16 + (64 << 10)) {}

    Expected<DescriptionP> read(const lw::AnyVal& root)
    {
        const auto r = lw::as_tinymap_ref(root, nullptr);
        if (r.is_null()) return bad("it is no description");
        if (const auto v = number(r.get(0)); v != 1) return bad(v ? std::format("its version is {}, and 1 is known here", *v) : "it has no version");
        // The names first: a type may name a schema that comes after it.
        const auto schemas = lw::as_array_ref(r.get(2), nullptr), sums = lw::as_array_ref(r.get(3), nullptr);
        for (uint64_t i = 0; i < schemas.size(); i++) {
            LOGOS_TRY(auto name, name_of(schemas.get(i), "a schema"));
            if (!schemas_.emplace(name, int(i)).second) return bad(std::format("the schema `{}` is there twice", name));
            d_->schemas.push_back({std::move(name), 0, {}});
        }
        for (uint64_t i = 0; i < sums.size(); i++) {
            LOGOS_TRY(auto name, name_of(sums.get(i), "an enum"));
            if (!sums_.emplace(name, int(i)).second) return bad(std::format("the enum `{}` is there twice", name));
            d_->sums.push_back({std::move(name), {}, {}});
        }
        for (uint64_t i = 0; i < schemas.size(); i++) {
            auto& s = d_->schemas[i];
            LOGOS_TRY_VOID(schema(map(schemas.get(i)).get(1), s));
            d_->by_code.emplace(s.code, int(i));
        }
        for (uint64_t i = 0; i < sums.size(); i++) { LOGOS_TRY_VOID(sum(map(sums.get(i)), d_->sums[i])); }
        const auto all = lw::as_array_ref(r.get(1), nullptr);
        std::unordered_set<std::string> names;
        for (uint64_t i = 0; i < all.size(); i++) { LOGOS_TRY_VOID(interface(all.get(i), names)); }
        if (d_->interfaces.empty()) return bad("it has no interface");
        for (auto& i: d_->interfaces) {
            for (auto& m: i.methods) {
                std::vector<bool> seen(d_->schemas.size());
                m.gives = has_ref(m.result, seen);
                for (const auto& c: m.outputs) m.gives |= has_ref(c.type, seen);
            }
        }
        return DescriptionP(std::move(d_));
    }

private:
    std::shared_ptr<Description> d_ = std::make_shared<Description>();
    Numbered schemas_, sums_;
    TypeNames types_{schemas_, sums_};
    size_t left_;

    // `seen`: the schemas that have been looked at.
    bool has_ref(const Type& t, std::vector<bool>& seen) const
    {
        const auto in = [&](int schema) {
            if (seen[size_t(schema)]) return false;
            seen[size_t(schema)] = true;
            return std::ranges::any_of(d_->schemas[size_t(schema)].fields, [&](const Field& f) { return has_ref(f.type, seen); });
        };
        if (t.kind == Type::ref) return true;
        if (t.kind == Type::schema) return in(t.of);
        if (t.kind == Type::sum) return std::ranges::any_of(d_->sums[size_t(t.of)].variants, [&](const Variant& v) { return in(v.schema); });
        return std::ranges::any_of(t.args, [&](const Type& x) { return has_ref(x, seen); });
    }

    static lw::TinyMapRef map(const lw::AnyVal& v) { return lw::as_tinymap_ref(v, nullptr); }
    static std::optional<uint64_t> number(const lw::AnyVal& v) { return lw::Object(v, nullptr).as_u64(); }
    Expected<std::string> text(const lw::AnyVal& v)
    {
        const auto s = lw::as_string_ref(v, nullptr).view();
        if (s.size() + 32 > left_) return bad("one part of it stands in too many places");
        left_ -= s.size() + 32;
        return std::string(s);
    }
    Expected<std::string> short_text(const lw::AnyVal& v)
    {
        LOGOS_TRY(auto s, text(v));
        if (s.size() > MostName) return bad(std::format("a name in it has {} bytes, and {} are the most", s.size(), MostName));
        return s;
    }
    Expected<Type> type(const lw::AnyVal& v)
    {
        LOGOS_TRY(const auto s, short_text(v));
        return types_.read(s);
    }
    Expected<std::string> name_of(const lw::AnyVal& v, std::string_view what)
    {
        if (map(v).is_null()) return bad(std::format("{} has no name", what));
        LOGOS_TRY(auto s, short_text(map(v).get(0)));
        if (s.empty()) return bad(std::format("{} has no name", what));
        return s;
    }
    Expected<void> schema(const lw::AnyVal& v, Schema& to)
    {
        const auto m = map(v);
        const auto code = m.is_null() ? std::nullopt : number(m.get(0));
        if (!code || !*code) return bad(std::format("`{}` has no code", to.name));
        to.code = *code;
        const auto fields = lw::as_array_ref(m.get(1), nullptr);
        uint64_t keys = 0;
        for (uint64_t i = 0; i < fields.size(); i++) {
            LOGOS_TRY(auto name, name_of(fields.get(i), std::format("a field of `{}`", to.name)));
            const auto f = map(fields.get(i));
            const auto key = number(f.get(1)), presence = number(f.get(2));
            if (!key || *key >= 52 || !presence || *presence > uint64_t(Presence::retired)) return bad(std::format("the field `{}.{}` is not as fields are", to.name, name));
            if (keys >> *key & 1 || to.field(name)) return bad(std::format("the field `{}.{}` is there twice", to.name, name));
            keys |= uint64_t(1) << *key;
            if (Presence(*presence) == Presence::retired) continue;
            Field x{std::move(name), uint8_t(*key), Presence(*presence), {}, {}};
            LOGOS_TRY(x.type, type(f.get(3)));
            if (x.type.kind == Type::unit) return bad(std::format("the field `{}.{}` has no type", to.name, x.name));
            const lw::Object d(f.get(6), nullptr);
            if (const auto b = d.as_bool()) x.value = *b;
            else if (const auto n = d.as_i64()) x.value = *n;
            else if (d.is_float()) x.value = d.as_f64().value_or(0);
            else if (d.is_string()) { LOGOS_TRY(x.value, text(f.get(6))); }
            else if (x.presence == Presence::by_default) return bad(std::format("the field `{}.{}` has no default", to.name, x.name));
            to.fields.push_back(std::move(x));
        }
        return {};
    }
    Expected<void> sum(const lw::TinyMapRef& m, Sum& to)
    {
        const auto variants = lw::as_array_ref(m.get(2), nullptr);
        std::unordered_set<std::string> names;
        for (uint64_t i = 0; i < variants.size(); i++) {
            LOGOS_TRY(auto name, name_of(variants.get(i), std::format("a variant of `{}`", to.name)));
            const auto v = map(variants.get(i));
            LOGOS_TRY(const auto of, short_text(v.get(1)));
            const auto s = schemas_.find(of);
            const auto code = number(v.get(2));
            if (s == schemas_.end() || code != d_->schemas[size_t(s->second)].code) return bad(std::format("the variant `{}.{}` has no schema", to.name, name));
            if (!names.insert(name).second || !to.by_code.emplace(*code, int(i)).second) return bad(std::format("the variant `{}.{}` is there twice", to.name, name));
            to.variants.push_back({std::move(name), s->second, *code});
        }
        if (to.variants.empty()) return bad(std::format("the enum `{}` has no variants", to.name));
        return {};
    }
    Expected<std::vector<Channel>> channels(const lw::AnyVal& v, const std::string& of)
    {
        std::vector<Channel> r;
        const auto all = lw::as_array_ref(v, nullptr);
        for (uint64_t i = 0; i < all.size(); i++) {
            LOGOS_TRY(auto name, name_of(all.get(i), std::format("a channel of `{}`", of)));
            LOGOS_TRY(auto t, type(map(all.get(i)).get(1)));
            r.push_back({std::move(name), std::move(t)});
        }
        return r;
    }
    Expected<void> interface(const lw::AnyVal& v, std::unordered_set<std::string>& there)
    {
        Interface to;
        LOGOS_TRY(to.name, name_of(v, "an interface"));
        if (!there.insert(to.name).second) return bad(std::format("the interface `{}` is there twice", to.name));
        const auto methods = lw::as_array_ref(map(v).get(1), nullptr);
        std::unordered_set<std::string> names;
        for (uint64_t i = 0; i < methods.size(); i++) {
            Method x;
            LOGOS_TRY(x.name, name_of(methods.get(i), std::format("a method of `{}`", to.name)));
            const auto m = map(methods.get(i));
            const std::string whole = to.name + "." + x.name;
            if (!names.insert(x.name).second) return bad(std::format("the method `{}` is there twice", whole));
            x.command.name = whole;
            LOGOS_TRY_VOID(schema(m.get(2), x.command));
            LOGOS_TRY(x.inputs, channels(m.get(3), whole));
            LOGOS_TRY(x.outputs, channels(m.get(4), whole));
            LOGOS_TRY(x.result, type(m.get(5)));
            to.methods.push_back(std::move(x));
        }
        d_->interfaces.push_back(std::move(to));
        return {};
    }
};

// The names and the keys that Reader has.
class Writer {
public:
    explicit Writer(const Description& d): d_(d) {}

    Expected<std::vector<uint8_t>> image()
    {
        LOGOS_TRY(doc_, lw::WritCtr::make(4096, lw::ArenaMode::MultiChunk));
        std::vector<lw::AnyVal> interfaces, schemas, sums;
        for (const auto& i: d_.interfaces) {
            std::vector<lw::AnyVal> methods;
            for (const auto& m: i.methods) {
                LOGOS_TRY(const auto name, text(m.name));
                LOGOS_TRY(const auto shown, text(i.name + "__" + m.name));
                LOGOS_TRY(const auto command, schema(m.command));
                LOGOS_TRY(const auto in, channels(m.inputs));
                LOGOS_TRY(const auto out, channels(m.outputs));
                LOGOS_TRY(const auto result, text(type(m.result)));
                LOGOS_TRY(const auto x, map({name, shown, command, in, out, result}));
                methods.push_back(x);
            }
            LOGOS_TRY(const auto name, text(i.name));
            LOGOS_TRY(const auto all, array(methods));
            LOGOS_TRY(const auto x, map({name, all}));
            interfaces.push_back(x);
        }
        for (const auto& s: d_.schemas) {
            LOGOS_TRY(const auto name, text(s.name));
            LOGOS_TRY(const auto is, schema(s));
            LOGOS_TRY(const auto x, map({name, is}));
            schemas.push_back(x);
        }
        for (const auto& s: d_.sums) {
            std::vector<lw::AnyVal> variants;
            for (const auto& v: s.variants) {
                LOGOS_TRY(const auto name, text(v.name));
                LOGOS_TRY(const auto of, text(d_.schemas[size_t(v.schema)].name));
                LOGOS_TRY(const auto code, number(v.code));
                LOGOS_TRY(const auto x, map({name, of, code}));
                variants.push_back(x);
            }
            LOGOS_TRY(const auto name, text(s.name));
            LOGOS_TRY(const auto category, number(s.variants.empty() ? 0 : s.variants[0].code & ~VariantMask));
            LOGOS_TRY(const auto all, array(variants));
            LOGOS_TRY(const auto x, map({name, category, all}));
            sums.push_back(x);
        }
        LOGOS_TRY(const auto version, number(1));
        LOGOS_TRY(const auto is, array(interfaces));
        LOGOS_TRY(const auto ss, array(schemas));
        std::vector<lw::AnyVal> top{version, is, ss};
        if (!sums.empty()) {
            LOGOS_TRY(const auto x, array(sums));
            top.push_back(x);
        }
        LOGOS_TRY(const auto root, map(top));
        doc_.set_root(root);
        LOGOS_TRY(const auto done, writ_image(doc_, WritImageMode::COMPACT));
        const auto bytes = writ_image_bytes(done);
        return std::vector<uint8_t>(bytes.begin(), bytes.end());
    }

private:
    const Description& d_;
    lw::WritCtr doc_;

    Expected<lw::AnyVal> text(std::string_view s) { return lw::make_str_in(doc_.arena(), s); }
    Expected<lw::AnyVal> number(uint64_t n) { return lw::box_in<uint64_t>(doc_.arena(), n, lw::tc::U64); }
    Expected<lw::AnyVal> array(const std::vector<lw::AnyVal>& all)
    {
        LOGOS_TRY(auto to, doc_.make_array(std::max<size_t>(all.size(), 1)));
        for (const auto& x: all) { LOGOS_TRY_VOID(to.push_back(x)); }
        return to.to_anyval();
    }
    // The keys from 0 on; a null has none.
    Expected<lw::AnyVal> map(const std::vector<lw::AnyVal>& all)
    {
        LOGOS_TRY(auto to, doc_.make_tiny_map_view(all.size()));
        for (size_t i = 0; i < all.size(); i++) if (!all[i].is_null()) { LOGOS_TRY_VOID(to.put(uint8_t(i), all[i])); }
        return to.to_anyval();
    }
    Expected<lw::AnyVal> channels(const std::vector<Channel>& all)
    {
        std::vector<lw::AnyVal> r;
        for (const auto& c: all) {
            LOGOS_TRY(const auto name, text(c.name));
            LOGOS_TRY(const auto of, text(type(c.type)));
            LOGOS_TRY(const auto x, map({name, of}));
            r.push_back(x);
        }
        return array(r);
    }
    Expected<lw::AnyVal> schema(const Schema& s)
    {
        std::vector<lw::AnyVal> fields;
        for (const auto& f: s.fields) {
            LOGOS_TRY(const auto name, text(f.name));
            LOGOS_TRY(const auto key, number(f.key));
            LOGOS_TRY(const auto presence, number(uint64_t(f.presence)));
            LOGOS_TRY(const auto of, text(type(f.type)));
            lw::AnyVal value;
            if (const auto* b = std::get_if<bool>(&f.value)) value = lw::AnyVal::pod(*b, uint8_t(lw::tc::WA_BOOL));
            else if (const auto* i = std::get_if<int64_t>(&f.value)) { LOGOS_TRY(value, lw::make_i64_in(doc_.arena(), *i)); }
            else if (const auto* x = std::get_if<double>(&f.value)) { LOGOS_TRY(value, lw::box_in<double>(doc_.arena(), *x, lw::tc::F64)); }
            else if (const auto* t = std::get_if<std::string>(&f.value)) { LOGOS_TRY(value, text(*t)); }
            LOGOS_TRY(const auto x, map({name, key, presence, of, {}, {}, value}));
            fields.push_back(x);
        }
        LOGOS_TRY(const auto code, number(s.code));
        LOGOS_TRY(const auto all, array(fields));
        return map({code, all});
    }
    // As TypeNames reads it.
    std::string type(const Type& t) const
    {
        switch (t.kind) {
            case Type::unit: return "()";
            case Type::boolean: return "bool";
            case Type::integer: return std::format("{}{}", t.sign ? "i" : "u", t.bits);
            case Type::real: return std::format("f{}", t.bits);
            case Type::text: return "&str";
            case Type::bytes: return "&[u8]";
            case Type::any: return "logos.lang.writ.anyval.WAny";
            case Type::ref: return "logos.lang.idl.Ref<dyn " + t.name + ">";
            case Type::option: return "logos.lang.option.Option<" + type(t.args[0]) + ">";
            case Type::result: return "logos.lang.result.Result<" + type(t.args[0]) + ", " + type(t.args[1]) + ">";
            case Type::seq: return "logos.lang.writ.wmap.WSeq<" + type(t.args[0]) + ">";
            case Type::dict: return "logos.lang.writ.wmap.WDict<" + type(t.args[0]) + ">";
            case Type::schema: return d_.schemas[size_t(t.of)].name;
            case Type::sum: return d_.sums[size_t(t.of)].name;
        }
        return {};
    }
};

template <class T>
const T* named(const std::vector<T>& all, std::string_view name) noexcept
{
    const auto i = std::ranges::find(all, name, &T::name);
    return i == all.end() ? nullptr : &*i;
}

}

const Field* Schema::field(std::string_view n) const noexcept { return named(fields, n); }
const Method* Interface::method(std::string_view n) const noexcept { return named(methods, n); }
const Interface* Description::interface(std::string_view n) const noexcept { return named(interfaces, n); }

std::string Description::shown(const Type& t) const
{
    switch (t.kind) {
        case Type::unit: return "nothing";
        case Type::boolean: return "bool";
        case Type::integer: return std::format("{}{}", t.sign ? "i" : "u", t.bits);
        case Type::real: return std::format("f{}", t.bits);
        case Type::text: return "text";
        case Type::bytes: return "bytes";
        case Type::any: return "any";
        case Type::ref: return "ref " + t.name;
        case Type::option: return shown(t.args[0]) + "?";
        case Type::result: return std::format("{} or the error {}", shown(t.args[0]), shown(t.args[1]));
        case Type::seq: return "[" + shown(t.args[0]) + "]";
        case Type::dict: return "{text: " + shown(t.args[0]) + "}";
        case Type::schema: return schemas[size_t(t.of)].name;
        case Type::sum: return sums[size_t(t.of)].name;
    }
    return {};
}

Expected<DescriptionP> read_description(std::span<const uint8_t> image)
{
    if (image.size() > MostDescription) return bad(std::format("it has {} bytes, and {} are the most", image.size(), MostDescription));
    if (image.empty() || image.size() % sizeof(uint64_t)) return bad("it is no document of Writ");
    std::vector<uint64_t> words(image.size() / sizeof(uint64_t));
    std::memcpy(words.data(), image.data(), image.size());
    const auto root = writ_image_root(words);     // checks it
    if (!root) return bad(root.error().message());
    // Of the copy above, which stays for the time of the reading.
    return Reader(image.size()).read(*root);
}

Expected<std::vector<uint8_t>> write_description(const Description& d) { return Writer(d).image(); }

uint64_t command_code(std::string_view path) noexcept
{
    const uint64_t n = hashed(path);
    return Commands | (n < 16 ? n + 16 : n);      // those below 16 are the runtime's
}
uint64_t schema_code(std::string_view path) noexcept { return Hashed | hashed(path); }

}
