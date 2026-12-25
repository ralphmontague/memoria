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

// A row engine's plan as text, every field of it by reflection: MEMORIA_SQL_PLANS's
// (scripts/sql-plans-diff.py compares two builds'). A field at its default is left out; a
// node met before is its number (^n), so what is shared shows.

#pragma once

#include "../../dsl-engine/sql/lib/exec/exec.hpp"

#include <array>
#include <format>
#include <map>
#include <memory>
#include <meta>
#include <string>
#include <type_traits>
#include <utility>

namespace memoria::sql {

class PlanText {
public:
    static std::string of(const Plan& p)
    {
        PlanText t;
        t.pointee(&p);
        return std::move(t.out_);
    }

private:
    std::string out_;
    std::map<const void*, size_t> met_;

    // The structures a plan holds; another pointer is what the statement or the catalog
    // has: its name, or that there is one.
    template <class T>
    static constexpr bool own = std::is_same_v<T, Plan> || std::is_same_v<T, BExpr> || std::is_same_v<T, GinRead> || std::is_same_v<T, PartRead> ||
                                std::is_same_v<T, JsonExprSpec> || std::is_same_v<T, JsonTableSpec> || std::is_same_v<T, JsonTablePlan>;

    template <class T> void pointee(const T* x)
    {
        if (!x) {
            out_ += '-';
        }
        else if constexpr (own<T>) {
            const auto [it, fresh] = met_.try_emplace(x, met_.size());
            if (!fresh) {
                out_ += std::format("^{}", it->second);
                return;
            }
            if constexpr (std::is_same_v<T, Plan>) out_ += '\n';
            fields(*x);
        }
        else if constexpr (std::is_same_v<T, std::vector<uint8_t>>) {
            value(*x);
        }
        else if constexpr (std::is_same_v<T, Table> || std::is_same_v<T, Function>) {
            out_ += x->name;
        }
        else {
            out_ += '*';
        }
    }

    template <class T> void value(const T& x)
    {
        if constexpr (std::is_same_v<T, bool>) out_ += x ? '1' : '0';
        else if constexpr (std::is_enum_v<T>) out_ += std::format("{}", int64_t(std::to_underlying(x)));
        else if constexpr (std::is_arithmetic_v<T>) out_ += std::format("{}", x);
        else if constexpr (std::is_convertible_v<const T&, std::string_view>) out_ += std::format("'{}'", std::string_view(x));
        else if constexpr (std::is_same_v<T, SqlType>) out_ += std::format("{}.{}.{}.{}", int(x.id), int(x.elem), x.mod, x.coll);
        else if constexpr (std::is_same_v<T, Value>) {
            const auto s = format(x);
            out_ += std::format("{}:{}", int(x.type), s ? "'" + *s + "'" : std::string("NULL"));
        }
        else if constexpr (std::is_pointer_v<T>) pointee(x);
        else if constexpr (requires { typename T::element_type; x.get(); }) pointee(x.get());
        else if constexpr (requires { x.first; x.second; }) {
            value(x.first);
            out_ += '=';
            value(x.second);
        }
        else if constexpr (requires { x.begin(); x.end(); }) {
            out_ += '[';
            bool next = false;
            for (const auto& i: x) {
                if (std::exchange(next, true)) out_ += ' ';
                value(static_cast<const typename T::value_type&>(i));
            }
            out_ += ']';
        }
        else fields(x);
    }

    template <class T> static consteval auto members()
    {
        return std::define_static_array(nonstatic_data_members_of(^^T, std::meta::access_context::current()));
    }

    // {field=value ...}, those not at their default.
    template <class T> void fields(const T& x)
    {
        static const T none{};
        out_ += '{';
        bool next = false;
        template for (constexpr auto m: members<T>()) {
            PlanText dflt;
            dflt.value(none.[:m:]);
            std::string head = std::move(out_);
            out_.clear();
            const size_t met = met_.size();
            value(x.[:m:]);
            if (met == met_.size() && out_ == dflt.out_) {
                out_ = std::move(head);
                continue;
            }
            head += std::format("{}{}=", std::exchange(next, true) ? " " : "", identifier_of(m));
            out_ = head + out_;
        }
        out_ += '}';
    }
};

}   // namespace memoria::sql
