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

// Which functions of modules cannot write (docs/reeve-services-design.md, "SV5 in detail"): one that cannot takes no writer, and waits for
// nobody's transaction. It is told by the functions' instructions, and by the names in their pieces of SQL as it is for PL/pgSQL
// (analyze/functions.cpp); where nobody can tell, a function may write.

#include "reeve.hpp"

#include "program.hpp"
#include "rules.hpp"

#include "../analyze/analyze.hpp"

#include <algorithm>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>

namespace memoria::sql::reeve {

namespace {

// What a function does itself: it, and the functions of its module that it may call or gives away.
struct Does {
    bool writes{};
    std::vector<std::string> texts;                                 // of SQL, their captures left out
    std::set<std::pair<std::string, std::string>> calls;            // of other modules: a function, or a constant
};
using Facts = std::map<std::string, Does, std::less<>>;             // by the functions' names, and the constants'

Does what_does(const Program& p, int code)
{
    Does r;
    std::set<int> seen{code};
    std::vector<int> next{code};
    const auto go = [&](int c) { if (c >= 0 && seen.insert(c).second) next.push_back(c); };
    while (!next.empty()) {
        const Code& c = p.codes[size_t(next.back())];
        next.pop_back();
        for (size_t i = 0; i < c.code.size(); i++) {
            const Ins& x = c.code[i];
            switch (x.op) {
                case Op::call_fn: case Op::closure: go(x.a); break;
                case Op::module_const: go(p.const_codes[size_t(x.a)]); break;
                case Op::rules: go(p.rules_codes[size_t(x.a)]); break;
                case Op::call_module: r.calls.emplace(p.strings[size_t(x.a)], p.strings[size_t(c.code[i + 1].a)]); break;
                case Op::foreign_const: r.calls.emplace(p.strings[size_t(x.a)], p.strings[size_t(x.b)]); break;
                case Op::call_sql: r.texts.push_back("select " + p.strings[size_t(x.a)] + "()"); break;
                case Op::builtin: r.writes |= BI(x.a) == BI::sql_text || BI(x.a) == BI::error_of; break;
                case Op::sql: {
                    const SqlPiece& s = *p.pieces[size_t(x.a)];
                    r.writes |= !s.query;
                    std::string text;
                    for (const auto& part: s.parts) text += (text.empty() ? "" : " ") + part;
                    r.texts.push_back(std::move(text));
                    break;
                }
                case Op::begin: r.writes = true; break;
                default: break;
            }
            // The second of a pair is no instruction.
            if (x.op == Op::call_module || x.op == Op::service || x.op == Op::stub) i++;
        }
    }
    return r;
}

Facts facts_of(const Program& p)
{
    Facts r;
    const Module& m = *p.module;
    for (size_t i = 0; i < m.fns.size(); i++) if (m.fns[i]->actor < 0) r.emplace(m.fns[i]->name, what_does(p, int(i)));
    for (size_t i = 0; i < m.consts.size(); i++) r.emplace(m.consts[i]->name, what_does(p, p.const_codes[i]));
    return r;
}

// Of each module's text once: a statement is bound more often than a module changes.
std::shared_ptr<const Facts> facts_of(const SessionCatalog& cat, const FunctionP& module)
{
    struct Kept {
        std::weak_ptr<const Function> of;
        std::shared_ptr<const Facts> facts;
    };
    static std::mutex mutex;
    static std::unordered_map<const Function*, Kept> all;
    {
        const std::lock_guard lock(mutex);
        if (const auto it = all.find(module.get()); it != all.end() && it->second.of.lock() == module) return it->second.facts;
    }
    const auto texts = library_kept(cat, module->schema);
    static const LibraryTexts none;
    const DatalogLibrary library = library_of(texts ? *texts : none);
    auto parsed = parse_module(module->body, &library);
    if (!parsed.module) return nullptr;
    auto facts = std::make_shared<const Facts>(facts_of(*compile(parsed.module, module->body)));
    const std::lock_guard lock(mutex);
    if (all.size() >= 1000) std::erase_if(all, [](const auto& x) { return x.second.of.expired(); });
    all.insert_or_assign(module.get(), Kept{module, facts});
    return facts;
}

}

bool module_function_may_write(const StoreAccess& st, const Function& f, int depth)
{
    if (f.kind == 'p' || depth > 16) return true;
    const auto& cat = st.catalog();
    std::set<std::pair<std::string, std::string>> seen{{cat.schema_name(f.schema), f.body}};
    std::deque<std::pair<std::string, std::string>> next(seen.begin(), seen.end());
    while (!next.empty()) {
        const auto [module, name] = next.front();
        next.pop_front();
        const auto oid = cat.schema_oid(module);
        if (!oid) return true;
        FunctionP source;
        for (const auto& m: cat.functions(*oid, "module")) if (m->language == "reeve" && m->args.empty()) source = m;
        const auto facts = source ? facts_of(cat, source) : nullptr;
        if (!facts) return true;
        const auto it = facts->find(name);
        if (it == facts->end() || it->second.writes) return true;
        for (const auto& t: it->second.texts) if (text_may_write(st, t, depth)) return true;
        for (const auto& c: it->second.calls) if (seen.insert(c).second) next.push_back(c);
    }
    return false;
}

}
