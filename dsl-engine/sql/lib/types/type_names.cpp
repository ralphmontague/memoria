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

// A type's or a domain's name looked up in a scope (TypeScope): PostgreSQL's type names and their aliases.

#include "sql_types.hpp"

namespace memoria::sql {

Expected<SqlType> type_named(const ast::TypeName& t, const TypeScope* scope)
{
    if (!t.collation.empty()) {
        // G15: COLLATE of a column's or a domain's type.
        ast::TypeName bare = t;
        bare.collation.clear();
        LOGOS_TRY(auto ty, type_named(bare, scope));
        auto at = [&](Expected<SqlType> r) -> Expected<SqlType> {
            if (!r && t.coll_pos) return Unexpected(with_position(std::move(r.error()), uint32_t(t.coll_pos)));
            return r;
        };
        if (!collatable(ty)) return at(sql_error("42804", std::format("collations are not supported by type {}", type_name(ty))));
        auto c = collation_named(t.collation, scope);
        if (!c) return at(Unexpected(std::move(c.error())));
        ty.coll = *c;
        return ty;
    }
    // H-R6: a time's, a timestamp's, an interval's precision past 6 is 6
    // (PostgreSQL's anytime_typmod_check, intervaltypmodin; their WARNING is
    // not given here).
    int32_t m1 = t.m1;
    if (m1 > 6 && (t.name.starts_with("time") || t.name.starts_with("interval"))) m1 = 6;
    auto type = type_of_name(t.name, m1, t.m2);
    if (!type && scope) {
        // A user type: "schema.name" as the grammar writes a qualified one; its array.
        std::string_view n = t.name;
        const bool array = n.ends_with("[]");
        if (array) n.remove_suffix(2);
        std::string_view schema;
        if (const auto dot = n.find('.'); dot != std::string_view::npos) {
            schema = n.substr(0, dot);
            n = n.substr(dot + 1);
        }
        if (auto u = scope->user_type(schema, n)) {
            type = array ? SqlType::array_of(*u) : *u;
        }
    }
    if (!type) {
        auto m = std::format("type \"{}\" does not exist", t.name);
        return t.pos ? sql_error_at("42704", std::move(m), uint32_t(t.pos)) : sql_error("42704", std::move(m));
    }
    const TypeId base = type->id == TypeId::array ? type->elem : type->id;
    if (base == TypeId::numeric && t.m1 >= 0) {
        // numerictypmodin's checks.
        if (t.m1 < 1 || t.m1 > Numeric::MAX_PRECISION) {
            return sql_error("22023", std::format("NUMERIC precision {} must be between 1 and {}", t.m1,
                                                  Numeric::MAX_PRECISION));
        }
        if (t.m2 != ast::NoMod && (t.m2 < Numeric::MIN_SCALE || t.m2 > Numeric::MAX_SCALE)) {
            return sql_error("22023", std::format("NUMERIC scale {} must be between {} and {}", t.m2,
                                                  Numeric::MIN_SCALE, Numeric::MAX_SCALE));
        }
    }
    if (is_bitstring(base) && t.m1 != -1 && t.m1 != ast::NoMod) {
        // anybit_typmodin's (MaxAttrSize * BITS_PER_BYTE).
        const char* name = base == TypeId::bit ? "bit" : "varbit";
        if (t.m1 < 1) return sql_error("22023", std::format("length for type {} must be at least 1", name));
        if (t.m1 > 83886080) return sql_error("22023", std::format("length for type {} cannot exceed 83886080", name));
    }
    if ((base == TypeId::varchar || base == TypeId::bpchar) && t.m1 >= 0) {
        // anychar_typmodin's.
        const char* name = base == TypeId::varchar ? "varchar" : "char";
        if (t.m1 < 1) return sql_error("22023", std::format("length for type {} must be at least 1", name));
        if (t.m1 > 10485760) {
            return sql_error("22023", std::format("length for type {} cannot exceed 10485760", name));
        }
    }
    return *type;
}

std::shared_ptr<const UserType> domain_named(const ast::TypeName& t, const TypeScope* scope)
{
    if (!scope || t.name.ends_with("[]") || type_of_name(t.name, t.m1, t.m2)) return nullptr;
    std::string_view n = t.name, schema;
    if (const auto dot = n.find('.'); dot != std::string_view::npos) {
        schema = n.substr(0, dot);
        n = n.substr(dot + 1);
    }
    auto u = scope->user_type_def(schema, n);
    return u && u->kind == 'd' ? u : nullptr;
}

// G15: a collation by its name: pg_catalog's (the built-ins), then a user
// one's by the scope (its schema's, or the search path's).
Expected<uint16_t> collation_named(std::string_view name, const TypeScope* scope)
{
    std::string_view schema, n = name;
    if (const auto dot = name.find('.'); dot != std::string_view::npos) {
        schema = name.substr(0, dot);
        n = name.substr(dot + 1);
    }
    if (schema.empty() || schema == "pg_catalog") {
        if (auto c = builtin_collation(n)) return *c;
    }
    if (scope && schema != "pg_catalog") {
        if (auto c = scope->user_collation(schema, n)) return *c;
    }
    return sql_error("42704", std::format("collation \"{}\" for encoding \"UTF8\" does not exist", name));
}

}   // namespace memoria::sql
