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

// The binder (docs/sql-architecture-design.md, M1): function calls, user functions (docs/sql-functions-design.md, F1).

#include "internal.hpp"

namespace memoria::sql {

namespace binder_impl {

std::pair<std::string, std::string> split_fn_name(std::string_view n)
{
    const auto dot = n.find('.');
    if (dot == std::string::npos) return {std::string(), std::string(n)};
    return {std::string(n.substr(0, dot)), std::string(n.substr(dot + 1))};
}

// PostgreSQL's type categories (TypeCategory), for the candidates' choice.
char type_category(TypeId t)
{
    switch (t) {
        case TypeId::int2: case TypeId::int4: case TypeId::int8: case TypeId::float4: case TypeId::float8:
        case TypeId::numeric: case TypeId::oid: case TypeId::regclass: case TypeId::regproc: case TypeId::regtype:
        case TypeId::regnamespace: case TypeId::regprocedure: case TypeId::regconfig: case TypeId::regdictionary:
            return 'N';
        case TypeId::text: case TypeId::varchar: case TypeId::bpchar: case TypeId::name: return 'S';
        case TypeId::boolean: return 'B';
        case TypeId::date: case TypeId::time: case TypeId::timestamp: case TypeId::timestamptz: return 'D';
        case TypeId::interval: return 'T';
        case TypeId::array: return 'A';
        case TypeId::record: return 'C';
        case TypeId::json: case TypeId::jsonb: case TypeId::jsonpath: case TypeId::uuid: case TypeId::aclitem: case TypeId::pg_lsn:
        case TypeId::tsvector: case TypeId::tsquery: return 'U';
        case TypeId::char_: return 'Z';
        case TypeId::enum_: return 'E';
        default: return 'X';
    }
}

bool same_type(SqlType a, SqlType b)
{
    if (a.id != b.id) return false;
    if (a.id == TypeId::array) return a.elem == b.elem;
    if (a.id == TypeId::record) return a.mod == b.mod || b.mod < 0;
    return true;
}
}   // namespace binder_impl

bool Binder::user_before_catalog(std::string_view name) const
{
    const auto& path = st_.catalog().search_path();
    auto cat = std::ranges::find(path, std::string("pg_catalog"));
    if (cat == path.end()) return false;
    for (auto it = path.begin(); it != cat; ++it) {
        if (*it == "$user") continue;
        auto oid = st_.catalog().schema_oid(*it);
        if (oid && !st_.catalog().functions(*oid, std::string(name)).empty()) return true;
    }
    return false;
}

bool Binder::user_named(std::string_view name) const
{
    auto [schema, n] = split_fn_name(name);
    if (schema.empty()) return !st_.catalog().functions(0, n).empty();
    auto oid = st_.catalog().schema_oid(schema);
    return oid && !st_.catalog().functions(*oid, n).empty();
}

// The words of a text followed by "(": calls (strings skipped); `fn` given
// each, true stops. A statement's first words are given too (`call` false).
template <typename Fn>
bool scan_calls(std::string_view b, Fn&& fn)
{
    for (size_t i = 0; i < b.size();) {
        const char c = b[i];
        if (c == '\'') {
            i++;
            while (i < b.size()) {
                if (b[i] == '\'') {
                    if (i + 1 < b.size() && b[i + 1] == '\'') {
                        i += 2;
                        continue;
                    }
                    break;
                }
                i++;
            }
            i++;
            continue;
        }
        if (b.substr(i, 2) == "--") {
            i = std::min(b.find('\n', i), b.size());
            continue;
        }
        if (b.substr(i, 2) == "/*") {   // they nest
            int depth = 0;
            do {
                const auto two = b.substr(i, 2);
                depth += two == "/*" ? 1 : two == "*/" ? -1 : 0;
                i += two == "/*" || two == "*/" ? 2 : 1;
            } while (depth && i < b.size());
            continue;
        }
        if (std::isalpha(uint8_t(c)) || c == '_' || uint8_t(c) >= 0x80) {
            size_t end = i;
            while (end < b.size() && (std::isalnum(uint8_t(b[end])) || b[end] == '_' || b[end] == '.' || uint8_t(b[end]) >= 0x80)) end++;
            std::string w(b.substr(i, end - i));
            for (auto& ch: w) ch = char(std::tolower(uint8_t(ch)));
            size_t k = end;
            while (k < b.size() && std::isspace(uint8_t(b[k]))) k++;
            if (fn(w, k < b.size() && b[k] == '(')) return true;
            i = end;
            continue;
        }
        i++;
    }
    return false;
}

std::vector<std::pair<std::string, std::string>> called_names(std::string_view text)
{
    std::vector<std::pair<std::string, std::string>> r;
    scan_calls(text, [&](const std::string& w, bool call) {
        if (call) r.push_back(split_fn_name(w));
        return false;
    });
    return r;
}

bool calls_writing_function(const StoreAccess& st, std::string_view text, int depth)
{
    return scan_calls(text, [&](const std::string& w, bool call) {
        if (!call) return false;
        const auto dot = w.find('.');
        const std::string n = dot == std::string::npos ? w : w.substr(dot + 1);
        for (const auto& g: st.catalog().functions(0, n)) {
            if (function_may_write(st, *g, depth + 1)) return true;
            // A server runs it on the database's thread as a write (G-R1).
            if (depth == 0 && function_names_branches(st, *g, 1)) return true;
        }
        return false;
    });
}

bool ends_transactions(const StoreAccess& st, std::string_view text, int depth)
{
    return depth <= 16 && scan_calls(text, [&](const std::string& w, bool call) {
        if (w == "commit" || w == "rollback" || (depth == 0 && w == "reeve")) return true;
        if (!call) return false;
        const auto dot = w.rfind('.');
        for (const auto& f: st.catalog().functions(0, dot == std::string::npos ? w : w.substr(dot + 1))) {
            if (f->kind == 'p' && (f->language == "reeve" || (f->language == "plpgsql" && ends_transactions(st, f->body, depth + 1)))) return true;
        }
        return false;
    });
}

// A function that names a store of branches' functions or views
// (memoria_...), itself or by the functions it calls: the store's thread's,
// whatever its volatility (G-R1: one ran on another thread).
bool function_names_branches(const StoreAccess& st, const Function& f, int depth)
{
    if ((f.language != "sql" && f.language != "plpgsql") || depth > 16) return false;
    return scan_calls(f.body, [&](const std::string& w, bool call) {
        const auto dot = w.rfind('.');
        const std::string n = dot == std::string::npos ? w : w.substr(dot + 1);
        if (n.starts_with("memoria_")) return true;
        if (!call) return false;
        for (const auto& g: st.catalog().functions(0, n)) {
            if (function_names_branches(st, *g, depth + 1)) return true;
        }
        return false;
    });
}

constinit bool (*reeve_may_write)(const StoreAccess& st, const Function& f, int depth) = nullptr;

bool text_may_write(const StoreAccess& st, std::string_view text, int depth)
{
    if (scan_calls(text, [](const std::string& w, bool call) {
            if (call && (w.ends_with("nextval") || w.ends_with("setval") || w.contains("advisory_"))) return true;
            return w == "insert" || w == "update" || w == "delete" || w == "merge" || w == "share";
        })) {
        return true;
    }
    return calls_writing_function(st, text, depth);
}

bool function_may_write(const StoreAccess& st, const Function& f, int depth)
{
    if (f.volatility != 'v') return false;
    // A C++ function: its registration says (sql::writes); none registered, it may.
    if (f.language == "c" || f.language == "internal") return !f.native || (f.native->options & uint8_t(FunctionOption::writes));
    // An actor's (its body is "actor.event", reeve.hpp): the actor's thread does it, and here nothing is written.
    if (f.language == "reeve" && f.body.contains('.')) return false;
    if (f.language == "reeve" && f.name != "test" && reeve_may_write) return reeve_may_write(st, f, depth);
    if ((f.language != "sql" && f.language != "plpgsql") || depth > 16) return true;
    const bool pl = f.language == "plpgsql";
    if (scan_calls(f.body, [pl](const std::string& w, bool) {
            if (w == "insert" || w == "update" || w == "delete" || w == "merge" || w == "nextval" || w == "setval") return true;
            // PL/pgSQL: dynamic SQL, DDL, CALL (any of them may write).
            return pl && (w == "execute" || w == "create" || w == "drop" || w == "alter" || w == "truncate" || w == "call"
                          || w == "comment" || w == "lock" || w == "copy");
        })) {
        return true;
    }
    return calls_writing_function(st, f.body, depth);
}

bool Binder::function_writes(const Function& f, int depth) const
{
    return function_may_write(st_, f, depth);
}

Expected<SExpr> Binder::bind_call(ExprRef e)
{
    const auto in = doc_.scope(st_);
    Scope s;
    s.no_aggs = "CALL";
    if (e.kind() != EK::func) return sql_error("42601", "syntax error: CALL needs a procedure's call");
    auto r = [&]() -> Expected<SExpr> {
        if (user_named(e.op())) return user_func(e, s, true);
        auto [schema, n] = split_fn_name(e.op());
        if (!schema.empty() && !st_.catalog().schema_oid(schema)) return sql_error("3F000", std::format("schema \"{}\" does not exist", schema));
        std::string sig = std::string(e.op()) + "(";
        for (size_t i = 0; i < e.args().size(); i++) {
            auto b = expr(e.args()[i], s);
            if (i) sig += ", ";
            if (i < e.arg_names().size() && !e.arg_names()[i].empty()) sig += e.arg_names()[i] + " => ";
            sig += b ? tname((*b)->get_type()) : std::string("unknown");
        }
        sig += ")";
        // A built-in function's name: PostgreSQL's "is not a procedure".
        Scope fs;
        fs.no_aggs = "CALL";
        auto bf = builtin_func(e, fs);
        if (bf || sqlstate(bf.error()) == "42803" || sqlstate(bf.error()) == "42P20") {
            return sql_error_detail_hint("42809", std::format("{} is not a procedure", sig), "", "To call a function, use SELECT.");
        }
        return sql_error_detail_hint("42883", std::format("procedure {} does not exist", sig),
                                     schema.empty() ? "There is no procedure of that name." : "", "");
    }();
    if (!r) return Unexpected(with_position(std::move(r.error()), uint32_t(e.pos())));
    return std::move(*r);
}

Expected<SExpr> Binder::user_func(ExprRef e, Scope& s, bool proc_call, Error* builtin)
{
    auto [schema, name] = split_fn_name(e.op());
    // S9 (docs/sql-stored-expressions-design.md): a stored call has its function, the one
    // candidate; the names and the path are not looked at.
    const FunctionP known = e.fn_rid() ? st_.catalog().function(e.fn_rid()) : nullptr;
    std::vector<uint64_t> schemas;
    if (known) {
    }
    else if (!schema.empty()) {
        auto oid = st_.catalog().schema_oid(schema);
        if (!oid) return sql_error("3F000", std::format("schema \"{}\" does not exist", schema));
        schemas.push_back(*oid);
        need_schema(*oid, uint32_t(e.pos()));   // H-R5: LookupExplicitNamespace's USAGE
    }
    else {
        schemas = st_.catalog().function_schema_oids();   // X1: not the temporary schema
    }
    // The visible candidates: by the path's order, one of a signature (the first schema's).
    std::vector<FunctionP> cands;
    if (known) cands.push_back(known);
    std::set<std::string> sigs;
    for (uint64_t sc: schemas) {
        for (auto& f: st_.catalog().functions(sc, name)) {
            std::string sig;
            for (const auto* a: f->call_args()) {
                sig += std::to_string(int(a->type.id)) + ":" + std::to_string(int(a->type.elem)) + ":" + std::to_string(a->type.mod) + ":"
                     + std::string(1, a->poly ? a->poly : '-') + ",";
            }
            if (sigs.insert(sig).second) cands.push_back(f);
        }
    }

    // The arguments, bound once.
    std::vector<SExpr> bound;
    for (const auto& a: e.args()) {
        LOGOS_TRY(auto b, expr(a, s));
        bound.push_back(b);
    }
    const bool named = std::ranges::any_of(e.arg_names(), [](const std::string& n) { return !n.empty(); });
    if (named) {
        bool seen = false;
        for (size_t i = 0; i < e.arg_names().size(); i++) {
            if (e.arg_names()[i].empty()) {
                if (seen) return sql_error_at("42601", "positional argument cannot follow named argument", uint32_t(e.args()[i].pos()));
                continue;
            }
            seen = true;
            for (size_t j = 0; j < i; j++) {
                if (e.arg_names()[j] == e.arg_names()[i]) {
                    return sql_error_at("42601", std::format("argument name \"{}\" used more than once", e.arg_names()[i]),
                                        uint32_t(e.arg_name_pos()[i]));
                }
            }
        }
    }
    auto sig = [&] {
        std::string r = std::string(e.op()) + "(";
        for (size_t i = 0; i < bound.size(); i++) {
            if (i) r += ", ";
            if (i < e.arg_names().size() && !e.arg_names()[i].empty()) r += e.arg_names()[i] + " => ";
            r += tname(bound[i]->get_type());
        }
        return r + ")";
    };
    const char* what = proc_call ? "procedure" : "function";

    // Each candidate's slots: the input j's argument (-1: its default); F7: a
    // VARIADIC call's expanded form (the last input's arguments from its slot on),
    // the polymorphic families' types (docs/sql-functions-design.md 8.7).
    struct Cand {
        FunctionP f;
        std::vector<int> slot;
        int exact{}, preferred{};
        bool expanded{};
        SqlType elem{TypeId::unknown}, common{TypeId::unknown};
        SqlType rng1{TypeId::unknown}, rng2{TypeId::unknown};   // G14: anyrange's, anycompatiblerange's
    };
    std::vector<Cand> fit;
    bool count_ok = false, names_ok = false, poly_unknown = false, variadic_named = false;
    // PostgreSQL 19's DETAIL of the closest match by names (K-R4).
    bool named_twice = false, required_missing = false;
    for (const auto& f: cands) {
        const auto ins = f->call_args();
        size_t defaults = 0;
        for (const auto* a: ins) defaults += !a->def_sql.empty();
        // VARIADIC: with the keyword its array is the last argument; without it
        // the trailing arguments (one at least) are its elements.
        const bool va = !ins.empty() && ins.back()->mode == 'v';
        if (e.variadic() >= 0 && !va) continue;
        const bool expanded = va && e.variadic() < 0 && !named && bound.size() >= ins.size();
        if (!expanded && (bound.size() > ins.size() || bound.size() + defaults < ins.size())) continue;
        count_ok = true;
        Cand c{f, std::vector<int>(ins.size(), -1)};
        c.expanded = expanded;
        bool ok = true;
        for (size_t i = 0; i < bound.size() && ok; i++) {
            if (expanded && i + 1 >= ins.size()) {
                c.slot[ins.size() - 1] = int(ins.size() - 1);
            }
            else if (i < e.arg_names().size() && !e.arg_names()[i].empty()) {
                size_t j = 0;
                while (j < ins.size() && ins[j]->name != e.arg_names()[i]) j++;
                if (j == ins.size() || c.slot[j] >= 0) {
                    if (j < ins.size()) named_twice = true;
                    ok = false;
                }
                else c.slot[j] = int(i);
            }
            else {
                c.slot[i] = int(i);
            }
        }
        if (!ok) continue;
        for (size_t j = 0; j < ins.size() && ok; j++) ok = c.slot[j] >= 0 || !ins[j]->def_sql.empty();
        if (!ok) {
            required_missing = true;
            continue;
        }
        // A VARIADIC array given by name is VARIADIC's only (PostgreSQL's FuncnameGetCandidates).
        if (va && e.variadic() < 0 && c.slot.back() >= 0 && size_t(c.slot.back()) < e.arg_names().size() && !e.arg_names()[size_t(c.slot.back())].empty()) {
            variadic_named = true;
            continue;
        }
        names_ok = true;
        // Each argument against its input's type (an expanded VARIADIC's against
        // its element's); a polymorphic one's type kept for its family.
        std::vector<std::pair<char, SqlType>> polys;
        auto match = [&](SqlType from, SqlType to, char pc) {
            if (pc && pc != '*') {
                if ((pc == 'a' || pc == 'A') && from.id != TypeId::unknown && from.id != TypeId::array) return false;
                if ((pc == 'r' || pc == 'R') && from.id != TypeId::unknown && from.id != TypeId::range) return false;
                if ((pc == 'm' || pc == 'M') && from.id != TypeId::unknown && from.id != TypeId::multirange) return false;
                polys.emplace_back(pc, from);
                return true;
            }
            if (pc == '*' || from.id == TypeId::unknown) return true;
            if (same_type(from, to)) c.exact++;
            else if (implicit_cast(from, to)) c.preferred += preferred_type(to.id);
            else return false;
            return true;
        };
        for (size_t j = 0; j < ins.size() && ok; j++) {
            if (c.slot[j] < 0) continue;
            if (expanded && j + 1 == ins.size()) {
                // The elements: anyarray's are anyelement's, anycompatiblearray's anycompatible's.
                const char pc = ins[j]->poly == 'a' ? 'e' : ins[j]->poly == 'A' ? 'c' : ins[j]->poly;
                const SqlType et = ins[j]->poly ? SqlType{TypeId::unknown} : ins[j]->type.element();
                for (size_t i = j; i < bound.size() && ok; i++) ok = match(bound[i]->get_type(), et, pc);
                continue;
            }
            ok = match(bound[size_t(c.slot[j])]->get_type(), ins[j]->type, ins[j]->poly);
        }
        if (!ok) continue;
        // enforce_generic_type_consistency: family 1 one type, family 2 a common one.
        bool fam1 = false, fam2 = false, nonarray1 = false, nonarray2 = false;
        // G14: a range's (a multirange's) range type, one per family; its subtype the family's element.
        auto ranged_of = [&](char pc, SqlType from, SqlType& rng) -> std::optional<SqlType> {
            if (pc != 'r' && pc != 'm' && pc != 'R' && pc != 'M') return std::nullopt;
            const SqlType r{TypeId::range, from.mod};
            if (rng.id == TypeId::unknown) rng = r;
            else if (rng.mod != r.mod) ok = false;
            return range_desc(from.mod).subtype;
        };
        for (const auto& [pc, from]: polys) {
            if (pc == 'e' || pc == 'n' || pc == 'a' || pc == 'r' || pc == 'm') {
                fam1 = true;
                nonarray1 |= pc == 'n';
                if (from.id == TypeId::unknown) continue;
                const auto sub = ranged_of(pc, from, c.rng1);
                const SqlType t = sub ? *sub : pc == 'a' ? from.element() : from;
                if (c.elem.id == TypeId::unknown) c.elem = unmodified(t);
                else if (!same_type(c.elem, t)) ok = false;
            }
            else {
                fam2 = true;
                nonarray2 |= pc == 'N';
                if (from.id == TypeId::unknown) continue;
                const auto sub = ranged_of(pc, from, c.rng2);
                const SqlType t = sub ? *sub : pc == 'A' ? from.element() : from;
                if (c.common.id == TypeId::unknown) {
                    c.common = unmodified(t);
                }
                else if (auto u = result_common_type(c.common, t)) {
                    c.common = SqlType{u->id, -1, u->elem};
                }
                else {
                    ok = false;
                }
            }
        }
        if (!ok) continue;
        if (fam1 && c.elem.id == TypeId::unknown) {
            poly_unknown = true;
            continue;
        }
        if (fam2 && c.common.id == TypeId::unknown) c.common = SqlType{TypeId::text};
        // anycompatiblerange: the common type is its subtype (the others cast to it).
        if (c.rng2.id == TypeId::range && !same_type(c.common, unmodified(range_desc(c.rng2.mod).subtype))) continue;
        if ((nonarray1 && c.elem.id == TypeId::array) || (nonarray2 && c.common.id == TypeId::array)) continue;
        fit.push_back(std::move(c));
    }

    auto none = [&]() -> Unexpected {
        if (builtin && cands.empty()) {
            // One elsewhere (K-R4): the built-in's error with PostgreSQL's DETAIL.
            if (schema.empty() && !st_.catalog().functions(0, name).empty()) {
                return sql_error_detail_hint("42883", std::format("{} {} does not exist", what, sig()),
                                             std::format("A {} of that name exists, but it is not in the search_path.", what), "");
            }
            return Unexpected(std::move(*builtin));
        }
        if (poly_unknown) return Unexpected(unplaced(sql_error("42804", "could not determine polymorphic type because input has type unknown").error()));
        if (variadic_named && !names_ok) {
            return sql_error_detail_hint("42883", std::format("{} {} does not exist", what, sig()), "",
                                         "This call would be correct if the variadic array were labeled VARIADIC and placed last.");
        }
        std::string detail, hint;
        if (cands.empty()) {
            if (!schema.empty()) detail = "";
            else if (!st_.catalog().functions(0, name).empty()) detail = std::format("A {} of that name exists, but it is not in the search_path.", what);
            else detail = std::format("There is no {} of that name.", what);
        }
        else if (!count_ok) detail = std::format("No {} of that name accepts the given number of arguments.", what);
        else if (named && !names_ok && named_twice) {
            detail = "In the closest available match, an argument was specified both positionally and by name.";
        }
        else if (named && !names_ok && required_missing) {
            detail = "In the closest available match, not all required arguments were supplied.";
        }
        else if (named && !names_ok) detail = std::format("No {} of that name accepts the given argument names.", what);
        else {
            detail = std::format("No {} of that name accepts the given argument types.", what);
            hint = "You might need to add explicit type casts.";
        }
        return sql_error_detail_hint("42883", std::format("{} {} does not exist", what, sig()), detail, hint);
    };
    if (fit.empty()) return none();
    if (poly_unknown) {
        // A polymorphic candidate an unknown argument leaves undetermined is
        // still one (K-R4): the others win only by a string category's type
        // there (func_select_candidate's), else none is best.
        const bool stringy = std::ranges::any_of(fit, [&](const Cand& c) {
            const auto ins = c.f->call_args();
            for (size_t j = 0; j < ins.size(); j++) {
                if (c.slot[j] < 0 || bound[size_t(c.slot[j])]->get_type().id != TypeId::unknown) continue;
                if (type_category(ins[j]->type.id) != 'S') return false;
            }
            return true;
        });
        if (!stringy) {
            return sql_error_detail_hint("42725", std::format("{} {} is not unique", what, sig()), std::format("Could not choose a best candidate {}.", what),
                                         "You might need to add explicit type casts.");
        }
    }
    if (fit.size() > 1) {
        // func_select_candidate: the most exact matches, then the most preferred types.
        int best = 0;
        for (const auto& c: fit) best = std::max(best, c.exact);
        std::erase_if(fit, [&](const Cand& c) { return c.exact < best; });
    }
    if (fit.size() > 1 && std::ranges::any_of(fit, [](const Cand& c) { return !c.expanded; })) {
        // A non-variadic candidate before a VARIADIC one's expanded form.
        std::erase_if(fit, [](const Cand& c) { return c.expanded; });
    }
    if (fit.size() > 1) {
        int best = 0;
        for (const auto& c: fit) best = std::max(best, c.preferred);
        std::erase_if(fit, [&](const Cand& c) { return c.preferred < best; });
    }
    if (fit.size() > 1) {
        // The unknown arguments: a string category's candidate first, then a preferred type's.
        for (int pass = 0; pass < 2 && fit.size() > 1; pass++) {
            std::vector<Cand> keep;
            for (auto& c: fit) {
                const auto ins = c.f->call_args();
                bool all = true, any_unknown = false;
                for (size_t j = 0; j < ins.size(); j++) {
                    if (c.slot[j] < 0 || bound[size_t(c.slot[j])]->get_type().id != TypeId::unknown) continue;
                    any_unknown = true;
                    all = all && (pass == 0 ? type_category(ins[j]->type.id) == 'S' : preferred_type(ins[j]->type.id));
                }
                if (any_unknown && all) keep.push_back(c);
            }
            if (!keep.empty()) fit = std::move(keep);
        }
    }
    if (fit.size() > 1) {
        // (PostgreSQL 19's: the reason a DETAIL, the cure a HINT.)
        return sql_error_detail_hint("42725", std::format("{} {} is not unique", what, sig()), std::format("Could not choose a best candidate {}.", what),
                                     "You might need to add explicit type casts.");
    }
    Cand& c = fit[0];
    if (used_fns) used_fns->push_back(c.f->oid);
    resolved(e.id(), Resolution{.kind = Resolution::K::function, .rid = c.f->oid});   // M3 Q1
    if (c.f->polymorphic()) c.f = specialize(*c.f, c.elem, c.common, c.rng1, c.rng2);   // F7: its types the call's
    const Function& f = *c.f;
    if (proc_call && f.kind != 'p') {
        return sql_error_detail_hint("42809", std::format("{} is not a procedure", sig()), "", "To call a function, use SELECT.");
    }
    if (!proc_call && f.kind == 'p') {
        return sql_error_detail_hint("42809", std::format("{} is a procedure", sig()), "", "To call a procedure, use CALL.");
    }
    const auto ins = f.call_args();
    std::vector<SExpr> args;
    for (size_t j = 0; j < ins.size(); j++) {
        SExpr a;
        if (c.expanded && j + 1 == ins.size()) {
            // VARIADIC's elements as one array (ARRAY[...] of the element type).
            const SqlType et = ins[j]->type.element();
            std::vector<SExpr> xs;
            for (size_t i = j; i < bound.size(); i++) {
                SExpr x = bound[i];
                if (!same_type(x->get_type(), et)) {
                    LOGOS_TRY(x, coerce(x, et));
                }
                xs.push_back(std::move(x));
            }
            args.push_back(call(Fn::array_ctor, ins[j]->type, std::move(xs)));
            continue;
        }
        if (c.slot[j] >= 0) {
            a = bound[size_t(c.slot[j])];
        }
        else {
            // Its DEFAULT, as written at CREATE.
            const ExprH def = ins[j]->def_expr;
            if (!def) return sql_error("XX000", std::format("function {}: its default {} is not an expression", f.name, ins[j]->def_sql));
            stored_.push_back(def);   // (its document as long as what is bound)
            Scope ds;
            ds.no_aggs = "DEFAULT expressions";
            LOGOS_TRY(a, expr(def, ds));
        }
        if (!same_type(a->get_type(), ins[j]->type)) {
            LOGOS_TRY(a, coerce(a, ins[j]->type));
        }
        if (ins[j]->domain && ins[j]->mode != 'o') {
            // G3b: an argument of a domain: its constraints checked.
            if (auto d = st_.catalog().user_type_by_rid(ins[j]->domain)) { LOGOS_TRY(a, domain_checked(std::move(a), *d)); }
        }
        if (ins[j]->mode == 'o') {
            // A procedure's OUT argument: matched, not evaluated (PostgreSQL's).
            a = constant(Value::null_of(ins[j]->type.id), ins[j]->type);
        }
        args.push_back(std::move(a));
    }
    const auto unspecialized = c.f;   // `f` refers to it
    {
        // G15: the call's input collation (its arguments'), its body's
        // parameters' (PostgreSQL's fn_collation): a body bound under it.
        CollState in_coll;
        for (const auto& a: args) {
            if (collatable(a->get_type())) coll_merge(in_coll, coll_state(*a));
        }
        if (in_coll.how == CollClash) {
            auto err = sql_error("42P21", std::format("collation mismatch between explicit collations \"{}\" and \"{}\"",
                                                      collation_desc(in_coll.coll).name, collation_desc(in_coll.coll2).name));
            if (in_coll.pos2) return Unexpected(with_position(std::move(err.error()), in_coll.pos2));
            return err;
        }
        const uint16_t ic = in_coll.how == CollConflict ? CollIndeterminate : in_coll.coll;
        if (ic && (f.language == "sql" || f.language == "plpgsql")
            && std::ranges::any_of(f.args, [](const auto& a) { return a.mode != 'o' && collatable(a.type); })) {
            auto g = std::make_shared<Function>(f);
            for (auto& a: g->args) {
                if (a.mode != 'o' && collatable(a.type)) a.type.coll = ic;
            }
            g->poly_key += std::format("|c{}", ic);
            g->pl_key = nullptr;
            c.f = std::move(g);
        }
    }
    const Function& f2 = *c.f;
    if (function_writes(f2)) writes_sequences = true;
    const SqlType rt = f2.ret_void ? SqlType{TypeId::text} : f2.ret;
    if (f.setof && !proc_call) {
        if (!s.srfs) {
            return sql_error("0A000", std::format("set-returning functions are not allowed in {}", s.no_aggs));
        }
        need_function(f);   // G7b2
        SSrf sc;
        sc.kind = SSrf::Kind::user;
        sc.ufn = c.f;
        sc.type = rt;
        sc.args = std::move(args);
        auto r = mk(BK::srf, rt);
        r->set_index(int(s.srfs->size()));
        r->set_name(f.name);
        s.srfs->push_back(std::move(sc));
        set_key(*r);
        return r;
    }
    auto r = mk(BK::call, rt);
    r->set_fn(Fn::user);
    r->set_ufn(c.f);
    need_function(f);   // G7b2
    r->set_name(f.name);
    r->set_args(std::move(args));
    set_key(*r);
    // Each call its own (a volatile function's two calls are two).
    if (f.volatility == 'v') own_key(r);
    if (f.ret_domain) {
        // G3b: a result of a domain: its constraints checked.
        if (auto d = st_.catalog().user_type_by_rid(f.ret_domain)) return domain_checked(std::move(r), *d);
    }
    return r;
}

Expected<SExpr> Binder::func(ExprRef e, Scope& s)
{
    if (e.op() == "merge_action" && e.args().empty()) {
        // G6: a MERGE's RETURNING's (run_merge replaces it by its action's word).
        if (merge_returning_) return constant(Value::null_of(TypeId::text), SqlType{TypeId::text});   // S9c: its query's
        return sql_error_at("42601", "MERGE_ACTION() can only be used in the RETURNING list of a MERGE command", e.pos());
    }
    if (e.fn_rid() && st_.catalog().function(e.fn_rid())) return user_func(e, s, false);   // S9
    if (!e.over() && !e.star() && !e.filter() && e.agg_order().empty() && user_named(e.op())) {
        const bool qualified = e.op().find('.') != std::string::npos;
        if (qualified || !e.arg_names().empty() || e.variadic() >= 0) return user_func(e, s, false);
        if (user_before_catalog(e.op())) {
            // A search path naming pg_catalog after a schema of a function of
            // this name: that one first (K-R4: PostgreSQL's path order).
            auto u = user_func(e, s, false);
            if (u || sqlstate(u.error()) != "42883") return u;
            auto r = builtin_func(e, s);
            if (r) resolved(e.id(), Resolution{.kind = Resolution::K::function});   // M3 Q1: the built-in of the name (rid 0)
            if (r || sqlstate(r.error()) != "42883") return r;
            return u;
        }
        auto r = builtin_func(e, s);
        if (r) resolved(e.id(), Resolution{.kind = Resolution::K::function});   // M3 Q1: the built-in of the name (rid 0)
        if (r || sqlstate(r.error()) != "42883") return r;
        return user_func(e, s, false, &r.error());
    }
    return builtin_func(e, s);
}

// G18 (docs/sql-pg-gaps-design.md): PostgreSQL's ordered-set aggregates
// (percentile_cont, percentile_disc, mode) and hypothetical-set ones (rank,
// dense_rank, percent_rank, cume_dist WITHIN GROUP).
Expected<SExpr> Binder::ordered_set_agg(ExprRef e, Scope& s)
{
    const std::string_view name = e.op();
    static const std::pair<std::string_view, AggFn> fns[] = {
        {"percentile_cont", AggFn::percentile_cont}, {"percentile_disc", AggFn::percentile_disc}, {"mode", AggFn::mode},
        {"rank", AggFn::hyp_rank}, {"dense_rank", AggFn::hyp_dense_rank}, {"percent_rank", AggFn::hyp_percent_rank},
        {"cume_dist", AggFn::hyp_cume_dist}};
    std::optional<AggFn> fn;
    for (auto [n, f]: fns) {
        if (n == name) fn = f;
    }
    if (!e.within_group()) {
        return sql_error_at("42809", std::format("WITHIN GROUP is required for ordered-set aggregate {}", name), e.pos());
    }
    if (!fn) {
        if (sql_agg_of(name)) {
            return sql_error_at("42809", std::format("{} is not an ordered-set aggregate, so it cannot have WITHIN GROUP", name), e.pos());
        }
        return sql_error_at("42809", std::format("WITHIN GROUP specified, but {} is not an aggregate function", name), e.pos());
    }
    if (e.over()) return sql_error_at("0A000", std::format("OVER is not supported for ordered-set aggregate {}", name), e.pos());
    if (e.distinct()) return sql_error_at("42601", "cannot use DISTINCT with WITHIN GROUP", e.pos());
    if (e.star()) return sql_error_at("42601", "cannot use * with WITHIN GROUP", e.pos());
    const AggArgs in(s);
    SAgg spec;
    spec.fn = *fn;
    // The direct arguments and the keys are of the group's rows: bound as an
    // aggregate's argument (a direct argument's value is the group's first row's;
    // PostgreSQL's: a grouped column's or a constant).
    std::vector<SExpr> direct, keys;
    std::vector<uint32_t> key_pos;
    Expected<void> bound{};
    for (const auto& a: e.args()) {
        auto x = expr(a, s);
        if (!x) { bound = Unexpected(std::move(x.error())); break; }
        direct.push_back(*x);
    }
    for (const SortRef o: e.agg_order()) {
        if (!bound) break;
        auto x = expr(o.expr(), s);
        if (!x) { bound = Unexpected(std::move(x.error())); break; }
        keys.push_back(*x);
        key_pos.push_back(uint32_t(o.expr().pos()));
    }
    LOGOS_TRY_VOID(std::move(bound));
    auto missing = [&] {
        std::string sig = std::string(name) + "(";
        for (size_t i = 0; i < direct.size(); i++) sig += (i ? ", " : "") + tname(direct[i]->get_type());
        sig += direct.empty() ? "ORDER BY " : " ORDER BY ";
        for (size_t i = 0; i < keys.size(); i++) sig += (i ? ", " : "") + tname(keys[i]->get_type());
        return missing_function(sig + ")", name, direct.size() + keys.size());
    };
    const SqlType f8{TypeId::float8};
    if (spec.fn == AggFn::percentile_cont || spec.fn == AggFn::percentile_disc) {
        if (direct.size() != 1 || keys.size() != 1) return missing();
        // The fraction: float8, or float8[] (a result each).
        const bool many = direct[0]->get_type().id == TypeId::array;
        auto d = coerce(direct[0], many ? SqlType::array_of(f8) : f8);
        if (!d) return missing();
        direct[0] = *d;
        if (spec.fn == AggFn::percentile_cont) {
            // Of float8 or interval: linear interpolation.
            if (keys[0]->get_type().id != TypeId::interval) {
                if (!is_unknown(keys[0]) && !is_numeric_category(keys[0]->get_type().id)) return missing();
                auto k = coerce(keys[0], f8);
                if (!k) return missing();
                keys[0] = *k;
            }
        }
        else if (is_unknown(keys[0])) {
            LOGOS_TRY(keys[0], coerce(keys[0], SqlType{TypeId::text}));
        }
        const SqlType kt = keys[0]->get_type();
        spec.type = many ? SqlType::array_of(SqlType{kt.id, kt.mod}) : kt;
    }
    else if (spec.fn == AggFn::mode) {
        if (!direct.empty() || keys.size() != 1) return missing();
        if (is_unknown(keys[0])) {
            LOGOS_TRY(keys[0], coerce(keys[0], SqlType{TypeId::text}));
        }
        spec.type = keys[0]->get_type();
    }
    else {
        // A hypothetical row: a direct argument a key, each pair of a common type
        // (PostgreSQL's unify_hypothetical_args).
        if (direct.empty() || direct.size() != keys.size()) return missing();
        for (size_t i = 0; i < keys.size(); i++) {
            LOGOS_TRY(auto u, unify({direct[i], keys[i]}, "WITHIN GROUP", std::vector<uint32_t>{uint32_t(e.args()[i].pos()), key_pos[i]}));
            direct[i] = u[0];
            keys[i] = u[1];
        }
        spec.type = spec.fn == AggFn::hyp_rank || spec.fn == AggFn::hyp_dense_rank ? SqlType{TypeId::int8} : f8;
    }
    for (size_t i = 0; i < keys.size(); i++) {
        const SortRef o = e.agg_order()[i];
        if (auto q = needs_order(keys[i]->get_type()); !q) return Unexpected(with_position(std::move(q.error()), key_pos[i]));
        LOGOS_TRY_VOID(key_collation_ok(*keys[i], o.expr().pos()));   // G15
        spec.order.push_back(keys[i]);
        spec.desc.push_back(o.desc());
        spec.nulls_first.push_back(o.nulls() == 0 ? o.desc() : o.nulls() == 1);
    }
    spec.direct = std::move(direct);
    if (e.filter()) { LOGOS_TRY(spec.filter, agg_filter(e.filter(), s)); }
    std::vector<SExpr> read = spec.order;
    read.push_back(spec.filter);
    LOGOS_TRY(auto around, agg_around(e, in, read, spec.direct));
    if (around) return *around;
    if (!s.aggs) return sql_error("42803", std::format("aggregate functions are not allowed in {}", s.no_aggs));
    if (in.nested) return sql_error("42803", "aggregate function calls cannot be nested");
    auto r = mk(BK::agg, spec.type);
    r->set_index(int(s.aggs->size()));
    s.aggs->push_back(std::move(spec));
    set_key(*r);
    return r;
}

// An aggregate's FILTER: with no aggregate of this query in it, no window function.
Expected<SExpr> Binder::agg_filter(ExprRef e, Scope& s)
{
    auto* const aggs = std::exchange(s.aggs, nullptr);
    auto* const wins = std::exchange(s.wins, nullptr);
    const char* const clause = std::exchange(s.no_aggs, "FILTER");
    auto f = expr(e, s);
    s.aggs = aggs;
    s.wins = wins;
    s.no_aggs = clause;
    LOGOS_TRY(auto is, std::move(f));
    return boolean(is, "FILTER", leftmost_pos(e));
}

Expected<std::optional<SExpr>> Binder::agg_around(ExprRef e, const AggArgs& of, const std::vector<SExpr>& read,
                                                   const std::vector<SExpr>& direct)
{
    Scope& s = of.s;
    if (!s.parent) return std::nullopt;
    bool any = false;
    for (const auto& x: read) {
        if (!x) continue;
        if (reads_own_column(*x)) return std::nullopt;
        any = any || has_column_ref(*x);
    }
    if (!any) return std::nullopt;                   // count(*), sum(1)
    if (std::ranges::any_of(direct, [](const SExpr& d) { return reads_own_column(*d); })) {
        return sql_error("42803", "outer-level aggregate cannot contain a lower-level variable in its direct arguments");
    }
    size_t i = 0;
    for (Scope* p = &s; p; p = p->parent) {
        if (p->corr) p->corr->erase(p->corr->begin() + ptrdiff_t(of.frames[i++]), p->corr->end());
    }
    LOGOS_TRY(const auto r, builtin_func(e, *s.parent));
    return from_around(r, s);
}

Expected<void> allowed_in_step(std::string_view name)
{
    if (const auto dot = name.rfind('.'); dot != std::string_view::npos) name.remove_prefix(dot + 1);
    switch (in_step(name)) {
        case InStep::fine: return {};
        case InStep::chance:
            return sql_error_detail_hint("0A000", std::format("`{}()` is not known in an actor's step: a replay would go another way", name), {}, "use `next_id()`, or an action");
        case InStep::outside:
            return sql_error_detail_hint("0A000", std::format("`{}()` is not known in an actor's step", name), {}, "a step changes the actor's states and timers; an action, `do name(..);`, works with the database");
    }
    return {};
}

Expected<SExpr> Binder::builtin_func(ExprRef e, Scope& s)
{
    if (!e.arg_names().empty() || e.variadic() >= 0) {
        LOGOS_TRY(auto n, named_args(e, s));
        if (n.kind() == EK::binary) return expr(n, s);
        return func(n, s);
    }
    // An ordered-set aggregate without WITHIN GROUP: its error, unless a user
    // function has the name (its call then).
    if (e.within_group() || ((e.op() == "percentile_cont" || e.op() == "percentile_disc" || e.op() == "mode") && !e.fn_rid() && !user_named(e.op()))) {
        return ordered_set_agg(e, s);
    }
    if (e.over()) {
        return window(e, s);
    }
    std::string name(e.op());   // pg_listening_channels() binds as unnest
    if (st_.in_step) [[unlikely]] { LOGOS_TRY_VOID(allowed_in_step(name)); }
    if (const auto dot = name.find('.'); dot != std::string::npos && !st_.catalog().schema_oid(name.substr(0, dot))) {
        // A schema-qualified name (the parser's pg_catalog's dropped): PostgreSQL's
        // check of the schema first.
        return sql_error("3F000", std::format("schema \"{}\" does not exist", name.substr(0, dot)));
    }

    // GROUPING(a, ...) (V6): over the groups; regroup makes it its bits.
    if (name == "grouping" && !e.star() && !e.args().empty()) {
        const AggArgs in(s, false);
        if (e.args().size() > 31) return sql_error("54023", "GROUPING must have fewer than 32 arguments");
        auto r = mk(BK::call, SqlType{TypeId::int4});
        r->set_fn(Fn::grouping);
        std::vector<SExpr> xs, at;
        for (const auto& a: e.args()) {
            LOGOS_TRY(auto x, expr(a, s));
            xs.push_back(std::move(x));
            // The argument's position, for regroup's error.
            at.push_back(constant(Value::of_int(TypeId::int4, int64_t(a.pos())), SqlType{TypeId::int4}));
        }
        LOGOS_TRY(auto around, agg_around(e, in, xs));
        if (around) return *around;
        if (!s.aggs) return sql_error("42803", std::format("grouping operations are not allowed in {}", s.no_aggs));
        r->set_args(std::move(xs));
        r->set_items(std::move(at));
        set_key(*r);
        if (s.has_grouping) {
            *s.has_grouping = true;
            if (!s.grouping_pos) s.grouping_pos = e.args()[0].pos();
        }
        return r;
    }

    if (name == "\x01array_set") {
        // G12: SET a[i][j] = v (sql_lower's): Fn::array_set (base, value,
        // then an index a dimension, or Fn::array_set_slice's (lo, hi) pairs,
        // ArrayNoBound for one not given).
        LOGOS_TRY(auto a, set_base(e.args()[0], s));
        const std::string col = e.args()[0].kind() == EK::column ? std::string(e.args()[0].text()) : std::string("?");
        LOGOS_TRY(auto v, expr(e.args()[1], s));
        std::vector<ExprRef> subs;
        for (size_t i = 2; i < e.args().size(); i++) subs.push_back(e.args()[i]);
        return array_assignment(a, v, subs, col, s);
    }

    if (name == "\x01set_error") return sql_error_at("42601", std::string(e.text()), e.pos());
    if (name == "\x01merge_when") {
        // H-R1: a MERGE's WHEN condition (run_merge's): no aggregate, window
        // or set-returning function (PostgreSQL's EXPR_KIND_MERGE_WHEN). A row
        // of one side alone ('t', no target's; 's', no source's) has not the
        // other side's columns.
        const int away = s.rels.size() != 2 ? -1 : e.text() == "t" ? 0 : e.text() == "s" ? 1 : -1;
        struct Restore {
            Scope& s;
            std::vector<SSrf>* srfs;
            std::vector<SAgg>* aggs;
            std::vector<SWin>* wins;
            const char* no;
            int away;
            Rel rel;
            ~Restore()
            {
                s.srfs = srfs;
                s.aggs = aggs;
                s.wins = wins;
                s.no_aggs = no;
                if (away >= 0) s.rels[size_t(away)] = std::move(rel);
            }
        } restore{s, s.srfs, s.aggs, s.wins, s.no_aggs, away, away >= 0 ? std::exchange(s.rels[size_t(away)], Rel{}) : Rel{}};
        s.srfs = nullptr;
        s.aggs = nullptr;
        s.wins = nullptr;
        s.no_aggs = "MERGE WHEN conditions";
        return expr(e.args()[0], s);
    }
    if (name == "\x01multiassign") {
        // H-R1: SET (a, b) = (SELECT ...): the sub-SELECT's row a record (one
        // subquery for its columns, PostgreSQL's MULTIEXPR), the column's field.
        const auto slash = e.text().find('/');
        const size_t k = std::stoul(std::string(e.text().substr(0, slash))), n = std::stoul(std::string(e.text().substr(slash + 1)));
        // (S9c: a stored one's columns after the first: the first's.)
        ExprRef sq = e.args().empty() ? multi_sub_ : e.args()[0];
        if (!sq) return sql_error("XX000", "a multiple-column assignment has no sub-SELECT");
        multi_sub_ = sq;
        auto it = multi_subs_.find(sq.id());
        if (it == multi_subs_.end()) {
            std::vector<SExpr> corr;
            LOGOS_TRY(auto plan, query(sq.query(), &s, &corr));
            LOGOS_TRY(plan, unknowns_as_text(plan));
            if (plan->get_types().size() != n) return sql_error_at("42601", "number of columns does not match number of values", sq.pos());
            std::vector<RecordField> fs;
            std::vector<SExpr> cols;
            for (size_t i = 0; i < n; i++) {
                fs.push_back({std::format("f{}", i + 1), plan->get_types()[i]});
                cols.push_back(colref(int(i), plan->get_types()[i]));
            }
            const SqlType rt{TypeId::record, record_shape(fs)};
            auto p = make::project(plan, {call(Fn::record_ctor, rt, std::move(cols))}, {"row"}, {rt});
            auto sub = mk(BK::scalar_sub, rt);
            sub->set_sub(p);
            sub->set_args(std::move(corr));
            set_key(*sub);
            it = multi_subs_.emplace(sq.id(), sub).first;
        }
        const auto& rt = record_shape_fields(it->second->get_type().mod);
        return call(Fn::record_field, rt[k].type, {it->second, constant(Value::of_int(TypeId::int4, int64_t(k)), SqlType{TypeId::int4})});
    }

    if (name == "\x01field_set") {
        // G3c: UPDATE's SET c.f = v (sql_lower's): c's record, f replaced.
        LOGOS_TRY(auto r, set_base(e.args()[0], s));
        const auto* tn = r->get_type().id == TypeId::record ? record_shape_name(r->get_type().mod) : nullptr;
        if (!tn) {
            return sql_error("42804", std::format("cannot assign to field \"{}\" of column \"{}\" because its type {} is not a composite type",
                                                  e.text(), e.args()[0].kind() == EK::column ? e.args()[0].text() : std::string("?"), tname(r->get_type())));
        }
        const auto fields = record_shape_fields(r->get_type().mod);
        size_t i = 0;
        while (i < fields.size() && fields[i].name != e.text()) i++;
        if (i == fields.size()) {
            return sql_error("42703", std::format("cannot assign to field \"{}\" of column \"{}\" because there is no such column in data type {}",
                                                  e.text(), e.args()[0].kind() == EK::column ? e.args()[0].text() : std::string("?"), tn->name));
        }
        LOGOS_TRY(auto v, expr(e.args()[1], s));
        LOGOS_TRY(v, coerce_assign(v, fields[i].type, fields[i].name));
        return call(Fn::record_set, r->get_type(), {r, constant(Value::of_int(TypeId::int4, int64_t(i)), SqlType{TypeId::int4}), v});
    }

    // Aggregates.
    if (auto afn = sql_agg_of(name)) {
        const AggFn fn = *afn;
        const AggArgs in(s);
        SAgg spec;
        spec.fn = fn;
        spec.distinct = e.distinct();
        if (e.star()) {
            if (fn != AggFn::count) {
                return sql_error("42883", std::format("function {}(*) does not exist", name));
            }
            spec.fn = AggFn::count_star;
            spec.type = SqlType{TypeId::int8};
        }
        else {
            if (e.args().size() != (fn == AggFn::string_agg || fn == AggFn::json_object_agg ? 2u : 1u)) {
                return sql_error("42883", std::format("function {} does not exist", name));
            }
            LOGOS_TRY(spec.arg, expr(e.args()[0], s));
            if (e.args().size() > 1) { LOGOS_TRY(spec.arg2, expr(e.args()[1], s)); }
            SExpr raw = spec.arg, raw2 = spec.arg2;
            LOGOS_TRY_VOID(agg_type(spec, name));
            if (spec.distinct) {
                // DISTINCT needs the arguments' equality and sorts by them.
                if (fn == AggFn::json_agg || fn == AggFn::json_object_agg) {
                    if (is_unknown(raw)) {
                        LOGOS_TRY(raw, coerce(raw, SqlType{TypeId::text}));
                    }
                    if (raw2 && is_unknown(raw2)) {
                        LOGOS_TRY(raw2, coerce(raw2, SqlType{TypeId::text}));
                    }
                    spec.raw = raw;
                    spec.raw2 = raw2;
                }
                // At the argument, as PostgreSQL's.
                if (auto q = needs_equality(raw->get_type()); !q) return Unexpected(with_position(std::move(q.error()), uint32_t(e.args()[0].pos())));
                if (raw2) {
                    if (auto q = needs_equality(raw2->get_type()); !q) return Unexpected(with_position(std::move(q.error()), uint32_t(e.args()[1].pos())));
                }
            }
        }
        for (const SortRef o: e.agg_order()) {
            LOGOS_TRY(auto ke, expr(o.expr(), s));
            if (is_unknown(ke)) {
                LOGOS_TRY(ke, coerce(ke, SqlType{TypeId::text}));
            }
            if (auto q = needs_order(ke->get_type()); !q) return Unexpected(with_position(std::move(q.error()), uint32_t(o.expr().pos())));
            LOGOS_TRY_VOID(key_collation_ok(*ke, o.expr().pos()));   // G15
            if (spec.distinct && !(spec.arg && same_node(*ke, *(spec.raw ? spec.raw : spec.arg)))) {
                return sql_error("42P10", "in an aggregate with DISTINCT, ORDER BY expressions must appear in argument list");
            }
            spec.order.push_back(ke);
            spec.desc.push_back(o.desc());
            spec.nulls_first.push_back(o.nulls() == 0 ? o.desc() : o.nulls() == 1);
        }
        // PostgreSQL sorts a DISTINCT aggregate's input to remove the
        // duplicates: array_agg's and string_agg's results are in its order
        // (Q-R6).
        if (spec.distinct && spec.order.empty() && spec.arg && (fn == AggFn::array_agg || fn == AggFn::string_agg)) {
            spec.order.push_back(spec.arg);
            spec.desc.push_back(false);
            spec.nulls_first.push_back(false);
        }
        // json_agg's and json_object_agg's too, by the arguments (Q-R23).
        if (spec.distinct && spec.order.empty() && spec.raw) {
            for (const auto& k: {spec.raw, spec.raw2}) {
                if (!k) continue;
                spec.order.push_back(k);
                spec.desc.push_back(false);
                spec.nulls_first.push_back(false);
            }
        }
        if (e.filter()) { LOGOS_TRY(spec.filter, agg_filter(e.filter(), s)); }
        std::vector<SExpr> read = spec.order;
        read.insert(read.end(), {spec.arg, spec.arg2, spec.filter});
        LOGOS_TRY(auto around, agg_around(e, in, read));
        if (around) return *around;
        if (!s.aggs) return sql_error("42803", std::format("aggregate functions are not allowed in {}", s.no_aggs));
        if (in.nested) return sql_error("42803", "aggregate function calls cannot be nested");
        // G15: the arguments' collation (string_agg's two, min's one) the
        // result's; explicit ones that differ fail.
        CollState agg_coll;
        if (spec.arg) coll_merge(agg_coll, coll_state(*spec.arg));
        if (spec.arg2) coll_merge(agg_coll, coll_state(*spec.arg2));
        if (agg_coll.how == CollClash) {
            auto err = sql_error("42P21", std::format("collation mismatch between explicit collations \"{}\" and \"{}\"",
                                                      collation_desc(agg_coll.coll).name, collation_desc(agg_coll.coll2).name));
            if (agg_coll.pos2) return Unexpected(with_position(std::move(err.error()), agg_coll.pos2));
            return err;
        }
        if (collatable(spec.type) && agg_coll.how) spec.type.coll = agg_coll.how == CollConflict ? CollIndeterminate : agg_coll.coll;
        auto r = mk(BK::agg, spec.type);
        if (agg_coll.how == CollExplicit && collatable(spec.type)) {
            r->set_coll_how(CollExplicit);
            r->set_coll_pos(agg_coll.pos);
        }
        r->set_index(int(s.aggs->size()));
        s.aggs->push_back(std::move(spec));
        set_key(*r);
        return r;
    }

    if (e.filter()) {
        return sql_error("42809", std::format("FILTER specified, but {} is not an aggregate function", name));
    }
    if (!e.agg_order().empty()) {
        return sql_error("42809", std::format("ORDER BY specified, but {} is not an aggregate function", name));
    }
    std::vector<SExpr> args;
    for (const auto& a: e.args()) {
        LOGOS_TRY(auto b, expr(a, s));
        args.push_back(b);
    }
    auto sig = [&] {
        std::string r = name + "(";
        for (size_t i = 0; i < args.size(); i++) {
            r += (i ? ", " : "") + tname(args[i]->get_type());
        }
        return r + ")";
    };
    auto nofn = [&] { return missing_function(sig(), name, args.size()); };
    auto arity = [&](size_t lo, size_t hi) { return args.size() >= lo && args.size() <= hi; };

    if (name == "json_populate_recordset" || name == "jsonb_populate_recordset") {
        // PB1: a record of the base's type a row.
        if (!s.srfs) return sql_error("0A000", std::format("set-returning functions are not allowed in {}", s.no_aggs));
        if (args.size() != 2) return nofn();
        const SqlType jt{name.starts_with("jsonb") ? TypeId::jsonb : TypeId::json};
        if (is_unknown(args[0])) return sql_error("42804", "could not determine polymorphic type because input has type unknown");
        if (args[0]->get_type().id != TypeId::record) return sql_error("22023", std::format("first argument of {} must be a row type", name));
        if (record_shape_fields(args[0]->get_type().mod).empty()) return no_row_type(name);
        if (!(is_unknown(args[1]) || args[1]->get_type().id == jt.id)) return nofn();
        LOGOS_TRY(args[1], coerce(args[1], jt));
        SSrf c;
        c.kind = SSrf::Kind::json_record;
        c.jrec = uint8_t(json_record_fn(name));
        c.shape = args[0]->get_type().mod;
        c.type = args[0]->get_type();
        c.args = std::move(args);
        auto r = mk(BK::srf, c.type);
        r->set_index(int(s.srfs->size()));
        r->set_name(name);
        s.srfs->push_back(std::move(c));
        set_key(*r);
        return r;
    }
    if (name == "jsonb_populate_record_valid" && args.size() == 2) {
        // PB1 (PostgreSQL 17): whether jsonb_populate_record would make the
        // row without an error of its input (22xxx).
        if (is_unknown(args[0])) return sql_error("42804", "could not determine polymorphic type because input has type unknown");
        if (args[0]->get_type().id != TypeId::record) return sql_error("22023", std::format("first argument of {} must be a row type", name));
        if (record_shape_fields(args[0]->get_type().mod).empty()) return no_row_type(name);
        if (!(is_unknown(args[1]) || args[1]->get_type().id == TypeId::jsonb)) return nofn();
        LOGOS_TRY(args[1], coerce(args[1], SqlType{TypeId::jsonb}));
        auto rec = json_call_expr(JsonFn::populate_record, args[0]->get_type(), {args[0], args[1]});
        return call(Fn::valid_or_false, SqlType{TypeId::boolean}, {std::move(rec)});
    }
    // Set-returning functions: the select list's (P3), a column of the
    // project_set node each.
    if (name == "pg_listening_channels" && args.empty()) {
        // unnest of the session's channels' array.
        name = "unnest";
        args.push_back(call(Fn::listening_channels, SqlType::array_of(SqlType{TypeId::text}), {}));
    }
    // regexp_split_to_table: unnest of regexp_split_to_array; regexp_matches:
    // a text[] a match (docs/sql-regex-design.md, R2).
    if ((name == "regexp_split_to_table" || name == "regexp_matches") && arity(2, 3)) {
        for (auto& a: args) {
            if (!(is_unknown(a) || is_string(a->get_type().id))) return nofn();
            if (a->get_type().id != TypeId::text) {
                LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
            }
        }
        if (name == "regexp_split_to_table") {
            name = "unnest";
            args = {call(Fn::regexp_split_table, SqlType::array_of(SqlType{TypeId::text}), std::move(args))};
        }
        else {
            if (!s.srfs) {
                return sql_error("0A000", std::format("set-returning functions are not allowed in {}", s.no_aggs));
            }
            SSrf c;
            c.kind = SSrf::Kind::regexp_matches;
            c.type = SqlType::array_of(SqlType{TypeId::text});
            c.args = std::move(args);
            auto r = mk(BK::srf, c.type);
            r->set_index(int(s.srfs->size()));
            r->set_name(name);
            s.srfs->push_back(std::move(c));
            set_key(*r);
            return r;
        }
    }
    const auto jsrf = json_srf_of(name);
    std::string srf_name = name;
    if (name == "generate_subscripts") {   // G12: generate_series over the dimension's bounds
        if (args.size() < 2 || args.size() > 3) return nofn();
        LOGOS_TRY(bool ok, subscripts_as_series(args));
        if (!ok) return nofn();
        name = "generate_series";
    }
    {
        LOGOS_TRY(bool r, range_srf(name, args));   // G14
        (void)r;
    }
    if (name == "string_to_table" && (args.size() == 2 || args.size() == 3)) {   // unnest(string_to_array(...))
        bool f = false;
        LOGOS_TRY(auto sa, array_func("string_to_array", args, f));
        if (!f || !sa) return nofn();
        args = {sa};
        name = "unnest";
    }
    const auto tsrf = tsearch::srf_of(name);
    if (name == "generate_series" || name == "unnest" || name == "information_schema._pg_expandarray"
        || name == "pg_partition_ancestors" || name == "pg_partition_tree" || name == "aclexplode" || name == "pg_options_to_table" || jsrf || tsrf) {
        SSrf c;
        if (tsrf) {   // FTS2: ts_parse, ts_token_type, ts_debug, ts_stat: a record a row
            LOGOS_TRY_VOID(ts_srf_args(uint8_t(*tsrf), name, args));
            c.kind = SSrf::Kind::tsearch;
            c.tsrf = uint8_t(*tsrf);
            c.type = SqlType{TypeId::record, record_shape(tsearch::srf_columns(*tsrf))};
        }
        else if (name == "aclexplode") {   // CL7: a record a privilege
            if (!arity(1, 1)) return nofn();
            const SqlType acls = SqlType::array_of(SqlType{TypeId::aclitem});
            if (!is_unknown(args[0]) && !(args[0]->get_type() == acls)) return nofn();
            LOGOS_TRY(args[0], coerce(args[0], acls));
            c.kind = SSrf::Kind::aclexplode;
            const auto cols = aclexplode_columns();
            c.type = SqlType{TypeId::record, record_shape(cols)};
        }
        else if (name == "pg_options_to_table") {   // PB5: a record an option
            if (!arity(1, 1)) return nofn();
            const SqlType texts = SqlType::array_of(SqlType{TypeId::text});
            if (!is_unknown(args[0]) && !(args[0]->get_type() == texts)) return nofn();
            LOGOS_TRY(args[0], coerce(args[0], texts));
            c.kind = SSrf::Kind::aclexplode;
            c.tsrf = 1;
            c.type = SqlType{TypeId::record, record_shape(options_table_columns())};
        }
        else if (jsrf && jsrf->first == JsonSrf::path_query) {
            LOGOS_TRY(args, json_path_args(name, std::move(args)));
            c.kind = SSrf::Kind::json;
            c.jsrf = jsrf->first;
            c.type = SqlType{TypeId::jsonb};
        }
        else if (jsrf) {
            if (!arity(1, 1)) return nofn();
            const SqlType jt{jsrf->second ? TypeId::jsonb : TypeId::json};
            if (!is_unknown(args[0]) && args[0]->get_type().id != jt.id) return nofn();
            LOGOS_TRY(args[0], coerce(args[0], jt));
            c.kind = SSrf::Kind::json;
            c.jsrf = jsrf->first;
            const auto cols = json_srf_columns(jsrf->first, jt);
            if (cols.size() == 1) c.type = cols[0].type;
            else c.type = SqlType{TypeId::record, record_shape(cols)};
        }
        else if (name == "pg_partition_ancestors" || name == "pg_partition_tree") {
            // P1b: a relation's ancestors (itself first), its tree's members;
            // no rows for one in no tree (psql's \d asks it of every table).
            if (!arity(1, 1)) return nofn();
            if (is_unknown(args[0])) {   // regclass's input: a name
                LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::regclass}));
            }
            if (is_integer(args[0]->get_type().id) || is_reg(args[0]->get_type().id)) {
                LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::oid}));
            }
            if (args[0]->get_type().id != TypeId::oid) return nofn();
            c.kind = SSrf::Kind::partition;
            c.tsrf = name == "pg_partition_tree" ? 1 : 0;
            c.type = c.tsrf ? SqlType{TypeId::record, record_shape(partition_tree_columns())} : SqlType{TypeId::regclass};
        }
        else if (name == "generate_series") {
            if (!arity(2, 3)) return nofn();
            TypeId rt = TypeId::int4;
            const auto ts = timestamp_series(args);
            if (ts) {
                rt = *ts;
            }
            else for (const auto& a: args) {
                const TypeId id = a->get_type().id;
                if (!(is_integer(id) || id == TypeId::numeric || id == TypeId::unknown)) return nofn();
                if (id == TypeId::int8 && rt == TypeId::int4) rt = TypeId::int8;
                if (id == TypeId::numeric) rt = TypeId::numeric;
            }
            for (size_t i = 0; i < args.size(); i++) {
                LOGOS_TRY(args[i], coerce(args[i], SqlType{ts && i == 2 ? TypeId::interval : rt}));
            }
            c.kind = SSrf::Kind::series;
            c.type = SqlType{rt};
        }
        else if (name == "unnest" && args.size() == 1 && args[0]->get_type().id == TypeId::tsvector) {
            // FTS1: a record a lexeme
            c.kind = SSrf::Kind::tsearch;
            c.type = SqlType{TypeId::record, record_shape(tsearch::unnest_columns())};
        }
        else {
            if (args.size() != 1 || args[0]->get_type().id != TypeId::array) return nofn();
            SqlType et = args[0]->get_type().element();
            if (et.id == TypeId::unknown) et = SqlType{TypeId::text};
            if (name == "unnest") {
                c.kind = SSrf::Kind::unnest;
                c.type = et;
            }
            else {
                c.kind = SSrf::Kind::expand_array;
                const RecordField fs[] = {{"x", et}, {"n", SqlType{TypeId::int4}}};
                c.type = SqlType{TypeId::record, record_shape(fs)};
            }
        }
        if (!s.srfs) {
            return sql_error("0A000", std::format("set-returning functions are not allowed in {}", s.no_aggs));
        }
        c.args = std::move(args);
        auto r = mk(BK::srf, c.type);
        r->set_index(int(s.srfs->size()));
        r->set_name(srf_name);
        s.srfs->push_back(std::move(c));
        set_key(*r);
        return r;
    }
    {
        // FTS1: tsvector's and tsquery's functions.
        LOGOS_TRY(auto r, ts_func(name, args));
        if (r) return r;
    }
    auto numeric_arg = [&](size_t i) -> Expected<void> {
        if (is_unknown(args[i])) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::float8}));
        }
        if (!is_numeric_category(args[i]->get_type().id)) {
            return nofn();
        }
        return {};
    };
    auto text_arg = [&](size_t i) -> Expected<void> {
        if (is_unknown(args[i]) || is_string(args[i]->get_type().id) || args[i]->get_type().id == TypeId::char_) {
            if (args[i]->get_type().id != TypeId::text) {
                LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::text}));
            }
            return {};
        }
        return nofn();
    };
    auto int_arg = [&](size_t i) -> Expected<void> {
        if (is_unknown(args[i]) || is_integer(args[i]->get_type().id)) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::int4}));
            return {};
        }
        return nofn();
    };

    {
        bool found = false;
        auto r = array_func(name, args, found);
        if (found) return r;
        auto j = json_func(name, args, found);
        if (found) return j;
    }
    if (name == "coalesce" || name == "greatest" || name == "least") {
        if (args.empty()) return nofn();
        std::vector<uint32_t> apos;
        for (const auto& a: e.args()) apos.push_back(uint32_t(a.pos()));
        LOGOS_TRY(args, unify(std::move(args), name == "coalesce" ? "COALESCE" : name == "greatest" ? "GREATEST" : "LEAST", apos));
        const Fn fn = name == "coalesce" ? Fn::coalesce : name == "greatest" ? Fn::greatest : Fn::least;
        const SqlType t = united_type(args);
        return call(fn, t, std::move(args));
    }
    if (name == "nullif" && arity(2, 2)) {
        // PostgreSQL returns the `=` operator's left operand (Q-R31): promoted
        // where the operator needs it (nullif(1, 1.5) numeric), the first
        // argument itself where a cross-type operator compares (int4 = int8,
        // float4 = float8, date = timestamp): then the third argument here.
        LOGOS_TRY(auto eq, binop("=", args[0], args[1]));
        const TypeId a0 = args[0]->get_type().id, l = eq->get_args()[0]->get_type().id;
        if (a0 == TypeId::unknown || a0 == l) return call(Fn::nullif, eq->get_args()[0]->get_type(), eq->get_args());
        auto datetime = [](TypeId x) { return x == TypeId::date || x == TypeId::timestamp || x == TypeId::timestamptz; };
        auto floating = [](TypeId x) { return x == TypeId::float4 || x == TypeId::float8; };
        const bool cross = (is_integer(a0) && is_integer(l)) || (floating(a0) && floating(l)) || (datetime(a0) && datetime(l));
        if (!cross) return call(Fn::nullif, eq->get_args()[0]->get_type(), eq->get_args());
        return call(Fn::nullif, args[0]->get_type(), {eq->get_args()[0], eq->get_args()[1], args[0]});
    }
    if (name == "abs" && arity(1, 1)) {
        LOGOS_TRY_VOID(numeric_arg(0));
        {
            const SqlType t0{args[0]->get_type().id};   // a function's result has no typmod
            return call(Fn::abs, t0, std::move(args));
        }
    }
    if (name == "sign" && arity(1, 1)) {
        LOGOS_TRY_VOID(numeric_arg(0));
        if (is_integer(args[0]->get_type().id) || args[0]->get_type().id == TypeId::float4) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::float8}));
        }
        {
            const SqlType t0{args[0]->get_type().id};   // a function's result has no typmod
            return call(Fn::sign, t0, std::move(args));
        }
    }
    if ((name == "round" || name == "trunc") && arity(1, 2)) {
        LOGOS_TRY_VOID(numeric_arg(0));
        const Fn fn = name == "round" ? Fn::round : Fn::trunc;
        if (args.size() == 2) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::numeric}));
            LOGOS_TRY_VOID(int_arg(1));
            return call(fn, SqlType{TypeId::numeric}, std::move(args));
        }
        if (args[0]->get_type().id != TypeId::numeric) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::float8}));
        }
        {
            const SqlType t0{args[0]->get_type().id};   // a function's result has no typmod
            return call(fn, t0, std::move(args));
        }
    }
    if ((name == "ceil" || name == "ceiling" || name == "floor") && arity(1, 1)) {
        LOGOS_TRY_VOID(numeric_arg(0));
        if (args[0]->get_type().id != TypeId::numeric) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::float8}));
        }
        {
            const SqlType t0{args[0]->get_type().id};   // a function's result has no typmod
            return call(name == "floor" ? Fn::floor : Fn::ceil, t0, std::move(args));
        }
    }
    if ((name == "sqrt" || name == "exp" || name == "ln") && arity(1, 1)) {
        LOGOS_TRY_VOID(numeric_arg(0));
        if (args[0]->get_type().id != TypeId::numeric) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::float8}));
        }
        {
            const SqlType t0{args[0]->get_type().id};   // a function's result has no typmod
            return call(name == "sqrt" ? Fn::sqrt : name == "exp" ? Fn::exp : Fn::ln, t0, std::move(args));
        }
    }
    // An untyped argument beside a numeric is a numeric (power(numeric,
    // numeric)); beside an integer, mod's is that integer.
    auto like_other = [&](bool ints) -> Expected<void> {
        for (size_t i = 0; i < 2; i++) {
            const auto& o = args[1 - i];
            if (is_unknown(args[i]) && !is_unknown(o) && (o->get_type().id == TypeId::numeric || (ints && is_integer(o->get_type().id)))) {
                LOGOS_TRY(args[i], coerce(args[i], unmodified(o->get_type())));
            }
        }
        return {};
    };
    if ((name == "power" || name == "pow") && arity(2, 2)) {
        LOGOS_TRY_VOID(like_other(false));
        LOGOS_TRY_VOID(numeric_arg(0));
        LOGOS_TRY_VOID(numeric_arg(1));
        return binop("^", args[0], args[1]);
    }
    if (name == "mod" && arity(2, 2)) {
        LOGOS_TRY_VOID(like_other(true));
        LOGOS_TRY_VOID(numeric_arg(0));
        LOGOS_TRY_VOID(numeric_arg(1));
        return binop("%", args[0], args[1]);
    }
    if (std::ranges::any_of(args, [](const SExpr& x) { return is_bitstring(x->get_type().id); })) [[unlikely]] {
        LOGOS_TRY(auto r, bit_func(name, args));
        if (r) return r;
    }
    if ((name == "length" || name == "octet_length" || name == "md5") && arity(1, 1) && args[0]->get_type().id == TypeId::bytea) {
        if (name == "md5") return call(Fn::md5, SqlType{TypeId::text}, std::move(args));
        return call(Fn::octet_length, SqlType{TypeId::int4}, std::move(args));
    }
    if ((name == "pg_relation_size" || name == "pg_table_size" || name == "pg_indexes_size" ||
         name == "pg_total_relation_size" || name == "memoria_large_values") && arity(1, 1)) {
        // regclass: a name, or an OID (psql's \dt+ passes pg_class.oid).
        // A name is read as regclass reads one (Q-R19: the raw text was the
        // name, "a.b" quoted or 'G' not folded).
        if (!(is_integer(args[0]->get_type().id) || args[0]->get_type().id == TypeId::oid || is_reg(args[0]->get_type().id))) {
            LOGOS_TRY_VOID(text_arg(0));
            args[0] = call(Fn::reg_in, SqlType{TypeId::regclass}, {args[0]});
        }
        LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::oid}));
        const RelPart part = name == "pg_indexes_size" ? RelPart::indexes
                           : name == "pg_total_relation_size" ? RelPart::total
                           : name == "pg_table_size" ? RelPart::table
                           : name == "memoria_large_values" ? RelPart::large_count : RelPart::heap;
        args.push_back(constant(Value::of_int(TypeId::int4, int64_t(part)), SqlType{TypeId::int4}));
        return call(Fn::relation_size, SqlType{TypeId::int8}, std::move(args));
    }
    if (name == "pg_database_size" && arity(1, 1)) {
        // name or oid (A-R9: psql's \l+ reads it).
        if (is_integer(args[0]->get_type().id) || args[0]->get_type().id == TypeId::oid) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::oid}));
        }
        else {
            LOGOS_TRY_VOID(text_arg(0));
        }
        return call(Fn::database_size, SqlType{TypeId::int8}, std::move(args));
    }
    if (name == "octet_length" && arity(1, 1)) {
        // (character(n)'s own: with its spaces)
        if (args[0]->get_type().id != TypeId::bpchar) { LOGOS_TRY_VOID(text_arg(0)); }
        return call(Fn::octet_length, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "bit_length" && arity(1, 1)) {
        if (args[0]->get_type().id != TypeId::bytea) {
            LOGOS_TRY_VOID(text_arg(0));
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::text}));
        }
        return binop("*", call(Fn::octet_length, SqlType{TypeId::int4}, std::move(args)), constant(Value::of_int(TypeId::int4, 8), SqlType{TypeId::int4}));
    }
    // Dates, times, intervals and bytes (R5).
    auto temporal_arg = [&](size_t i, bool date_as_ts) -> Expected<void> {
        if (is_unknown(args[i])) {
            return sql_error("42725", std::format("function {} is not unique", sig()));
        }
        const TypeId t = args[i]->get_type().id;
        if (!is_datetime(t) && t != TypeId::interval) return nofn();
        if (date_as_ts && t == TypeId::date) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::timestamp}));
        }
        return {};
    };
    auto float_arg = [&](size_t i) -> Expected<void> {
        LOGOS_TRY_VOID(numeric_arg(i));
        LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::float8}));
        return {};
    };
    auto iv_arg = [&](size_t i) -> Expected<void> {
        if (is_unknown(args[i])) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::interval}));
        }
        if (args[i]->get_type().id != TypeId::interval) return nofn();
        return {};
    };
    if ((name == "extract" || name == "date_part") && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(temporal_arg(1, name == "date_part"));
        if (name == "extract") return call(Fn::extract, SqlType{TypeId::numeric}, std::move(args));
        return call(Fn::date_part, SqlType{TypeId::float8}, std::move(args));
    }
    if (name == "date_trunc" && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(temporal_arg(1, false));
        const TypeId t = args[1]->get_type().id;
        if (t == TypeId::time) return nofn();
        if (t == TypeId::date) {
            LOGOS_TRY(args[1], coerce(args[1], SqlType{TypeId::timestamptz}));
        }
        const SqlType rt{args[1]->get_type().id};
        return call(Fn::date_trunc, rt, std::move(args));
    }
    if (name == "isfinite" && arity(1, 1)) {
        // G9: isfinite(date | timestamp | timestamptz | interval); an
        // unknown: ambiguous, as PostgreSQL's.
        if (is_unknown(args[0])) return sql_error_detail_hint("42725", std::format("function {} is not unique", sig()),
                                                              "", "Could not choose a best candidate function. You might need to add explicit type casts.");
        const TypeId t = args[0]->get_type().id;
        if (t != TypeId::date && t != TypeId::timestamp && t != TypeId::timestamptz && t != TypeId::interval) return nofn();
        return call(Fn::isfinite_fn, SqlType{TypeId::boolean}, std::move(args));
    }
    if (name == "timezone" && arity(1, 2)) {
        // G9: AT TIME ZONE and AT LOCAL (PostgreSQL's timestamp_zone,
        // timestamptz_zone, their interval forms): an unknown or a date value
        // is a timestamptz (the preferred type); time's are timetz's (none here).
        const size_t v = args.size() - 1;
        auto missing = [&] { return missing_function((e.qual().empty() ? std::string() : std::string(e.qual()) + ".") + sig(), name, args.size()); };
        {
            const TypeId t = args[v]->get_type().id;
            if (!is_unknown(args[v]) && t != TypeId::date && t != TypeId::time && t != TypeId::timestamp && t != TypeId::timestamptz) {
                return missing();
            }
        }
        if (v == 1) {
            if (is_unknown(args[0])) {
                LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::text}));
            }
            const TypeId z = args[0]->get_type().id;
            if (z != TypeId::text && z != TypeId::varchar && z != TypeId::bpchar && z != TypeId::name && z != TypeId::interval) return missing();
            if (z != TypeId::interval && z != TypeId::text) {
                LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::text}));
            }
        }
        if (is_unknown(args[v]) || args[v]->get_type().id == TypeId::date) {
            LOGOS_TRY(args[v], coerce(args[v], SqlType{TypeId::timestamptz}));
        }
        const TypeId t = args[v]->get_type().id;
        if (t == TypeId::time) return sql_error("0A000", "time with time zone is not supported (AT TIME ZONE of a time)");
        if (t != TypeId::timestamp && t != TypeId::timestamptz) return missing();
        return call(Fn::timezone_fn, SqlType{t == TypeId::timestamp ? TypeId::timestamptz : TypeId::timestamp}, std::move(args));
    }
    // The session's facts and settings (docs/sql-pg-compat-design.md, P4).
    auto fact = [&](SessionFact f, SqlType t) -> Expected<SExpr> {
        args.insert(args.begin(), constant(Value::of_int(TypeId::int4, int64_t(f)), SqlType{TypeId::int4}));
        return call(Fn::session_fact, t, std::move(args));
    };
    if ((name == "current_user" || name == "user" || name == "current_role") && arity(0, 0)) {
        return fact(SessionFact::user, SqlType{TypeId::name});
    }
    if (name == "session_user" && arity(0, 0)) return fact(SessionFact::session_user, SqlType{TypeId::name});
    if ((name == "current_database" || name == "current_catalog") && arity(0, 0)) {
        return fact(SessionFact::database, SqlType{TypeId::name});
    }
    if (name == "current_schema" && arity(0, 0)) {
        return fact(SessionFact::schema, SqlType{TypeId::name});
    }
    if (name == "current_schemas" && arity(1, 1)) {
        LOGOS_TRY(args[0], boolean(args[0], "current_schemas"));
        return fact(SessionFact::schemas, SqlType::array_of(SqlType{TypeId::name}));
    }
    if (name == "version" && arity(0, 0)) {
        return fact(SessionFact::version, SqlType{TypeId::text});
    }
    if (name == "current_setting" && arity(1, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        if (args.size() == 2) {
            LOGOS_TRY(args[1], boolean(args[1], "current_setting"));
        }
        return call(Fn::current_setting, SqlType{TypeId::text}, std::move(args));
    }
    // R1 (docs/sql-fts-extensions-design.md): pg_trgm's functions, while the
    // extension is on (in its schema, or by the search path).
    if (auto tfo = trgm_function(name); !tfo && name.find('.') == std::string::npos && !user_named(name)) {
        // N-R1: pg_trgm's function in a schema off the search path: PostgreSQL's DETAIL.
        static constexpr std::string_view Names[] = {"similarity", "word_similarity", "strict_word_similarity", "similarity_dist",
            "similarity_op", "word_similarity_op", "word_similarity_commutator_op", "word_similarity_dist_op",
            "word_similarity_dist_commutator_op", "strict_word_similarity_op", "strict_word_similarity_commutator_op",
            "strict_word_similarity_dist_op", "strict_word_similarity_dist_commutator_op", "show_limit", "set_limit", "show_trgm"};
        if (std::ranges::contains(Names, name) && st_.catalog().extension("pg_trgm")) {
            return sql_error_detail_hint("42883", std::format("function {} does not exist", sig()),
                                         "A function of that name exists, but it is not in the search_path.",
                                         "");
        }
    }
    else if (tfo) {
        const auto tf = *tfo;
        auto texts = [&](size_t n) -> Expected<void> {
            for (size_t i = 0; i < n; i++) {
                LOGOS_TRY_VOID(text_arg(i));
            }
            return {};
        };
        const SqlType float4{TypeId::float4};
        if (tf.second == 0 && args.empty()) return call(tf.first, float4, std::move(args));
        if (tf.second == 1 && args.size() == 1) {
            if (tf.first == Fn::trgm_set_limit) {
                LOGOS_TRY(args[0], coerce(args[0], float4));
                return call(tf.first, float4, std::move(args));
            }
            LOGOS_TRY_VOID(texts(1));
            return call(tf.first, SqlType::array_of(SqlType{TypeId::text}), std::move(args));
        }
        if (tf.second >= 2 && args.size() == 2) {
            LOGOS_TRY_VOID(texts(2));
            return call(tf.first, tf.second == 2 ? float4 : SqlType{TypeId::boolean}, std::move(args));
        }
    }
    // PostgreSQL's regexp_* (docs/sql-regex-design.md, R2): text arguments, the
    // positions and counts int4; regexp_replace's 4th an int (a start) or text (flags).
    if (name.starts_with("regexp_")) {
        const auto textual = [&](size_t i) { return is_unknown(args[i]) || is_string(args[i]->get_type().id); };
        auto ints = [&](std::initializer_list<size_t> at) -> Expected<void> {
            for (size_t i: at) {
                if (i < args.size()) {
                    LOGOS_TRY_VOID(int_arg(i));
                }
            }
            return {};
        };
        auto texts = [&](std::initializer_list<size_t> at) -> Expected<void> {
            for (size_t i: at) {
                if (i < args.size()) {
                    LOGOS_TRY_VOID(text_arg(i));
                }
            }
            return {};
        };
        const SqlType text{TypeId::text}, int4{TypeId::int4};
        if ((name == "regexp_match" || name == "regexp_split_to_array") && arity(2, 3)) {
            LOGOS_TRY_VOID(texts({0, 1, 2}));
            return call(name == "regexp_match" ? Fn::regexp_match : Fn::regexp_split, SqlType::array_of(text), std::move(args));
        }
        if (name == "regexp_like" && arity(2, 3)) {
            LOGOS_TRY_VOID(texts({0, 1, 2}));
            return call(Fn::regexp_like, SqlType{TypeId::boolean}, std::move(args));
        }
        if (name == "regexp_replace" && arity(3, 6)) {
            LOGOS_TRY_VOID(texts({0, 1, 2}));
            if (args.size() == 4 && textual(3)) {   // an unknown literal: the flags (PostgreSQL's choice)
                LOGOS_TRY_VOID(text_arg(3));
            }
            else {
                LOGOS_TRY_VOID(ints({3, 4}));
                LOGOS_TRY_VOID(texts({5}));
            }
            return call(Fn::regexp_replace, text, std::move(args));
        }
        if (name == "regexp_count" && arity(2, 4)) {
            LOGOS_TRY_VOID(texts({0, 1, 3}));
            LOGOS_TRY_VOID(ints({2}));
            return call(Fn::regexp_count, int4, std::move(args));
        }
        if (name == "regexp_instr" && arity(2, 7)) {
            LOGOS_TRY_VOID(texts({0, 1, 5}));
            LOGOS_TRY_VOID(ints({2, 3, 4, 6}));
            return call(Fn::regexp_instr, int4, std::move(args));
        }
        if (name == "regexp_substr" && arity(2, 6)) {
            LOGOS_TRY_VOID(texts({0, 1, 4}));
            LOGOS_TRY_VOID(ints({2, 3, 5}));
            return call(Fn::regexp_substr, text, std::move(args));
        }
    }
    if (name == "msql_backend_thread" && arity(0, 0)) {
        return call(Fn::backend_thread, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "msql_set_domains" && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(Fn::set_domains, SqlType{TypeId::text}, std::move(args));
    }
    // Sequences (docs/sql-sequences-design.md, SQ1): a regclass, or a name
    // read as regclass reads one ('s', 'public.s').
    {
        const bool seqfn = name == "nextval" || name == "currval" || name == "setval" || name == "pg_sequence_last_value";
        if (seqfn && arity(1, name == "setval" ? 3 : 1) && (name != "setval" || args.size() >= 2)) {
            // A literal name: its sequence's OID now (PostgreSQL's 's'::regclass
            // constant, resolved when parsed: its error at the literal, a
            // serial default's row costs no lookup). A change of the catalog
            // binds the statement again.
            // 'name'::regclass too (SQ3: a serial's and an identity's default,
            // nextval_default's: was looked up at each row, 12k instructions).
            SExpr a0 = args[0];
            if (a0->get_kind() == BK::call && a0->get_fn() == Fn::reg_in && a0->get_type().id == TypeId::regclass && a0->get_args().size() == 1
                && a0->get_args()[0]->get_kind() == BK::constant) {
                a0 = a0->get_args()[0];
            }
            if (a0->get_kind() == BK::constant && !a0->get_val().null && (a0->get_type().id == TypeId::unknown || is_string(a0->get_type().id))) {
                need_literal_schema(a0);   // H-R5
                auto v = row_engine.reg_in(st_, pool_, a0->get_val().s, TypeId::regclass);
                if (!v) {
                    if (auto it = literal_pos_.find(node_id(a0)); it != literal_pos_.end() && !view_depth_) {
                        return Unexpected(with_position(std::move(v.error()), it->second.second));
                    }
                    return Unexpected(std::move(v.error()));
                }
                args[0] = constant(Value::of_int(TypeId::oid, int64_t(reg_oid(v->s))), SqlType{TypeId::oid});
            }
            if (!(is_integer(args[0]->get_type().id) || args[0]->get_type().id == TypeId::oid || is_reg(args[0]->get_type().id))) {
                LOGOS_TRY_VOID(text_arg(0));
                args[0] = call(Fn::reg_in, SqlType{TypeId::regclass}, {args[0]});
            }
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::oid}));
            if (name == "setval") {
                if (is_unknown(args[1]) || is_integer(args[1]->get_type().id)) {
                    LOGOS_TRY(args[1], coerce(args[1], SqlType{TypeId::int8}));
                }
                else {
                    return nofn();
                }
                if (args.size() > 2) {
                    LOGOS_TRY(args[2], coerce(args[2], SqlType{TypeId::boolean}));
                }
                writes_sequences = true;
                return call(Fn::setval, SqlType{TypeId::int8}, std::move(args));
            }
            const Fn f = name == "nextval" ? Fn::nextval : name == "currval" ? Fn::currval : Fn::seq_last_value;
            if (f == Fn::nextval) writes_sequences = true;
            return call(f, SqlType{TypeId::int8}, std::move(args));
        }
        if (name == "lastval" && arity(0, 0)) return call(Fn::lastval, SqlType{TypeId::int8}, std::move(args));
        if (name == "pg_get_serial_sequence" && arity(2, 2)) {
            for (auto& x: args) {
                LOGOS_TRY(x, coerce(x, SqlType{TypeId::text}));
            }
            return call(Fn::serial_sequence, SqlType{TypeId::text}, std::move(args));
        }
    }
    if (name.starts_with("pg_advisory_") || name.starts_with("pg_try_advisory_")) {
        // G13: advisory locks (docs/sql-pg-gaps-design.md).
        static const std::pair<std::string_view, int64_t> fns[] = {
            {"pg_advisory_lock", AdvExcl}, {"pg_advisory_lock_shared", 0},
            {"pg_try_advisory_lock", AdvExcl | AdvTry}, {"pg_try_advisory_lock_shared", AdvTry},
            {"pg_advisory_xact_lock", AdvExcl | AdvXact}, {"pg_advisory_xact_lock_shared", AdvXact},
            {"pg_try_advisory_xact_lock", AdvExcl | AdvXact | AdvTry}, {"pg_try_advisory_xact_lock_shared", AdvXact | AdvTry},
            {"pg_advisory_unlock", AdvExcl | AdvUnlock}, {"pg_advisory_unlock_shared", AdvUnlock},
            {"pg_advisory_unlock_all", AdvAll}};
        const auto* f = std::ranges::find_if(fns, [&](const auto& x) { return x.first == name; });
        if (f != std::end(fns)) {
            const int64_t flags = f->second;
            if (flags == AdvAll ? !args.empty() : (args.size() != 1 && args.size() != 2)) return nofn();
            for (auto& a: args) {
                if (!is_unknown(a) && !is_integer(a->get_type().id)) return nofn();
                if (args.size() == 2 && a->get_type().id == TypeId::int8) return nofn();   // (int4, int4) only
                LOGOS_TRY(a, coerce(a, SqlType{args.size() == 1 ? TypeId::int8 : TypeId::int4}));
            }
            args.insert(args.begin(), constant(Value::of_int(TypeId::int8, flags), SqlType{TypeId::int8}));
            // PostgreSQL's void (the lock functions'): its text is empty, pg_sleep's.
            const bool returns_bool = flags & (AdvTry | AdvUnlock);
            auto r = call(Fn::advisory, SqlType{returns_bool ? TypeId::boolean : TypeId::text}, std::move(args));
            // Volatile: each call its own (random()'s).
            auto c = clone(r);
            own_key(c);
            return c;
        }
    }
    if (name == "pg_sleep" && arity(1, 1)) {
        LOGOS_TRY_VOID(float_arg(0));
        // PostgreSQL's void: its text is empty (the engine has no void type).
        return call(Fn::sleep, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_cancel_backend" && arity(1, 1)) {
        LOGOS_TRY_VOID(int_arg(0));
        return call(Fn::cancel_backend, SqlType{TypeId::boolean}, std::move(args));
    }
    if (name == "pg_terminate_backend" && arity(1, 2)) {
        LOGOS_TRY_VOID(int_arg(0));
        if (args.size() > 1) {
            if (is_unknown(args[1]) || is_integer(args[1]->get_type().id)) {
                LOGOS_TRY(args[1], coerce(args[1], SqlType{TypeId::int8}));
            }
            else {
                return nofn();
            }
        }
        return call(Fn::terminate_backend, SqlType{TypeId::boolean}, std::move(args));
    }
    // Branches (docs/sql-branches-design.md, BR2). Each is a commit of the
    // store of its own, not the statement's (a server runs a statement that
    // names memoria_ on the database's thread: msqld's runs_here).
    if (name == "memoria_branch" && arity(1, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        if (args.size() > 1) {
            LOGOS_TRY_VOID(text_arg(1));
        }
        return call(Fn::branch_create, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "memoria_branch_delete" && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(Fn::branch_delete, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "memoria_checkout" && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(Fn::branch_checkout, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "memoria_branch_reset" && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        return call(Fn::branch_reset, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "memoria_snapshot" && arity(0, 0)) {
        return call(Fn::current_point, SqlType{TypeId::int8}, std::move(args));
    }
    if (name == "memoria_active_branch" && arity(0, 0)) {
        return call(Fn::active_branch, SqlType{TypeId::text}, std::move(args));
    }
    // Reeve for models (docs/reeve-design.md, 11.1).
    for (const auto& [n, f, count]: {std::tuple{"reeve_try", ReeveFn::try_, 1}, {"reeve_report", ReeveFn::report, 0}, {"reeve_with", ReeveFn::with, 2}, {"reeve_why", ReeveFn::why, 2}, {"reeve_interface", ReeveFn::interface, 1}}) {
        if (name != n || !arity(count, count)) continue;
        for (size_t i = 0; i < args.size(); i++) { LOGOS_TRY_VOID(text_arg(i)); }
        // What was tried is undone, and to do it the statement writes.
        if (f == ReeveFn::try_ || f == ReeveFn::why) writes_sequences = true;
        args.insert(args.begin(), constant(Value::of_int(TypeId::int4, int(f)), SqlType{TypeId::int4}));
        return call(Fn::reeve, SqlType{f == ReeveFn::with || f == ReeveFn::why ? TypeId::text : TypeId::jsonb}, std::move(args));
    }
    for (const auto& [n, f]: {std::pair{"reeve_actor_why", ReeveFn::actor_why}, {"reeve_actor_would", ReeveFn::actor_would}}) {
        if (name != n || !arity(2, 2)) continue;
        if (args[0]->get_type().id == TypeId::uuid) {
            auto as = mk(BK::cast, SqlType{TypeId::text});
            as->set_args({args[0]});
            set_key(*as);
            args[0] = std::move(as);
        }
        else { LOGOS_TRY_VOID(text_arg(0)); }
        LOGOS_TRY_VOID(text_arg(1));
        args.insert(args.begin(), constant(Value::of_int(TypeId::int4, int(f)), SqlType{TypeId::int4}));
        return call(Fn::reeve, SqlType{f == ReeveFn::actor_why ? TypeId::text : TypeId::jsonb}, std::move(args));
    }
    // SV2 (docs/reeve-services-design.md): what a service says of itself, as it is kept; `true`: asked now.
    if (name == "reeve_service" && arity(1, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        bool ask = false;
        if (args.size() == 2) {
            LOGOS_TRY(args[1], coerce(args[1], SqlType{TypeId::boolean}));
            if (args[0]->get_kind() != BK::constant || args[1]->get_kind() != BK::constant) {
                return sql_error_detail_hint("0A000", "the arguments of reeve_service(service, ask) have to be written out", "", "SELECT reeve_service('mail', true)");
            }
            const Value of = args[0]->get_val(), v = args[1]->get_val();
            ask = !of.null && !v.null && v.b;
            if (ask) asks_services.emplace_back(of.s);
            args.pop_back();
        }
        if (ask) writes_sequences = true;
        args.insert(args.begin(), constant(Value::of_int(TypeId::int4, int(ReeveFn::service)), SqlType{TypeId::int4}));
        if (ask) args.push_back(constant(Value::of_text(TypeId::text, "ask"), SqlType{TypeId::text}));
        return call(Fn::reeve, SqlType{TypeId::jsonb}, std::move(args));
    }
    if (name == "pg_trigger_depth" && arity(0, 0)) {
        return call(Fn::trigger_depth, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "pg_reload_conf" && arity(0, 0)) {
        return call(Fn::reload_conf, SqlType{TypeId::boolean}, std::move(args));
    }
    if (name == "msql_compare" && arity(0, 1)) {
        if (!args.empty()) { LOGOS_TRY_VOID(text_arg(0)); }
        return call(Fn::compare_copies, SqlType{TypeId::text}, std::move(args));
    }
    // The servers of a group (docs/group-servers-design.md, 4): the number of the one that goes, and the address of the one that comes.
    if (name.starts_with("msql_group_")) {
        const auto number = [&](size_t i) -> Expected<void> {
            if (!is_unknown(args[i]) && !is_integer(args[i]->get_type().id)) return nofn();
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::int8}));
            return {};
        };
        if (name == "msql_group_add" && arity(1, 1)) {
            LOGOS_TRY_VOID(text_arg(0));
            return call(Fn::change_group, SqlType{TypeId::text}, std::move(args));
        }
        if (name == "msql_group_remove" && arity(1, 1)) {
            LOGOS_TRY_VOID(number(0));
            return call(Fn::change_group, SqlType{TypeId::text}, std::move(args));
        }
        if (name == "msql_group_move" && arity(2, 2)) {
            LOGOS_TRY_VOID(number(0));
            LOGOS_TRY_VOID(text_arg(1));
            return call(Fn::move_in_group, SqlType{TypeId::text}, std::move(args));
        }
        if (name == "msql_group_replace" && arity(2, 2)) {
            LOGOS_TRY_VOID(number(0));
            LOGOS_TRY_VOID(text_arg(1));
            return call(Fn::change_group, SqlType{TypeId::text}, std::move(args));
        }
    }
    if (name == "pg_export_snapshot" && arity(0, 0)) {
        return call(Fn::export_snapshot, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_is_in_recovery" && arity(0, 0)) {
        return call(Fn::in_recovery, SqlType{TypeId::boolean}, std::move(args));
    }
    // Places in the log of a group of servers (docs/replica-reads-design.md, 6).
    if (const int which = name == "pg_current_wal_lsn" || name == "pg_current_wal_flush_lsn" || name == "pg_current_wal_insert_lsn" ? 0
            : name == "pg_last_wal_receive_lsn" ? 1 : name == "pg_last_wal_replay_lsn" ? 2 : -1; which >= 0 && arity(0, 0)) {
        args.push_back(constant(Value::of_int(TypeId::int4, which), SqlType{TypeId::int4}));
        return call(Fn::wal_place, SqlType{TypeId::pg_lsn}, std::move(args));
    }
    if (name == "pg_wal_lsn_diff" && arity(2, 2)) {
        for (auto& a: args) { LOGOS_TRY(a, coerce(a, SqlType{TypeId::pg_lsn})); }
        return call(Fn::wal_diff, SqlType{TypeId::numeric}, std::move(args));
    }
    if (name == "pg_last_xact_replay_timestamp" && arity(0, 0)) {
        return constant(Value::null_of(TypeId::timestamptz), SqlType{TypeId::timestamptz});
    }
    if (name == "pg_backend_pid" && arity(0, 0)) {
        return call(Fn::backend_pid, SqlType{TypeId::int4}, std::move(args));
    }
    // LISTEN / NOTIFY (docs/sql-notify-design.md).
    if (name == "pg_notify" && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        // PostgreSQL's void: its text is empty (the engine has no void type).
        return call(Fn::notify, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_notification_queue_usage" && arity(0, 0)) {
        // An inbox is a session's own: no shared queue fills.
        return constant(Value::of_float(TypeId::float8, 0.0), SqlType{TypeId::float8});
    }
    if (name == "set_config" && arity(3, 3)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        LOGOS_TRY(args[2], boolean(args[2], "set_config"));
        return call(Fn::set_config, SqlType{TypeId::text}, std::move(args));
    }
    // The catalog's functions (P4).
    if (name == "pg_typeof" && arity(1, 1)) {
        SqlType at = args[0]->get_type();
        if (at.id == TypeId::unknown) at = SqlType{TypeId::unknown};
        const auto text = pool_.keep(make_reg(pg_type_oid(at), at.id == TypeId::unknown ? std::string("unknown") : type_name(unmodified(at))));
        return constant(Value::of_text(TypeId::regtype, text), SqlType{TypeId::regtype});
    }
    auto oid_arg = [&](size_t i) -> Expected<void> {
        if (is_unknown(args[i]) || is_integer(args[i]->get_type().id) || is_reg(args[i]->get_type().id)) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::oid}));
        }
        if (args[i]->get_type().id != TypeId::oid) return nofn();
        return {};
    };
    // PostgreSQL's to_regclass ... : the name's object, NULL when there is
    // none (Q-R19: psycopg's TypeInfo.fetch reads to_regtype).
    if ((name == "to_regclass" || name == "to_regtype" || name == "to_regnamespace" || name == "to_regproc"
         || name == "to_regprocedure") && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        const TypeId to = name == "to_regclass" ? TypeId::regclass : name == "to_regtype" ? TypeId::regtype
                        : name == "to_regnamespace" ? TypeId::regnamespace
                        : name == "to_regprocedure" ? TypeId::regprocedure : TypeId::regproc;
        return call(Fn::to_reg, SqlType{to}, std::move(args));
    }
    // PostgreSQL's soft input errors: the type's input on the text, the type named
    // by a constant (parseTypeString's: a type name as a cast takes it).
    if ((name == "pg_input_is_valid" || name == "pg_input_error_info") && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        if (args[1]->get_kind() != BK::constant || args[1]->get_val().null) {
            return sql_error("0A000", std::format("{}: the type must be a constant", name));
        }
        const std::string tn(args[1]->get_val().s);
        auto stmts = parse_sql(std::format("SELECT NULL::{}", tn));
        ExprRef cast;
        if (stmts && stmts->size() == 1 && statement_query(*(*stmts)[0]) && statement_query(*(*stmts)[0])->items().size() == 1) {
            const ExprRef x = statement_query(*(*stmts)[0])->items()[0].expr();
            if (x && x.kind() == EK::cast) cast = x;
        }
        if (!cast) return sql_error("42601", std::format("invalid type name \"{}\"", tn));
        LOGOS_TRY(auto ty, type_named(cast.type(), &st_.catalog()));
        // The name's text stays (the function is strict), the node's type the type's.
        auto named = clone(args[1]);
        named->set_type(ty);
        args[1] = std::move(named);
        if (name == "pg_input_is_valid") return call(Fn::input_is_valid, SqlType{TypeId::boolean}, std::move(args));
        const SqlType text{TypeId::text};
        static const int32_t shape = record_shape(std::array{RecordField{"message", text}, RecordField{"detail", text},
                                                             RecordField{"hint", text}, RecordField{"sql_error_code", text}});
        return call(Fn::input_error_info, SqlType{TypeId::record, shape}, std::move(args));
    }
    if (name == "\x01multirange_array" && args.size() == 1) {
        // G14: nummultirange(VARIADIC ranges): the array of the type's ranges.
        const auto rt = range_type_named(st_, e.text());
        if (!rt) return no_function_for(e.text(), args);
        const SqlType arr{TypeId::array, rt->mod, TypeId::range};
        if (is_unknown(args[0])) { LOGOS_TRY(args[0], coerce(args[0], arr)); }
        if (args[0]->get_type() != arr) return no_function_for(e.text(), args);
        return range_call_expr(int32_t(RangeFn::from_array), *rt, std::move(args));
    }
    // G14: the range types' constructors and functions.
    if (auto rt = range_type_named(st_, name)) {
        const auto& d = range_desc(rt->mod);
        if (rt->id == TypeId::range) {
            // A type's name as a function of a value of it: a cast (PostgreSQL's func_get_detail).
            if (args.size() == 1 && (args[0]->get_type() == *rt || is_unknown(args[0]))) return coerce(args[0], *rt);
            if (args.size() < 2 || args.size() > 3) return no_function_for(name, args);
            for (size_t i = 0; i < 2; i++) {
                // H-R9: the constructor's arguments by implicit casts only
                // (int4range(1.5, 2.5) has no function).
                // A ROW(...) to the composite subtype is coerce_record's (a match).
                const bool row_to_composite = args[i]->get_type().id == TypeId::record && d.subtype.id == TypeId::record;
                if (!row_to_composite && !implicit_cast(args[i]->get_type(), d.subtype)) return no_function_for(name, args);
                auto c = coerce(args[i], d.subtype);
                if (!c) return no_function_for(name, args);
                args[i] = *c;
            }
            if (args.size() == 3) {
                auto c = coerce(args[2], SqlType{TypeId::text});
                if (!c) return no_function_for(name, args);
                args[2] = *c;
            }
            // H-R9: a user range over a domain: the bounds pass the domain's
            // checks (range_constructor's input of the subtype).
            if (rt->mod >= BuiltinRanges) {
                std::string_view rs, rn = name;
                if (const auto dot = rn.rfind('.'); dot != std::string_view::npos) {
                    rs = rn.substr(0, dot);
                    rn.remove_prefix(dot + 1);
                }
                if (auto ut = st_.catalog().user_type_def(rs, rn); ut && ut->kind == 'r') {
                    if (auto dom = domain_named(ut->base_name, &st_.catalog())) {
                        for (size_t i = 0; i < 2; i++) {
                            LOGOS_TRY(args[i], domain_checked(std::move(args[i]), *dom));
                        }
                    }
                }
            }
            return call(Fn::range_ctor, *rt, std::move(args));
        }
        const SqlType one{TypeId::range, rt->mod};
        for (auto& a: args) {
            if (!(a->get_type() == one || is_unknown(a))) return no_function_for(name, args);
            LOGOS_TRY(a, coerce(a, one));
        }
        return call(Fn::multirange_ctor, *rt, std::move(args));
    }
    if (args.size() == 2 && (ranged(args[0]->get_type()) || ranged(args[1]->get_type()))
        && (name.starts_with("range_") || name.starts_with("multirange_") || name.starts_with("elem_"))) {
        // The operators' functions (range_contains, multirange_overlaps_range, elem_contained_by_range, ...).
        static const std::pair<std::string_view, std::string_view> verbs[] = {
            {"eq", "="}, {"ne", "<>"}, {"lt", "<"}, {"le", "<="}, {"gt", ">"}, {"ge", ">="},
            {"contains", "@>"}, {"contained_by", "<@"}, {"overlaps", "&&"}, {"before", "<<"}, {"after", ">>"},
            {"overleft", "&<"}, {"overright", "&>"}, {"adjacent", "-|-"}, {"union", "+"}, {"intersect", "*"}, {"minus", "-"},
            {"cmp", ""}};
        std::string_view rest = std::string_view(name).substr(name.find('_') + 1);
        for (auto [verb, op]: verbs) {
            if (!rest.starts_with(verb)) continue;
            const auto tail = rest.substr(verb.size());
            if (!(tail.empty() || tail == "_elem" || tail == "_range" || tail == "_multirange")) continue;
            if (op.empty()) {
                LOGOS_TRY(auto eq, range_binop("=", args[0], args[1]));
                return range_call_expr(int32_t(RangeFn::cmp), SqlType{TypeId::int4}, {eq->get_args()[0], eq->get_args()[1]});
            }
            return range_binop(op, args[0], args[1]);
        }
    }
    if (!args.empty() && ranged(args[0]->get_type())) {
        static const std::pair<std::string_view, RangeFn> unary[] = {
            {"lower", RangeFn::lower}, {"upper", RangeFn::upper}, {"isempty", RangeFn::isempty},
            {"lower_inc", RangeFn::lower_inc}, {"upper_inc", RangeFn::upper_inc}, {"lower_inf", RangeFn::lower_inf},
            {"upper_inf", RangeFn::upper_inf}};
        const SqlType t = args[0]->get_type();
        const auto& d = range_desc(t.mod);
        for (auto [n, f]: unary) {
            if (name == n && args.size() == 1) {
                const SqlType rt = f == RangeFn::lower || f == RangeFn::upper ? d.subtype : SqlType{TypeId::boolean};
                return range_call_expr(int32_t(f), rt, std::move(args));
            }
        }
        if (name == "range_merge") {
            if (args.size() == 1 && t.id == TypeId::multirange) {
                return range_call_expr(int32_t(RangeFn::merge), SqlType{TypeId::range, t.mod}, std::move(args));
            }
            if (args.size() == 2 && t.id == TypeId::range) {
                if (is_unknown(args[1])) { LOGOS_TRY(args[1], coerce(args[1], t)); }
                if (args[1]->get_type() != t) return no_function_for(name, args);
                return range_call_expr(int32_t(RangeFn::merge), t, std::move(args));
            }
        }
        if (name == "multirange" && args.size() == 1 && t.id == TypeId::range) {
            return range_call_expr(int32_t(RangeFn::to_multirange), SqlType{TypeId::multirange, t.mod}, std::move(args));
        }
    }
    if ((name == "enum_first" || name == "enum_last" || name == "enum_range") && arity(1, 2)) {
        // G3a: of the argument's enum type (its value read by enum_range of two only).
        auto no_function = [&](std::string_view n, const std::vector<SExpr>& as) -> Unexpected {
            std::string sig;
            for (const auto& a: as) sig += (sig.empty() ? "" : ", ") + tname(a->get_type());
            return sql_error_detail_hint("42883", std::format("function {}({}) does not exist", n, sig),
                                         "No function of that name accepts the given argument types.",
                                         "You might need to add explicit type casts.");
        };
        if (args.size() == 2 && name != "enum_range") return no_function(name, args);
        if (args.size() == 2) {
            if (is_unknown(args[0]) && args[1]->get_type().id == TypeId::enum_) { LOGOS_TRY(args[0], coerce(args[0], args[1]->get_type())); }
            if (is_unknown(args[1]) && args[0]->get_type().id == TypeId::enum_) { LOGOS_TRY(args[1], coerce(args[1], args[0]->get_type())); }
        }
        for (const auto& a: args) {
            if (a->get_type().id != TypeId::enum_) return no_function(name, args);
        }
        const SqlType et = args[0]->get_type();
        if (args.size() == 2 && enum_desc(args[1]->get_type().mod).oid != enum_desc(et.mod).oid) {
            return sql_error_detail("42804", "arguments declared \"anyenum\" are not all alike",
                                    std::format("{} versus {}", type_name(et), type_name(args[1]->get_type())));
        }
        const auto& d = enum_desc(et.mod);
        if (args.size() == 2) return call(Fn::enum_range, SqlType::array_of(et), std::move(args));
        if (name == "enum_range") {
            ArrayBuilder ab(TypeId::enum_);
            for (const auto& l: d.labels) ab.push(Value::of_text(TypeId::enum_, l.value));
            return constant(std::move(ab).value(pool_), SqlType::array_of(et));
        }
        if (d.labels.empty()) return Unexpected(unplaced(sql_error("55000", std::format("enum {} contains no values", d.name)).error()));
        return constant(Value::of_text(TypeId::enum_, name == "enum_first" ? d.labels.front().value : d.labels.back().value), et);
    }
    if (name == "quote_ident" && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(Fn::quote_ident, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "format_type" && arity(2, 2)) {
        LOGOS_TRY_VOID(oid_arg(0));
        LOGOS_TRY_VOID(int_arg(1));
        return call(Fn::format_type, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_collation_for" && args.size() == 1) {
        // G15: COLLATION FOR (x): its collation's name, quoted as an identifier.
        const auto& a = args[0];
        if (is_unknown(a)) return constant(Value::null_of(TypeId::text), SqlType{TypeId::text});
        if (!collatable(a->get_type())) {
            // H-R10: pg_collation_for's own error, no position.
            return Unexpected(unplaced(sql_error("42804", std::format("collations are not supported by type {}", tname(a->get_type()))).error()));
        }
        if (a->get_type().coll == CollIndeterminate) return constant(Value::null_of(TypeId::text), SqlType{TypeId::text});
        const auto& d = collation_desc(a->get_type().coll);
        const bool plain = std::ranges::all_of(d.name, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; })
                        && d.name != "default";
        return constant(Value::of_text(TypeId::text, pool_.keep(plain ? d.name : "\"" + d.name + "\"")), SqlType{TypeId::text});
    }
    if (name == "pg_get_indexdef" && arity(1, 3)) {
        LOGOS_TRY_VOID(oid_arg(0));
        if (args.size() > 1) {
            LOGOS_TRY_VOID(int_arg(1));
        }
        if (args.size() > 2) {
            LOGOS_TRY(args[2], boolean(args[2], "pg_get_indexdef"));
        }
        return call(Fn::pg_get_indexdef, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_get_expr" && arity(2, 3)) {
        // The catalog keeps an expression as its text (pg_attrdef.adbin, P5).
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(oid_arg(1));
        return args[0];
    }
    if (name == "pg_get_triggerdef" && arity(1, 2)) {
        // F5: the trigger's CREATE TRIGGER (trigger_def), NULL for no trigger's OID.
        LOGOS_TRY_VOID(oid_arg(0));
        if (args.size() > 1) {
            LOGOS_TRY(args[1], boolean(args[1], "pg_get_triggerdef"));
        }
        return call(Fn::pg_get_triggerdef, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_get_constraintdef" && arity(1, 2)) {
        LOGOS_TRY_VOID(oid_arg(0));
        if (args.size() > 1) {
            LOGOS_TRY(args[1], boolean(args[1], "pg_get_constraintdef"));
        }
        return call(Fn::pg_get_constraintdef, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "pg_get_function_arguments" || name == "pg_get_function_identity_arguments") && arity(1, 1)) {
        LOGOS_TRY_VOID(oid_arg(0));
        args.push_back(constant(Value::of_int(TypeId::int4, name == "pg_get_function_identity_arguments"), SqlType{TypeId::int4}));
        return call(Fn::function_args, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_size_pretty" && arity(1, 1)) {
        if (!is_unknown(args[0]) && !is_integer(args[0]->get_type().id)) return nofn();
        LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::int8}));
        return call(Fn::size_pretty, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_get_functiondef" && arity(1, 1)) {
        LOGOS_TRY_VOID(oid_arg(0));
        return call(Fn::functiondef, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_get_function_sqlbody" && arity(1, 1)) {   // docs/sql-pg-dump-design.md
        LOGOS_TRY_VOID(oid_arg(0));
        return call(Fn::function_sqlbody, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "pg_get_function_result" && arity(1, 1)) {
        LOGOS_TRY_VOID(oid_arg(0));
        return call(Fn::function_result, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "pg_function_is_visible" || name == "pg_operator_is_visible" || name == "pg_opclass_is_visible"
         || name == "pg_opfamily_is_visible" || name == "pg_conversion_is_visible" || name == "pg_collation_is_visible"
         || name == "pg_statistics_obj_is_visible" || name == "pg_ts_parser_is_visible" || name == "pg_ts_dict_is_visible"
         || name == "pg_ts_template_is_visible" || name == "pg_ts_config_is_visible")
        && arity(1, 1)) {
        // Every such object is in pg_catalog, searched first: true for one
        // there is, NULL for an OID of none (PostgreSQL's).
        LOGOS_TRY_VOID(oid_arg(0));
        if (name == "pg_function_is_visible" || name == "pg_collation_is_visible" || name.starts_with("pg_ts_")) {
            // 0 a function, 1 a collation; FTS3: 'p', 't', 'd', 'c' a text search object.
            const int k = name == "pg_function_is_visible"    ? 0
                          : name == "pg_collation_is_visible" ? 1
                          : name == "pg_ts_parser_is_visible" ? 'p'
                          : name == "pg_ts_template_is_visible" ? 't'
                          : name == "pg_ts_dict_is_visible"   ? 'd'
                                                              : 'c';
            args.push_back(constant(Value::of_int(TypeId::int4, k), SqlType{TypeId::int4}));
            return call(Fn::object_visible, SqlType{TypeId::boolean}, std::move(args));
        }
        return constant(Value::null_of(TypeId::boolean), SqlType{TypeId::boolean});
    }
    if (name == "amvalidate" && arity(1, 1)) {
        // An operator class's check (PostgreSQL's opclass validators): the engine's
        // are built in, each valid.
        LOGOS_TRY_VOID(oid_arg(0));
        return constant(Value::of_bool(true), SqlType{TypeId::boolean});
    }
    if (name == "pg_get_viewdef" && arity(1, 2)) {
        // (oid | regclass [, pretty]); a view's name as text: looked up as regclass.
        if (is_string(args[0]->get_type().id)) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::regclass}));
        }
        LOGOS_TRY_VOID(oid_arg(0));
        if (args.size() > 1) {
            // pretty (boolean), or a wrap column (integer: pg_get_viewdef_wrap's, pretty; its
            // targets a line each, as wrap 0 has them).
            if (is_integer(args[1]->get_type().id)) {
                args[1] = constant(Value::of_bool(true), SqlType{TypeId::boolean});
            }
            else {
                LOGOS_TRY(args[1], boolean(args[1], "pg_get_viewdef"));
            }
        }
        return call(Fn::get_viewdef, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "satisfies_hash_partition" && args.size() >= 3) {
        // N-R5: a hash partition's constraint (partbounds.c's): its relation,
        // modulus and remainder, then the row's key values.
        if (is_unknown(args[0]) || is_integer(args[0]->get_type().id) || is_reg(args[0]->get_type().id)) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::oid}));
        }
        if (args[0]->get_type().id != TypeId::oid) return nofn();
        for (size_t i = 1; i < 3; i++) {
            if (is_unknown(args[i]) || args[i]->get_type().id == TypeId::int2) { LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::int4})); }
            if (args[i]->get_type().id != TypeId::int4) return nofn();
        }
        args.insert(args.begin() + 1, constant(Value::of_int(TypeId::int4, 4), SqlType{TypeId::int4}));
        return call(Fn::partition_info, SqlType{TypeId::boolean}, std::move(args));
    }
    if ((name == "pg_get_partkeydef" || name == "pg_get_partition_constraintdef" || name == "pg_partition_root") && arity(1, 1)) {
        // P1b: a partitioned table's key, a partition's constraint, a tree's root.
        if (name == "pg_partition_root") {
            if (is_unknown(args[0])) {
                LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::regclass}));
            }
            if (is_integer(args[0]->get_type().id) || is_reg(args[0]->get_type().id)) {
                LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::oid}));
            }
            if (args[0]->get_type().id != TypeId::oid) return nofn();
        }
        else {
            LOGOS_TRY_VOID(oid_arg(0));
        }
        const int op = name == "pg_get_partkeydef" ? 0 : name == "pg_get_partition_constraintdef" ? 1 : 2;
        args.push_back(constant(Value::of_int(TypeId::int4, op), SqlType{TypeId::int4}));
        return call(Fn::partition_info, SqlType{op == 2 ? TypeId::regclass : TypeId::text}, std::move(args));
    }
    if ((name == "pg_get_statisticsobjdef_columns" || name == "pg_get_statisticsobjdef"
         || name == "pg_get_ruledef"
         || name == "pg_get_publication_tables")
        && arity(1, 2)) {
        // Definitions of objects the engine has none of: NULL, PostgreSQL's for
        // an OID of no such object (psql's \d names them).
        LOGOS_TRY_VOID(oid_arg(0));
        return constant(Value::null_of(TypeId::text), SqlType{TypeId::text});
    }
    if (name == "pg_relation_is_publishable" && arity(1, 1)) {
        // A user's table is (no publications exist to say otherwise).
        LOGOS_TRY_VOID(oid_arg(0));
        return constant(Value::of_bool(true), SqlType{TypeId::boolean});
    }
    if (name == "pg_encoding_to_char" && arity(1, 1)) {
        LOGOS_TRY_VOID(int_arg(0));
        return call(Fn::encoding_to_char, SqlType{TypeId::name}, std::move(args));
    }
    if (name == "pg_get_userbyid" && arity(1, 1)) {
        // One role, the bootstrap superuser's OID (10): the session's user.
        LOGOS_TRY_VOID(oid_arg(0));
        return call(Fn::get_userbyid, SqlType{TypeId::name}, std::move(args));
    }
    if (name == "pg_is_other_temp_schema" && arity(1, 1)) {
        LOGOS_TRY_VOID(oid_arg(0));
        return call(Fn::is_other_temp_schema, SqlType{TypeId::boolean}, std::move(args));
    }
    if (name == "pg_my_temp_schema" && arity(0, 0)) {
        // The session's temporary schema (0: none yet); a plan is bound again when it changes.
        const auto oid = st_.catalog().schema_oid("pg_temp");
        return constant(Value::of_int(TypeId::oid, oid ? st_.catalog().pg_oid(*oid) : 0), SqlType{TypeId::oid});
    }
    if (name == "pg_relation_is_updatable" && arity(2, 2)) {   // P1a
        LOGOS_TRY_VOID(oid_arg(0));
        LOGOS_TRY(args[1], boolean(args[1], "pg_relation_is_updatable"));
        return call(Fn::relation_is_updatable, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "pg_column_is_updatable" && arity(3, 3)) {   // P1a
        LOGOS_TRY_VOID(oid_arg(0));
        LOGOS_TRY_VOID(int_arg(1));
        LOGOS_TRY(args[2], boolean(args[2], "pg_column_is_updatable"));
        return call(Fn::column_is_updatable, SqlType{TypeId::boolean}, std::move(args));
    }
    if ((name == "pg_table_is_visible" || name == "pg_type_is_visible") && arity(1, 1)) {
        LOGOS_TRY_VOID(oid_arg(0));
        return call(name == "pg_table_is_visible" ? Fn::table_is_visible : Fn::type_is_visible, SqlType{TypeId::boolean},
                    std::move(args));
    }
    if ((name == "obj_description" && arity(1, 2)) || (name == "col_description" && arity(2, 2))
        || (name == "shobj_description" && arity(2, 2))) {
        // G10: the comments (COMMENT ON): (kind 0 obj, 1 col, 2 shobj; the OID;
        // the catalog's name or the column's number).
        LOGOS_TRY_VOID(oid_arg(0));
        if (args.size() == 2) {
            if (name == "col_description") {
                if (is_unknown(args[1]) || is_integer(args[1]->get_type().id)) {
                    LOGOS_TRY(args[1], coerce(args[1], SqlType{TypeId::int4}));
                }
                if (args[1]->get_type().id != TypeId::int4) return nofn();
            }
            else {
                LOGOS_TRY_VOID(text_arg(1));
            }
        }
        const int64_t kind = name == "obj_description" ? 0 : name == "col_description" ? 1 : 2;
        args.insert(args.begin(), constant(Value::of_int(TypeId::int4, kind), SqlType{TypeId::int4}));
        return call(Fn::description_fn, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "row_security_active" && arity(1, 1)) {
        // G16: the table's policies apply to the current user (check_enable_rls, no error).
        const auto t = args[0]->get_type().id;
        if (!(t == TypeId::oid || is_integer(t) || is_reg(t))) { LOGOS_TRY(args[0], coerce(std::move(args[0]), SqlType{TypeId::text})); }
        return fact(SessionFact::rls_active, SqlType{TypeId::boolean});
    }
    if ((name == "has_table_privilege" || name == "has_schema_privilege" || name == "has_database_privilege"
         || name == "has_column_privilege" || name == "has_function_privilege" || name == "has_any_column_privilege"
         || name == "has_tablespace_privilege" || name == "has_sequence_privilege" || name == "has_type_privilege"
         || name == "has_language_privilege" || name == "has_server_privilege" || name == "has_foreign_data_wrapper_privilege")
        && arity(2, 4)) {
        // G7b: the session's answer.
        const char what = name == "has_table_privilege" ? 't' : name == "has_column_privilege" ? 'c' : name == "has_any_column_privilege" ? 'a'
                        : name == "has_sequence_privilege" ? 's' : name == "has_schema_privilege" ? 'n' : name == "has_database_privilege" ? 'd'
                        : name == "has_function_privilege" ? 'f' : name == "has_type_privilege" ? 'T' : name == "has_language_privilege" ? 'l'
                        : name == "has_server_privilege" ? 'S' : name == "has_foreign_data_wrapper_privilege" ? 'F' : 'p';
        const size_t own = what == 'c' ? 3 : 2;   // the arguments but the user
        if (args.size() == own || args.size() == own + 1) {
            if (args.size() == own) args.insert(args.begin(), constant(Value::of_text(TypeId::text, ""), SqlType{TypeId::text}));
            for (size_t i = 0; i < args.size(); i++) {
                const auto t = args[i]->get_type().id;
                const bool last = i + 1 == args.size();
                if (!last && (t == TypeId::oid || is_integer(t) || is_reg(t))) continue;
                LOGOS_TRY(args[i], coerce(std::move(args[i]), SqlType{TypeId::text}));
            }
            args.insert(args.begin(), constant(Value::of_int(TypeId::int4, what), SqlType{TypeId::int4}));
            return call(Fn::has_privilege, SqlType{TypeId::boolean}, std::move(args));
        }
    }
    if (name == "acldefault" && arity(2, 2)) {
        LOGOS_TRY(args[0], coerce(std::move(args[0]), SqlType{TypeId::text}));
        LOGOS_TRY_VOID(oid_arg(1));
        return call(Fn::acl_default_fn, SqlType::array_of(SqlType{TypeId::aclitem}), std::move(args));
    }
    if (name == "makeaclitem" && arity(4, 4)) {
        LOGOS_TRY_VOID(oid_arg(0));
        LOGOS_TRY_VOID(oid_arg(1));
        LOGOS_TRY(args[2], coerce(std::move(args[2]), SqlType{TypeId::text}));
        LOGOS_TRY(args[3], coerce(std::move(args[3]), SqlType{TypeId::boolean}));
        return call(Fn::makeaclitem, SqlType{TypeId::aclitem}, std::move(args));
    }
    if (name == "aclcontains" && arity(2, 2)) {
        LOGOS_TRY(args[0], coerce(std::move(args[0]), SqlType::array_of(SqlType{TypeId::aclitem})));
        LOGOS_TRY(args[1], coerce(std::move(args[1]), SqlType{TypeId::aclitem}));
        return call(Fn::aclcontains, SqlType{TypeId::boolean}, std::move(args));
    }
    if (name == "pg_tablespace_location" && arity(1, 1)) {
        // pg_default and pg_global are the data directory's: '' (PostgreSQL's).
        return constant(Value::of_text(TypeId::text, ""), SqlType{TypeId::text});
    }
    if (name == "pg_has_role" && arity(2, 3)) {
        // G7: the session's answer (a predefined role pg_*: a superuser's).
        if (args.size() == 2) args.insert(args.begin(), constant(Value::of_text(TypeId::text, ""), SqlType{TypeId::text}));
        for (size_t i = 0; i < 3; i++) {
            const auto t = args[i]->get_type().id;
            if (i < 2 && (t == TypeId::oid || t == TypeId::int4 || t == TypeId::int8)) continue;
            LOGOS_TRY(args[i], coerce(std::move(args[i]), SqlType{TypeId::text}));
        }
        return call(Fn::pg_has_role, SqlType{TypeId::boolean}, std::move(args));
    }
    if ((name == "now" || name == "transaction_timestamp" || name == "statement_timestamp" || name == "clock_timestamp"
         || name == "current_timestamp" || name == "localtimestamp" || name == "current_date" || name == "localtime")
        && arity(0, 0)) {
        const TypeId t = name == "current_date" ? TypeId::date : name == "localtimestamp" ? TypeId::timestamp
                       : name == "localtime" ? TypeId::time : TypeId::timestamptz;
        return call(name == "statement_timestamp" ? Fn::stmt_now : Fn::now_fn, SqlType{t}, std::move(args));
    }
    if (name == "make_date" && arity(3, 3)) {
        for (size_t i = 0; i < 3; i++) {
            LOGOS_TRY_VOID(int_arg(i));
        }
        return call(Fn::make_date, SqlType{TypeId::date}, std::move(args));
    }
    if (name == "make_time" && arity(3, 3)) {
        LOGOS_TRY_VOID(int_arg(0));
        LOGOS_TRY_VOID(int_arg(1));
        LOGOS_TRY_VOID(float_arg(2));
        return call(Fn::make_time, SqlType{TypeId::time}, std::move(args));
    }
    if ((name == "make_timestamp" || name == "make_timestamptz") && arity(6, 6)) {
        for (size_t i = 0; i < 5; i++) {
            LOGOS_TRY_VOID(int_arg(i));
        }
        LOGOS_TRY_VOID(float_arg(5));
        return call(Fn::make_timestamp, SqlType{name == "make_timestamp" ? TypeId::timestamp : TypeId::timestamptz},
                    std::move(args));
    }
    if (name == "to_timestamp" && arity(1, 1)) {
        LOGOS_TRY_VOID(float_arg(0));
        return call(Fn::to_timestamp, SqlType{TypeId::timestamptz}, std::move(args));
    }
    if (name == "to_timestamp" && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        return call(Fn::to_timestamp_fmt, SqlType{TypeId::timestamptz}, std::move(args));
    }
    if (name == "to_date" && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        return call(Fn::to_date_fmt, SqlType{TypeId::date}, std::move(args));
    }
    if (name == "to_char" && arity(2, 2)) {
        // PostgreSQL's to_char of a timestamp, a timestamptz (a date's, the
        // preferred type's) or an interval (a time's); a number's is F31's.
        if (is_unknown(args[0])) {
            return sql_error_detail_hint("42725", std::format("function {} is not unique", sig()), "Could not choose a best candidate function.",
                                         "You might need to add explicit type casts.");
        }
        LOGOS_TRY_VOID(text_arg(1));
        const TypeId t0 = args[0]->get_type().id;
        if (t0 == TypeId::date) {
            // As a timestamp: PostgreSQL's timestamptz is the date's local
            // midnight, here UTC's (values in UTC, Q-R13's open item), which
            // the session's zone shifted to the day before (Q-R35).
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::timestamp}));
        }
        else if (t0 == TypeId::time) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::interval}));
        }
        else if (t0 != TypeId::timestamp && t0 != TypeId::timestamptz && t0 != TypeId::interval) {
            return nofn();
        }
        return call(Fn::to_char_fn, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "age" && args.size() == 1 && args[0]->get_type().id == TypeId::xid) {
        // PB5: age(xid) int4 (xid_age): msqld numbers no transactions, the
        // permanent ones' (0 to 2) INT_MAX as PostgreSQL's, another's 0.
        return call(Fn::xid_age, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "age" && arity(1, 2)) {
        for (size_t i = 0; i < args.size(); i++) {
            if (is_unknown(args[i])) {
                LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::timestamptz}));
            }
            LOGOS_TRY_VOID(temporal_arg(i, true));
            if (args[i]->get_type().id != TypeId::timestamp && args[i]->get_type().id != TypeId::timestamptz) return nofn();
        }
        if (args.size() == 2) {
            auto c = datetime_common(args[0]->get_type().id, args[1]->get_type().id);
            LOGOS_TRY(args[0], coerce(args[0], SqlType{*c}));
            LOGOS_TRY(args[1], coerce(args[1], SqlType{*c}));
        }
        return call(Fn::age, SqlType{TypeId::interval}, std::move(args));
    }
    if (name == "make_interval" && arity(0, 7)) {
        // H-R6: PostgreSQL's make_interval(years, months, weeks, days, hours,
        // mins int4, secs float8), its arguments' defaults 0.
        while (args.size() < 7) {
            args.push_back(args.size() < 6 ? constant(Value::of_int(TypeId::int4, 0), SqlType{TypeId::int4})
                                           : constant(Value::of_float(TypeId::float8, 0.0), SqlType{TypeId::float8}));
        }
        for (size_t i = 0; i < 6; i++) {
            LOGOS_TRY_VOID(int_arg(i));
        }
        LOGOS_TRY_VOID(float_arg(6));
        return call(Fn::make_interval, SqlType{TypeId::interval}, std::move(args));
    }
    if (name == "date_bin" && arity(3, 3)) {
        // H-R6: date_bin(interval, timestamp, timestamp) and its timestamptz
        // form (the preferred type's for unknowns and dates).
        LOGOS_TRY_VOID(iv_arg(0));
        TypeId t = TypeId::timestamptz;
        const TypeId t1 = is_unknown(args[1]) ? TypeId::unknown : args[1]->get_type().id;
        const TypeId t2 = is_unknown(args[2]) ? TypeId::unknown : args[2]->get_type().id;
        auto ok = [](TypeId x) { return x == TypeId::unknown || x == TypeId::date || x == TypeId::timestamp || x == TypeId::timestamptz; };
        if (!ok(t1) || !ok(t2)) return nofn();
        // The timestamptz form for a timestamptz argument (a timestamp's
        // cast to it is implicit, not back), else the timestamp form for a
        // timestamp one, else the preferred type's.
        if (t1 != TypeId::timestamptz && t2 != TypeId::timestamptz && (t1 == TypeId::timestamp || t2 == TypeId::timestamp)) {
            t = TypeId::timestamp;
        }
        LOGOS_TRY(args[1], coerce(args[1], SqlType{t}));
        LOGOS_TRY(args[2], coerce(args[2], SqlType{t}));
        return call(Fn::date_bin, SqlType{t}, std::move(args));
    }
    if ((name == "justify_days" || name == "justify_hours" || name == "justify_interval") && arity(1, 1)) {
        LOGOS_TRY_VOID(iv_arg(0));
        const Fn fn = name == "justify_days" ? Fn::justify_days : name == "justify_hours" ? Fn::justify_hours : Fn::justify_interval;
        return call(fn, SqlType{TypeId::interval}, std::move(args));
    }
    if (name == "encode" && arity(2, 2)) {
        if (is_unknown(args[0])) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::bytea}));
        }
        if (args[0]->get_type().id != TypeId::bytea) return nofn();
        LOGOS_TRY_VOID(text_arg(1));
        return call(Fn::encode, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "decode" && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        return call(Fn::decode, SqlType{TypeId::bytea}, std::move(args));
    }
    if (name == "get_byte" && arity(2, 2)) {
        if (is_unknown(args[0])) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::bytea}));
        }
        if (args[0]->get_type().id != TypeId::bytea) return nofn();
        LOGOS_TRY_VOID(int_arg(1));
        return call(Fn::get_byte, SqlType{TypeId::int4}, std::move(args));
    }
    if ((name == "length" || name == "char_length" || name == "character_length") && arity(1, 1)) {
        if (args[0]->get_type().id == TypeId::bpchar) {
            return call(Fn::length, SqlType{TypeId::int4}, std::move(args));
        }
        LOGOS_TRY_VOID(text_arg(0));
        return call(Fn::length, SqlType{TypeId::int4}, std::move(args));
    }
    if ((name == "lower" || name == "upper") && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(name == "lower" ? Fn::lower : Fn::upper, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "substr" || name == "substring") && arity(2, 3) && args[0]->get_type().id == TypeId::bytea) {
        LOGOS_TRY_VOID(int_arg(1));
        if (args.size() == 3) {
            LOGOS_TRY_VOID(int_arg(2));
        }
        return call(Fn::bytea_substr, SqlType{TypeId::bytea}, std::move(args));
    }
    // The regex form when the third argument (SIMILAR's escape) is text too:
    // substring(text, unknown, int) is the positional one (Q-R22).
    if (name == "substring" && arity(2, 3) && (is_unknown(args[1]) || is_string(args[1]->get_type().id))
        && (args.size() == 2 || is_unknown(args[2]) || is_string(args[2]->get_type().id))) {
        // textregexsubstr; with an escape, SIMILAR's: substring(s, similar_to_escape(p, e)).
        for (size_t i = 0; i < args.size(); i++) {
            LOGOS_TRY_VOID(text_arg(i));
        }
        if (args.size() == 3) {
            args = {args[0], call(Fn::similar_to_escape, SqlType{TypeId::text}, {args[1], args[2]})};
        }
        return call(Fn::regex_substring, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "similar_to_escape" && arity(1, 2)) || (name == "similar_escape" && arity(2, 2))) {
        for (size_t i = 0; i < args.size(); i++) {
            LOGOS_TRY_VOID(text_arg(i));
        }
        return call(name == "similar_escape" ? Fn::similar_escape : Fn::similar_to_escape, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "substr" || name == "substring") && arity(2, 3)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(int_arg(1));
        if (args.size() == 3) {
            LOGOS_TRY_VOID(int_arg(2));
        }
        return call(Fn::substr, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "replace" && arity(3, 3)) {
        for (size_t i = 0; i < 3; i++) {
            LOGOS_TRY_VOID(text_arg(i));
        }
        return call(Fn::replace, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "ltrim" || name == "rtrim" || name == "btrim") && arity(1, 2)) {
        for (size_t i = 0; i < args.size(); i++) {
            LOGOS_TRY_VOID(text_arg(i));
        }
        return call(name == "ltrim" ? Fn::ltrim : name == "rtrim" ? Fn::rtrim : Fn::btrim, SqlType{TypeId::text},
                    std::move(args));
    }
    if ((name == "strpos" || name == "position") && arity(2, 2)) {
        // position(bytea IN bytea): its bytes' (Q-R36: 42883 naming strpos).
        const bool bytes = args[0]->get_type().id == TypeId::bytea || args[1]->get_type().id == TypeId::bytea;
        if (bytes && !is_unknown(args[0]) && !is_unknown(args[1]) &&
            (args[0]->get_type().id != TypeId::bytea || args[1]->get_type().id != TypeId::bytea)) {
            return nofn();
        }
        if (bytes) {
            for (size_t i = 0; i < 2; i++) {
                LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::bytea}));
            }
            return call(Fn::position, SqlType{TypeId::int4}, std::move(args));
        }
        for (size_t i = 0; i < 2; i++) {
            LOGOS_TRY_VOID(text_arg(i));
        }
        return call(Fn::position, SqlType{TypeId::int4}, std::move(args));
    }

    // Q6's (6.5, R6).
    auto any_text = [&](size_t i) -> Expected<void> {
        // concat's arguments: any type, as its output's text (the evaluation's).
        if (is_unknown(args[i])) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::text}));
        }
        return {};
    };
    if (name == "concat" && !args.empty()) {
        for (size_t i = 0; i < args.size(); i++) {
            LOGOS_TRY_VOID(any_text(i));
        }
        return call(Fn::concat_fn, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "format" && !args.empty()) {
        // format(formatstr text [, VARIADIC "any"]): PostgreSQL's text_format.
        if (!(is_unknown(args[0]) || is_string(args[0]->get_type().id))) return nofn();
        if (args[0]->get_type().id != TypeId::text) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::text}));
        }
        for (size_t i = 1; i < args.size(); i++) {
            LOGOS_TRY_VOID(any_text(i));
        }
        return call(Fn::format_fn, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "quote_literal" || name == "quote_nullable") && args.size() == 1) {
        LOGOS_TRY_VOID(any_text(0));
        return call(name == "quote_literal" ? Fn::quote_literal : Fn::quote_nullable, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "concat_ws" && args.size() >= 2) {
        LOGOS_TRY_VOID(text_arg(0));
        for (size_t i = 1; i < args.size(); i++) {
            LOGOS_TRY_VOID(any_text(i));
        }
        return call(Fn::concat_ws, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "split_part" && arity(3, 3)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        LOGOS_TRY_VOID(int_arg(2));
        return call(Fn::split_part, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "left" || name == "right" || name == "repeat") && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(int_arg(1));
        return call(name == "left" ? Fn::left : name == "right" ? Fn::right : Fn::repeat, SqlType{TypeId::text},
                    std::move(args));
    }
    if ((name == "reverse" || name == "initcap" || name == "md5" || name == "casefold") && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(name == "reverse" ? Fn::reverse : name == "initcap" ? Fn::initcap : name == "casefold" ? Fn::casefold : Fn::md5,
                    SqlType{TypeId::text}, std::move(args));
    }
    // translate(string, from, to): character by character (UTF-8 code points).
    if (name == "translate" && arity(3, 3)) {
        for (size_t i = 0; i < 3; i++) {
            LOGOS_TRY_VOID(text_arg(i));
        }
        return call(Fn::translate, SqlType{TypeId::text}, std::move(args));
    }
    // sha224, sha256, sha384, sha512 (bytea): PostgreSQL's cryptohashfuncs.c (PB2).
    if ((name == "sha224" || name == "sha256" || name == "sha384" || name == "sha512") && arity(1, 1)) {
        if (is_unknown(args[0])) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::bytea}));
        }
        if (args[0]->get_type().id != TypeId::bytea) return nofn();
        const Fn f = name == "sha224" ? Fn::sha224 : name == "sha256" ? Fn::sha256 : name == "sha384" ? Fn::sha384 : Fn::sha512;
        return call(f, SqlType{TypeId::bytea}, std::move(args));
    }
    // PostgreSQL's text hashes (advisory locks' keys): its values.
    if (name == "hashtext" && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(Fn::hashtext, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "hashtextextended" && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY(args[1], coerce(args[1], SqlType{TypeId::int8}));
        if (args[1]->get_type().id != TypeId::int8) return nofn();
        return call(Fn::hashtextextended, SqlType{TypeId::int8}, std::move(args));
    }
    if (name == "normalize" && arity(1, 2)) {
        // G15: Unicode normalization (NFC when not given).
        LOGOS_TRY_VOID(text_arg(0));
        if (args.size() == 1) args.push_back(constant(Value::of_text(TypeId::text, "nfc"), SqlType{TypeId::text}));
        else { LOGOS_TRY_VOID(text_arg(1)); }
        return call(Fn::normalize_fn, SqlType{TypeId::text}, std::move(args));
    }
    if ((name == "getdatabaseencoding" || name == "pg_client_encoding") && arity(0, 0)) {
        // G15: the server's encoding, the client's (the engine's strings are UTF-8).
        return constant(Value::of_text(TypeId::name, "UTF8"), SqlType{TypeId::name});
    }
    if ((name == "convert_to" || name == "convert_from") && arity(2, 2)) {
        // G15: a string's bytes in an encoding (UTF8 only), or back.
        if (name == "convert_to") { LOGOS_TRY_VOID(text_arg(0)); }
        else if (is_unknown(args[0])) { LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::bytea})); }
        if (name == "convert_from" && args[0]->get_type().id != TypeId::bytea) return nofn();
        LOGOS_TRY_VOID(text_arg(1));
        args.push_back(constant(Value::of_bool(name == "convert_to"), SqlType{TypeId::boolean}));
        return call(Fn::convert_enc, SqlType{name == "convert_to" ? TypeId::bytea : TypeId::text}, std::move(args));
    }
    if (name == "ascii" && arity(1, 1)) {
        LOGOS_TRY_VOID(text_arg(0));
        return call(Fn::ascii, SqlType{TypeId::int4}, std::move(args));
    }
    if (name == "chr" && arity(1, 1)) {
        LOGOS_TRY_VOID(int_arg(0));
        return call(Fn::chr, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "starts_with" && arity(2, 2)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        return call(Fn::starts_with, SqlType{TypeId::boolean}, std::move(args));
    }
    if ((name == "lpad" || name == "rpad") && arity(2, 3)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(int_arg(1));
        if (args.size() == 3) {
            LOGOS_TRY_VOID(text_arg(2));
        }
        return call(name == "lpad" ? Fn::lpad : Fn::rpad, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "to_hex" && arity(1, 1)) {
        if (is_unknown(args[0]) || (is_integer(args[0]->get_type().id) && args[0]->get_type().id != TypeId::int8)) {
            LOGOS_TRY(args[0], coerce(args[0], SqlType{is_unknown(args[0]) ? TypeId::int8 : TypeId::int4}));
        }
        if (!is_integer(args[0]->get_type().id)) return nofn();
        return call(Fn::to_hex, SqlType{TypeId::text}, std::move(args));
    }
    if (name == "div" && arity(2, 2)) {
        for (size_t i = 0; i < 2; i++) {
            LOGOS_TRY_VOID(numeric_arg(i));
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::numeric}));
        }
        return call(Fn::div_int, SqlType{TypeId::numeric}, std::move(args));
    }
    if ((name == "gcd" || name == "lcm") && arity(2, 2)) {
        const bool num = (!is_unknown(args[0]) && args[0]->get_type().id == TypeId::numeric)
                         || (!is_unknown(args[1]) && args[1]->get_type().id == TypeId::numeric);
        if (num) {
            // gcd(numeric, numeric): integers made numeric (an implicit cast).
            for (auto& a: args) {
                if (!is_unknown(a) && !is_integer(a->get_type().id) && a->get_type().id != TypeId::numeric) return nofn();
                LOGOS_TRY(a, coerce(a, SqlType{TypeId::numeric}));
            }
            return call(name == "gcd" ? Fn::gcd : Fn::lcm, SqlType{TypeId::numeric}, std::move(args));
        }
        for (size_t i = 0; i < 2; i++) {
            if (!is_unknown(args[i]) && !is_integer(args[i]->get_type().id)) return nofn();
        }
        LOGOS_TRY(args, unify(std::move(args), name));
        if (args[0]->get_type().id == TypeId::int2) {
            for (auto& a: args) {
                LOGOS_TRY(a, coerce(a, SqlType{TypeId::int4}));
            }
        }
        const SqlType t0 = unmodified(args[0]->get_type());
        return call(name == "gcd" ? Fn::gcd : Fn::lcm, t0, std::move(args));
    }
    if ((name == "log" || name == "log10") && arity(1, name == "log" ? 2 : 1)) {
        // log(numeric), log10(numeric) and log(b, x), numeric only (a float8
        // is not made numeric implicitly).
        const bool num = args.size() == 2 || (!is_unknown(args[0]) && args[0]->get_type().id == TypeId::numeric);
        if (num) {
            for (auto& a: args) {
                if (!is_unknown(a) && !is_integer(a->get_type().id) && a->get_type().id != TypeId::numeric) return nofn();
                LOGOS_TRY(a, coerce(a, SqlType{TypeId::numeric}));
            }
            const Fn fn = args.size() == 1 ? Fn::log : Fn::log_base;
            return call(fn, SqlType{TypeId::numeric}, std::move(args));
        }
        for (size_t i = 0; i < args.size(); i++) {
            LOGOS_TRY_VOID(numeric_arg(i));
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::float8}));
        }
        const Fn fn = args.size() == 1 ? Fn::log : Fn::log_base;   // before args is moved
        return call(fn, SqlType{TypeId::float8}, std::move(args));
    }
    if ((name == "scale" || name == "min_scale" || name == "trim_scale") && arity(1, 1)) {
        if (!is_unknown(args[0]) && !is_integer(args[0]->get_type().id) && args[0]->get_type().id != TypeId::numeric) return nofn();
        LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::numeric}));
        const Fn fn = name == "scale" ? Fn::scale : name == "min_scale" ? Fn::min_scale : Fn::trim_scale;
        return call(fn, SqlType{fn == Fn::trim_scale ? TypeId::numeric : TypeId::int4}, std::move(args));
    }
    if (name == "factorial" && arity(1, 1)) {
        if (!is_unknown(args[0]) && !is_integer(args[0]->get_type().id)) return nofn();
        LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::int8}));
        return call(Fn::factorial, SqlType{TypeId::numeric}, std::move(args));
    }
    if (name == "width_bucket" && arity(4, 4)) {
        // width_bucket(numeric, numeric, numeric, int) when one of the first
        // three is numeric, else float8's.
        bool num = false;
        for (size_t i = 0; i < 3; i++) {
            LOGOS_TRY_VOID(numeric_arg(i));
            num = num || args[i]->get_type().id == TypeId::numeric;
        }
        for (size_t i = 0; i < 3; i++) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{num ? TypeId::numeric : TypeId::float8}));
        }
        LOGOS_TRY_VOID(int_arg(3));
        return call(Fn::width_bucket, SqlType{TypeId::int4}, std::move(args));
    }
    // PostgreSQL's trigonometric functions (float.c): op, x[, y].
    static constexpr std::string_view trig_names[] = {"sin",  "cos",  "tan",  "cot",  "asin",  "acos",  "atan",  "atan2",
                                                      "sind", "cosd", "tand", "cotd", "asind", "acosd", "atand", "atan2d",
                                                      "sinh", "cosh", "tanh", "asinh", "acosh", "atanh"};
    if (auto it = std::ranges::find(trig_names, name); it != std::end(trig_names)) {
        const int op = int(it - std::begin(trig_names));
        const size_t n = name == "atan2" || name == "atan2d" ? 2 : 1;
        if (arity(n, n)) {
            for (size_t i = 0; i < n; i++) {
                LOGOS_TRY_VOID(numeric_arg(i));
                LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::float8}));
            }
            args.insert(args.begin(), constant(Value::of_int(TypeId::int4, op), SqlType{TypeId::int4}));
            return call(Fn::trig, SqlType{TypeId::float8}, std::move(args));
        }
    }
    if ((name == "cbrt" || name == "degrees" || name == "radians") && arity(1, 1)) {
        LOGOS_TRY_VOID(numeric_arg(0));
        LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::float8}));
        return call(name == "cbrt" ? Fn::cbrt : name == "degrees" ? Fn::degrees : Fn::radians, SqlType{TypeId::float8},
                    std::move(args));
    }
    if (name == "random" && args.empty()) {
        // Volatile: each call its own (no two are one expression).
        auto r = call(Fn::random, SqlType{TypeId::float8}, std::move(args));
        auto c = clone(r);
        own_key(c);
        return c;
    }
    if (name == "pi" && args.empty()) {
        return call(Fn::pi, SqlType{TypeId::float8}, std::move(args));
    }
    // G5: uuids. The generators volatile as random()'s.
    if (((name == "gen_random_uuid" || name == "uuidv4") && args.empty())
        || (name == "uuidv7" && arity(0, 1) && (args.empty() || is_unknown(args[0]) || args[0]->get_type().id == TypeId::interval))) {
        if (!args.empty()) { LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::interval})); }
        auto r = call(name == "uuidv7" ? Fn::uuidv7 : Fn::uuid_random, SqlType{TypeId::uuid}, std::move(args));
        auto c = clone(r);
        own_key(c);
        return c;
    }
    if ((name == "uuid_extract_version" || name == "uuid_extract_timestamp") && arity(1, 1)
        && (is_unknown(args[0]) || args[0]->get_type().id == TypeId::uuid)) {
        LOGOS_TRY(args[0], coerce(args[0], SqlType{TypeId::uuid}));
        if (name == "uuid_extract_version") return call(Fn::uuid_version, SqlType{TypeId::int2}, std::move(args));
        return call(Fn::uuid_time, SqlType{TypeId::timestamptz}, std::move(args));
    }
    return nofn();
}
}   // namespace memoria::sql

