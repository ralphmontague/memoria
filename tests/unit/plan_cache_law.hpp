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

// PC1 (docs/sql-plan-cache-design.md): a plan a session's cache lends is the plan a fresh
// bind makes. While one lives, each plan lent is compared.

#pragma once

#include "../../dsl-engine/sql/lib/session/internal.hpp"
#include "plan_text.hpp"

#include <memoria/sql/database.hpp>
#include <memoria/sql/parser.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <regex>
#include <string>
#include <string_view>

namespace memoria::sql {

class PlanCacheLaw {
public:
    std::map<std::string, std::string> broken;   // what differs: the first statement, where
    size_t lent{};

    PlanCacheLaw() { PlanCache::on_lend = [this](const Prepared& kept, const Prepared& fresh) { compare(kept, fresh); }; }
    ~PlanCacheLaw() { PlanCache::on_lend = nullptr; }
    PlanCacheLaw(const PlanCacheLaw&) = delete;

    // A SELECT prepared until its plan is kept and lent.
    void repeat(Database& db, std::string_view text)
    {
        const auto stmts = parse_sql(text);
        if (!stmts || stmts->size() != 1 || (*stmts)[0]->kind != SK::select) return;
        at_ = text;
        for (int k = 0; k < 3; k++) (void)db.prepare(text);
    }

private:
    std::string at_;

    void compare(const Prepared& kept, const Prepared& fresh)
    {
        lent++;
        const std::string a = text(*kept.plan), b = text(*fresh.plan);
        const char* what = a != b ? "plan" : kept.names != fresh.names ? "names" : kept.types != fresh.types ? "types"
                         : kept.param_types != fresh.param_types ? "parameters" : kept.perms.size() != fresh.perms.size() ? "privileges"
                         : kept.writes_sequences != fresh.writes_sequences || kept.locks_rows != fresh.locks_rows ? "marks" : nullptr;
        if (!what) return;
        const size_t d = size_t(std::ranges::mismatch(a, b).in1 - a.begin()), from = d < 160 ? 0 : d - 160;
        broken.try_emplace(what, std::format("{}\n  kept  {}\n  fresh {}", at_.substr(0, 300), a.substr(from, 320), b.substr(from, 320)));
    }

    // Without what a run leaves in a plan (its compiled code, an index's place) and with the
    // objects its keys name by address numbered as they come.
    static std::string text(const Plan& p)
    {
        static const std::regex runs(R"( (jit=\*|index_slot=\d+))"), address(R"(s0x[0-9a-f]+|#\d+)");
        const std::string s = std::regex_replace(PlanText::of(p), runs, "");
        std::string r;
        std::map<std::string, size_t> met;
        auto from = s.cbegin();
        for (std::sregex_iterator it(s.begin(), s.end(), address), end; it != end; ++it) {
            r.append(from, (*it)[0].first);
            r += std::format("@{}", met.try_emplace(it->str(), met.size()).first->second);
            from = (*it)[0].second;
        }
        return r.append(from, s.cend());
    }
};

}   // namespace memoria::sql
