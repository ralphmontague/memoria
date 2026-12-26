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

#include "row_env.hpp"

#include <memoria/sql/errors.hpp>
#include <memoria/sql/types.hpp>

#include <format>

namespace memoria::sql {

namespace lw = logos::writ;
namespace l4ir = ir::l4;

std::string RowEnv::value_text(uint32_t v) const
{
    if (v >= values.size()) return std::format("v{}?", v);
    auto t = format(values[v]);
    return t ? "'" + *t + "'" : std::string("NULL");
}

std::string RowEnv::table_name(uint32_t t) const
{
    if (t >= tables.size() || !tables[t]) return std::format("t{}?", t);
    return tables[t]->name;
}

Expected<void> verify_l4(const lw::WritCtr& doc)
{
    auto r = l4ir::Result::Ref::view(doc.root_object());
    if (!r) return sql_error("XX000", "L4: the document's root is no Result");
    return l4::verify(*r);
}

l4::Names l4_names(const RowEnv& env)
{
    l4::Names n;
    n.value = [&](uint32_t v) { return env.value_text(v); };
    n.table = [&](uint32_t t) { return env.table_name(t); };
    n.ufn = [&](uint32_t f) { return f < env.functions.size() && env.functions[f] ? env.functions[f]->name : std::format("ufn{}", f); };
    return n;
}

std::string l4_text(const lw::WritCtr& doc, const RowEnv& env)
{
    auto r = l4ir::Result::Ref::view(doc.root_object());
    if (!r) return "?\n";
    return l4::print(*r, l4_names(env));
}

}   // namespace memoria::sql
