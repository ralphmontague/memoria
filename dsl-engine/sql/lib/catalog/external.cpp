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

// External relations as the catalog has them (the row engine reads them: exec/external.cpp).

#include "functions.hpp"
#include "../types/temporal_cells.hpp"

#include <memoria/core/datatypes/catalog.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/tables/relation.hpp>

#include <format>
#include <optional>

namespace memoria::sql {

namespace {

// The SQL type of a column of the table model; nullopt: not readable.
std::optional<SqlType> sql_type_of(const tables::ColType& t)
{
    if (t.kind() == tables::TypeKind::any) {
        return SqlType{TypeId::text};   // bytes as their hex text (\x...)
    }
    if (!t.is_scalar()) {
        return std::nullopt;
    }
    const auto* dt = &t.datatype();
    if (dt == &datatype_of<BigInt>()) return SqlType{TypeId::int8};
    if (dt == &datatype_of<Integer>()) return SqlType{TypeId::int4};
    if (dt == &datatype_of<SmallInt>()) return SqlType{TypeId::int2};
    if (dt == &datatype_of<Boolean>()) return SqlType{TypeId::boolean};
    if (auto t = temporal_type_of(*dt)) return SqlType{*t};   // C18
    if (dt == &datatype_of<Double>()) return SqlType{TypeId::float8};
    if (dt == &datatype_of<Varchar>()) return SqlType{TypeId::text};
    return std::nullopt;
}

}   // namespace

Expected<std::shared_ptr<External>> make_external(std::string name, std::shared_ptr<const tables::Relation> rel)
{
    auto e = std::make_shared<External>();
    e->name = std::move(name);
    const auto& schema = rel->schema();
    for (const auto& c: schema.columns) {
        auto t = sql_type_of(c.type);
        if (!t) {
            return sql_error("0A000", std::format("column \"{}\" of relation \"{}\" is of type {}, which SQL does not read",
                                                  c.name, e->name, c.type.to_string()));
        }
        e->types.push_back(*t);
        e->cols.push_back(c.name);
    }
    if (rel->patterns().empty()) {
        return sql_error("0A000", std::format("relation \"{}\" has no access pattern", e->name));
    }
    e->rel = std::move(rel);
    return e;
}

int32_t scan_pattern_of(const External& e)
{
    int32_t best = -1;
    const auto ps = e.rel->patterns();
    for (size_t i = 0; i < ps.size(); i++) {
        if (ps[i].eq.empty() && (best < 0 || ps[i].cost < ps[size_t(best)].cost)) best = int32_t(i);
    }
    return best;
}

}   // namespace memoria::sql
