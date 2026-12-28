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

// The session (docs/sql-architecture-design.md, M1): text search's objects (docs/sql-fts-extensions-design.md, FTS3).

#include "internal.hpp"
#include "../analyze/l3.hpp"

namespace memoria::sql {

namespace session_impl {

// ---- FTS3 (docs/sql-fts-extensions-design.md): text search's objects

char ts_kind_char(std::string_view k)
{
    return k == "parser" ? 'p' : k == "template" ? 't' : k == "dictionary" ? 'd' : 'c';
}

std::string ts_shown(std::string_view schema, std::string_view name)
{
    return schema.empty() ? std::string(name) : std::string(schema) + "." + std::string(name);
}

// getObjectDescription's: the kind's words and the name quoted, qualified
// unless the search path finds it.
std::string ts_desc(Storage& st, const tsearch::Object& o)
{
    std::string n = quote_ident_text(o.name);
    if (st.catalog().ts().oid_of(o.kind, {}, o.name) != o.oid) {
        n = quote_ident_text(o.builtin() ? std::string("pg_catalog") : st.catalog().schema_name(o.schema)) + "." + n;
    }
    return std::string(tsearch::kind_words(o.kind)) + " " + n;
}

// An object by a name as written: a built-in or the database's (42704 none;
// 3F000 a schema that is not).
Expected<std::shared_ptr<const tsearch::Object>> ts_named(Storage& st, char kind, const std::string& schema, const std::string& name)
{
    if (!schema.empty() && schema != "pg_catalog" && !st.catalog().schema_oid(schema)) {
        return sql_error("3F000", std::format("schema \"{}\" does not exist", schema));
    }
    auto oid = st.catalog().ts().oid_of(kind, schema, name);
    if (!oid) return sql_error("42704", std::format("{} \"{}\" does not exist", tsearch::kind_words(kind), ts_shown(schema, name)));
    return st.catalog().ts().object(kind, *oid);
}

// The objects whose SQL names `o` in a literal ('english_x', 'public.english_x'):
// views, indexes, tables (their defaults, generated columns, checks) — the
// collations' way (G15), PostgreSQL's dependency on a regconfig constant.
std::vector<std::pair<uint64_t, std::string>> ts_literal_dependents(Storage& st, const tsearch::Object& o)
{
    std::vector<std::pair<uint64_t, std::string>> out;
    const std::string what(tsearch::kind_words(o.kind));
    auto lower = [](std::string x) {
        for (auto& ch: x) ch = char(std::tolower(uint8_t(ch)));
        return x;
    };
    const std::string name = lower(o.name);
    const std::string qualified = lower(st.catalog().schema_name(o.schema)) + "." + name;
    auto names_it = [&](const std::string& sql) {
        for (size_t i = 0; i < sql.size(); i++) {
            if (sql[i] != '\'') continue;
            std::string lit;
            for (i++; i < sql.size(); i++) {
                if (sql[i] == '\'') {
                    if (i + 1 < sql.size() && sql[i + 1] == '\'') {
                        lit += '\'';
                        i++;
                        continue;
                    }
                    break;
                }
                lit += sql[i];
            }
            std::string l = lower(lit);
            std::erase(l, '"');
            if (l == name || l == qualified) return true;
        }
        return false;
    };
    // N-R3: PostgreSQL's descriptions: a column's expression its column's, the
    // object named as getObjectDescription does (qualified off the search path).
    const std::string target = ts_desc(st, o);
    const auto c = st.catalog().contents();
    for (const auto& t: c.tables) {
        // Its stored expressions (S4c: a table's SQL is no history to search).
        if (std::ranges::none_of(l3::expression_texts(*t), names_it)) continue;
        bool column = false;
        for (const auto& col: t->cols) {
            const ExprRef x = col.generated ? ExprRef(col.generated) : ExprRef(col.default_);
            if (x && names_it(expr_sql_text(x))) {
                out.emplace_back(t->oid, std::format("column {} of table {} depends on {}", col.name, t->name, target));
                column = true;
            }
        }
        if (!column) out.emplace_back(t->oid, std::format("table {} depends on {}", t->name, target));
    }
    for (const auto* v: c.views) {
        if (names_it(v->sql)) out.emplace_back(v->oid, std::format("view {} depends on {}", v->name, target));
    }
    for (const auto* ix: c.indexes) {
        if (names_it(ix->sql)) out.emplace_back(ix->oid, std::format("index {} depends on {}", ix->name, target));
    }
    std::ranges::stable_sort(out, {}, [](const auto& x) { return x.first; });
    return out;
}

// The database's objects that use `o` (a configuration its parser and
// dictionaries, a dictionary its template), by RID.
std::vector<std::shared_ptr<const tsearch::Object>> ts_users(Storage& st, const tsearch::Object& o)
{
    std::vector<std::shared_ptr<const tsearch::Object>> r;
    if (o.kind == 't') {
        for (auto& d: st.catalog().ts_objects('d')) {
            if (static_cast<const tsearch::Dict&>(*d).tmpl == o.oid) r.push_back(std::move(d));
        }
    }
    else if (o.kind == 'p' || o.kind == 'd') {
        for (auto& x: st.catalog().ts_objects('c')) {
            const auto& c = static_cast<const tsearch::Config&>(*x);
            bool uses = o.kind == 'p' && c.parser == o.oid;
            for (const auto& m: c.map) uses = uses || std::ranges::find(m.dicts, o.oid) != m.dicts.end();
            if (uses) r.push_back(std::move(x));
        }
    }
    return r;
}

Expected<void> ts_must_change(Engine& e, const tsearch::Object& o)
{
    if (o.builtin()) {
        return sql_error("0A000", std::format("the built-in {} {} cannot be changed", tsearch::kind_words(o.kind), o.name));
    }
    if (o.kind == 'd' || o.kind == 'c') return must_own(e, o.rid, tsearch::kind_words(o.kind), o.name);
    if (!current_who(e).super) return sql_error("42501", std::format("must be superuser to alter {}s", tsearch::kind_words(o.kind)));
    return {};
}

Expected<void> run_text_search(Prepared& p)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const NamedRef s(*p.stmt);   // B5b
    const auto s_reloptions = s.reloptions();
    const auto s_option_kinds = s.option_kinds();
    const char kind = ts_kind_char(s.object_kind());
    const std::string what(tsearch::kind_words(kind));
    const std::string& op = s.alter_op();

    if (op == "drop") {
        // RemoveObjects: each name; a built-in is the system's; the database's
        // objects that use one dropped with it under CASCADE (pg_depend's
        // normal dependencies), refused without.
        for (size_t i = 0; i < s.names().size(); i++) {
            const auto& schema = s.schemas()[i];
            const auto& name = s.names()[i];
            if (!schema.empty() && schema != "pg_catalog" && !st.catalog().schema_oid(schema)) {
                if (s.if_exists()) {
                    notice(p, "00000", std::format("schema \"{}\" does not exist, skipping", schema));
                    continue;
                }
                return sql_error("3F000", std::format("schema \"{}\" does not exist", schema));
            }
            auto oid = st.catalog().ts().oid_of(kind, schema, name);
            if (!oid) {
                if (s.if_exists()) {
                    notice(p, "00000", std::format("{} \"{}\" does not exist, skipping", what, ts_shown(schema, name)));
                    continue;
                }
                return sql_error("42704", std::format("{} \"{}\" does not exist", what, ts_shown(schema, name)));
            }
            auto o = st.catalog().ts().object(kind, *oid);
            if (o->builtin()) {
                return sql_error("2BP01", std::format("cannot drop {} because it is required by the database system", ts_desc(st, *o)));
            }
            if (kind == 'd' || kind == 'c') {
                LOGOS_TRY_VOID(must_own(e, o->rid, what, sql_ident(o->name)));
            }
            else if (!current_who(e).super) {
                return sql_error("42501", std::format("must be owner of {} {}", what, sql_ident(o->name)));
            }
            // Its users, and theirs (a template's dictionaries' configurations).
            std::vector<std::shared_ptr<const tsearch::Object>> users = ts_users(st, *o);
            for (size_t k = 0; k < users.size(); k++) {
                for (auto& u: ts_users(st, *users[k])) {
                    if (std::ranges::none_of(users, [&](const auto& x) { return x->rid == u->rid; })) users.push_back(std::move(u));
                }
            }
            std::vector<std::pair<uint64_t, std::string>> lits = ts_literal_dependents(st, *o);
            for (const auto& u: users) {
                for (auto& d: ts_literal_dependents(st, *u)) lits.push_back(std::move(d));
            }
            if (!users.empty() && !s.cascade()) {
                std::string detail;
                for (const auto& u: users) {
                    const auto& on = (u->kind == 'c' && kind == 't') ? std::string("text search dictionary") : what;
                    std::string target = o->name;
                    if (u->kind == 'c' && kind == 't') {
                        // a configuration of a dictionary of the template
                        for (const auto& d: users) {
                            if (d->kind == 'd') {
                                for (const auto& m: static_cast<const tsearch::Config&>(*u).map) {
                                    if (std::ranges::find(m.dicts, d->oid) != m.dicts.end()) target = d->name;
                                }
                            }
                        }
                    }
                    detail += std::format("{}{} depends on {} {}", detail.empty() ? "" : "\n", ts_desc(st, *u), on, sql_ident(target));
                }
                return sql_error_detail_hint("2BP01", std::format("cannot drop {} because other objects depend on it", ts_desc(st, *o)), detail,
                                             "Use DROP ... CASCADE to drop the dependent objects too.");
            }
            if (!lits.empty()) {
                std::string detail;
                for (const auto& [r, l]: lits) detail += (detail.empty() ? "" : "\n") + l;
                if (!s.cascade()) {
                    return sql_error_detail_hint("2BP01", std::format("cannot drop {} because other objects depend on it", ts_desc(st, *o)),
                                                 detail, "Use DROP ... CASCADE to drop the dependent objects too.");
                }
                return sql_error_detail("0A000", std::format("DROP {} ... CASCADE of one that other objects' expressions name is not supported",
                                                             what), detail);
            }
            std::vector<std::string> dropped;
            // Configurations first, then dictionaries (a template's).
            std::ranges::stable_sort(users, {}, [](const auto& u) { return u->kind == 'c' ? 0 : 1; });
            for (const auto& u: users) {
                dropped.push_back(ts_desc(st, *u));
                LOGOS_TRY_VOID(st.drop_ts_object(u->rid));
            }
            std::ranges::reverse(dropped);
            cascade_notice(p, dropped);
            LOGOS_TRY_VOID(st.drop_ts_object(o->rid));
        }
        return {};
    }

    if (op == "create") {
        // DefineTSParser, DefineTSTemplate, DefineTSDictionary, DefineTSConfiguration.
        if ((kind == 'p' || kind == 't') && !current_who(e).super) {
            return sql_error("42501", std::format("must be superuser to create {}s", what));
        }
        LOGOS_TRY(uint64_t schema, creation_schema(st, s, false));
        std::shared_ptr<tsearch::Object> made;
        if (kind == 'p' || kind == 't') {
            // A method: a function the engine has, of the method's signature.
            struct Method { std::string_view param, args, rettype; std::vector<std::string_view> fns; std::string* to; bool required; };
            auto parser = std::make_shared<tsearch::Parser>();
            auto tmpl = std::make_shared<tsearch::Template>();
            std::vector<Method> methods;
            if (kind == 'p') {
                methods = {{"start", "internal, integer", "internal", {"prsd_start"}, &parser->start, true},
                           {"gettoken", "internal, internal, internal", "internal", {"prsd_nexttoken"}, &parser->token, true},
                           {"end", "internal", "void", {"prsd_end"}, &parser->end, true},
                           {"headline", "internal, internal, tsquery", "internal", {"prsd_headline"}, &parser->headline, false},
                           {"lextypes", "internal", "internal", {"prsd_lextype"}, &parser->lextype, true}};
            }
            else {
                methods = {{"init", "internal", "internal", {"dsimple_init", "dsynonym_init", "dispell_init", "thesaurus_init", "dsnowball_init"},
                            &tmpl->init, false},
                           {"lexize", "internal, internal, internal, internal", "internal",
                            {"dsimple_lexize", "dsynonym_lexize", "dispell_lexize", "thesaurus_lexize", "dsnowball_lexize"}, &tmpl->lexize, true}};
            }
            for (size_t i = 0; i < s_reloptions.size(); i++) {
                const auto& [k, v] = s_reloptions[i];
                auto m = std::ranges::find_if(methods, [&](const Method& x) { return x.param == k; });
                if (m == methods.end()) {
                    return sql_error("42601", std::format("{} parameter \"{}\" not recognized", what, k));
                }
                std::string fn = v;
                if (const auto dot = fn.find('.'); dot != std::string::npos && s_option_kinds[i] == 'q') {
                    if (fn.substr(0, dot) != "pg_catalog") return sql_error("42883", std::format("function {}({}) does not exist", fn, m->args));
                    fn = fn.substr(dot + 1);
                }
                if (std::ranges::find(m->fns, std::string_view(fn)) == m->fns.end()) {
                    return sql_error("42883", std::format("function {}({}) does not exist", v, m->args));
                }
                *m->to = fn;
            }
            for (const auto& m: methods) {
                if (m.required && m.to->empty()) {
                    return sql_error("42P17", std::format("{} {} method is required", what, m.param == "gettoken" ? std::string_view("gettoken") : m.param));
                }
            }
            if (kind == 'p') made = parser;
            else made = tmpl;
        }
        else if (kind == 'd') {
            auto d = std::make_shared<tsearch::Dict>();
            std::vector<tsearch::DefOption> opts;
            for (size_t i = 0; i < s_reloptions.size(); i++) {
                const auto& [k, v] = s_reloptions[i];
                if (k == "template") {
                    const auto parts = name_parts(v);
                    std::string tsch = parts.size() == 2 ? parts[0] : std::string();
                    LOGOS_TRY(auto t, ts_named(st, 't', tsch, parts.back()));
                    d->tmpl = t->oid;
                    continue;
                }
                opts.push_back({k, v, s_option_kinds[i]});
            }
            if (!d->tmpl) return sql_error("42P17", "text search template is required");
            TextPool pool;
            const std::vector<Value> none;
            Ctx ctx{&st, pool, none, {}, {}, {}};
            ctx.notices = &p.notices;
            LOGOS_TRY_VOID(tsearch::verify_dict_options(d->tmpl, opts, ctx));
            for (const auto& o: opts) d->options.push_back(tsearch::dict_option(o));
            made = d;
        }
        else {
            auto c = std::make_shared<tsearch::Config>();
            std::shared_ptr<const tsearch::Config> source;
            for (size_t i = 0; i < s_reloptions.size(); i++) {
                const auto& [k, v] = s_reloptions[i];
                const auto parts = name_parts(v);
                std::string osch = parts.size() == 2 ? parts[0] : std::string();
                if (k == "parser") {
                    LOGOS_TRY(auto x, ts_named(st, 'p', osch, parts.back()));
                    c->parser = x->oid;
                }
                else if (k == "copy") {
                    LOGOS_TRY(auto x, ts_named(st, 'c', osch, parts.back()));
                    source = std::static_pointer_cast<const tsearch::Config>(x);
                }
                else {
                    return sql_error("42601", std::format("text search configuration parameter \"{}\" not recognized", k));
                }
            }
            if (source && c->parser) return sql_error("42601", "cannot specify both PARSER and COPY options");
            if (source) {
                c->parser = source->parser;
                c->map = source->map;
            }
            if (!c->parser) return sql_error("42P17", "text search parser is required");
            made = c;
        }
        if (st.catalog().ts_object(kind, schema, s.name()) || (schema == PgCatalogOid && tsearch::builtin_oid(kind, {}, s.name()))) {
            // The catalog's unique index on (name, namespace), PostgreSQL's: its
            // insert after the definition's checks (verify_dictoptions's first).
            static constexpr std::string_view idx[] = {"pg_ts_parser_prsname_index", "pg_ts_template_tmplname_index",
                                                        "pg_ts_dict_dictname_index", "pg_ts_config_cfgname_index"};
            static constexpr std::string_view col[] = {"prs", "tmpl", "dict", "cfg"};
            const size_t k = kind == 'p' ? 0 : kind == 't' ? 1 : kind == 'd' ? 2 : 3;
            return sql_error_detail("23505", std::format("duplicate key value violates unique constraint \"{}\"", idx[k]),
                                    std::format("Key ({}name, {}namespace)=({}, {}) already exists.", col[k], col[k], s.name(), st.catalog().pg_oid(schema)));
        }
        made->kind = kind;
        made->name = s.name();
        made->schema = schema;
        return st.put_ts_object(std::move(made));
    }

    // ALTER.
    LOGOS_TRY(auto o, ts_named(st, kind, s.schema(), s.name()));
    if (op == "rename" || op == "schema") {
        LOGOS_TRY_VOID(ts_must_change(e, *o));
        uint64_t to_schema = o->schema;
        std::string to_name = o->name;
        if (op == "rename") to_name = s.target();
        else {
            auto so = st.catalog().schema_oid(s.target());
            if (!so) return sql_error("3F000", std::format("schema \"{}\" does not exist", s.target()));
            to_schema = *so;
        }
        if (op == "schema" && to_schema == o->schema) {
            return sql_error("42710", std::format("{} is already in schema \"{}\"", ts_desc(st, *o), st.catalog().schema_name(to_schema)));
        }
        if (st.catalog().ts_object(kind, to_schema, to_name) || (to_schema == PgCatalogOid && tsearch::builtin_oid(kind, {}, to_name))) {
            return sql_error("42710", std::format("{} \"{}\" already exists in schema \"{}\"", what, to_name, st.catalog().schema_name(to_schema)));
        }
        // An expression's literal names it: the catalog keeps the expressions' SQL.
        const auto deps = ts_literal_dependents(st, *o);
        if (!deps.empty()) {
            std::string detail;
            for (const auto& [r, l]: deps) detail += (detail.empty() ? "" : "\n") + l;
            return sql_error_detail("0A000", std::format("ALTER {} ... {} of one that other objects' expressions name is not supported", what,
                                                         op == "rename" ? "RENAME" : "SET SCHEMA"), detail);
        }
        std::shared_ptr<tsearch::Object> x;
        switch (kind) {
            case 'p': x = std::make_shared<tsearch::Parser>(static_cast<const tsearch::Parser&>(*o)); break;
            case 't': x = std::make_shared<tsearch::Template>(static_cast<const tsearch::Template&>(*o)); break;
            case 'd': x = std::make_shared<tsearch::Dict>(static_cast<const tsearch::Dict&>(*o)); break;
            default: x = std::make_shared<tsearch::Config>(static_cast<const tsearch::Config&>(*o)); break;
        }
        x->name = to_name;
        x->schema = to_schema;
        return st.put_ts_object(std::move(x));
    }
    if (op == "options") {
        // AlterTSDictionary: an option replaced, one without a value removed.
        if (kind != 'd') return sql_error("42601", "syntax error");
        LOGOS_TRY_VOID(ts_must_change(e, *o));
        auto d = std::make_shared<tsearch::Dict>(static_cast<const tsearch::Dict&>(*o));
        std::vector<tsearch::DefOption> opts;
        for (const auto& [k, v, kd]: d->options) opts.push_back({k, v, kd});
        for (size_t i = 0; i < s_reloptions.size(); i++) {
            const auto& [k, v] = s_reloptions[i];
            std::erase_if(opts, [&](const auto& x) { return x.name == k; });
            if (s_option_kinds[i]) opts.push_back({k, v, s_option_kinds[i]});
        }
        TextPool pool;
        const std::vector<Value> none;
        Ctx ctx{&st, pool, none, {}, {}, {}};
        ctx.notices = &p.notices;
        LOGOS_TRY_VOID(tsearch::verify_dict_options(d->tmpl, opts, ctx));
        d->options.clear();
        for (const auto& x: opts) d->options.push_back(tsearch::dict_option(x));
        return st.put_ts_object(std::move(d));
    }
    // ALTER TEXT SEARCH CONFIGURATION ... MAPPING (MakeConfigurationMapping,
    // DropConfigurationMapping).
    if (kind != 'c') return sql_error("42601", "syntax error");
    LOGOS_TRY_VOID(ts_must_change(e, *o));
    auto c = std::make_shared<tsearch::Config>(static_cast<const tsearch::Config&>(*o));
    // getTokenTypes: the parser's token types named, each once.
    struct Tok { int id; std::string name; };
    std::vector<Tok> toks;
    for (const auto& n: s.cols()) {
        if (std::ranges::any_of(toks, [&](const Tok& t) { return t.name == n; })) continue;
        const auto& all = tsearch::default_token_types();
        auto it = std::ranges::find_if(all, [&](const tsearch::TokenType& t) { return t.alias == n; });
        if (it == all.end()) return sql_error("22023", std::format("token type \"{}\" does not exist", n));
        toks.push_back({it->id, n});
    }
    auto entry = [&](int token) { return std::ranges::find_if(c->map, [&](const tsearch::MapEntry& m) { return m.token == token; }); };
    if (op == "drop_map") {
        for (const auto& t: toks) {
            auto it = entry(t.id);
            if (it == c->map.end()) {
                if (!s.if_exists()) return sql_error("42704", std::format("mapping for token type \"{}\" does not exist", t.name));
                notice(p, "00000", std::format("mapping for token type \"{}\" does not exist, skipping", t.name));
                continue;
            }
            c->map.erase(it);
        }
        return st.put_ts_object(std::move(c));
    }
    std::vector<uint32_t> dicts;
    for (size_t i = 0; i < s.names().size(); i++) {
        LOGOS_TRY(auto d, ts_named(st, 'd', s.schemas()[i], s.names()[i]));
        dicts.push_back(d->oid);
    }
    if (op == "replace") {
        LOGOS_TRY(auto old, ts_named(st, 'd', s.table_schema(), s.table()));
        for (auto& m: c->map) {
            if (!toks.empty() && std::ranges::none_of(toks, [&](const Tok& t) { return t.id == m.token; })) continue;
            for (auto& d: m.dicts) {
                if (d == old->oid) d = dicts[0];
            }
        }
        return st.put_ts_object(std::move(c));
    }
    // add, alter (the tokens' entries replaced).
    for (const auto& t: toks) {
        auto it = entry(t.id);
        if (it != c->map.end()) {
            if (op == "alter") {
                it->dicts = dicts;
                continue;
            }
            // pg_ts_config_map's unique index (mapcfg, maptokentype, mapseqno).
            return sql_error_detail("23505", "duplicate key value violates unique constraint \"pg_ts_config_map_index\"",
                                    std::format("Key (mapcfg, maptokentype, mapseqno)=({}, {}, 1) already exists.", c->oid, t.id));
        }
        c->map.push_back({t.id, dicts});
    }
    std::ranges::sort(c->map, {}, &tsearch::MapEntry::token);
    return st.put_ts_object(std::move(c));
}

Expected<void> run_comment(Prepared& p)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const Stmt& s = *p.stmt;
    const AttachedRef a(s);   // B5e1
    const auto a_fn_refs = a.fn_refs();
    std::optional<std::string> text;
    if (!a.values().empty()) text = a.values()[0];
    const std::string& k = a.object_kind();
    auto relation = [&](const std::string& schema, const std::string& name) -> std::pair<uint64_t, char> {
        const auto key = st.catalog().resolve(schema, name);
        if (key.empty()) return {0, 0};
        if (auto t = st.catalog().table(key)) return {t->oid, t->matview() ? 'm' : 't'};
        if (auto v = st.catalog().view(key)) return {v->oid, 'v'};
        if (auto q = st.catalog().sequence(key)) return {q->oid, 'S'};
        if (auto i = st.catalog().index(key)) return {i->oid, 'i'};
        return {0, 0};
    };
    if (k == "table" || k == "view" || k == "sequence" || k == "index" || k == "materialized view") {
        const auto [rid, rk] = relation(a.schema(), a.name());
        const std::string shown = SessionCatalog::shown(a.schema(), a.name());
        if (!rid && k == "index") {
            if (auto [t, u] = key_index_named(st, a.schema(), a.name()); u) {   // S16: a key's index
                LOGOS_TRY_VOID(must_own(e, t->oid, "index", u->name));
                return st.set_comment(t->oid, 'x', u->name, std::move(text));
            }
        }
        if (!rid) return sql_error("42P01", std::format("relation \"{}\" does not exist", shown));
        const char want = k == "table" ? 't' : k == "view" ? 'v' : k == "sequence" ? 'S' : k == "materialized view" ? 'm' : 'i';
        if (rk != want) return sql_error("42809", std::format("\"{}\" is not a{} {}", a.name(), k == "index" ? "n" : "", k));
        if (rk != 'i') { LOGOS_TRY_VOID(must_own(e, rid, k, a.name())); }
        return st.set_comment(rid, 'o', {}, std::move(text));
    }
    if (k == "column") {
        // [schema.]relation.column
        if (a.names().size() < 2 || a.names().size() > 3) {
            return sql_error("42601", "column name must be qualified");
        }
        const std::string schema = a.names().size() == 3 ? a.names()[0] : std::string();
        const std::string& rel = a.names()[a.names().size() - 2];
        const std::string& col = a.names().back();
        const auto [rid, rk] = relation(schema, rel);
        if (!rid || rk == 'i' || rk == 'S') {
            if (!rid) return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(schema, rel)));
            return sql_error("42809", std::format("cannot set comment on relation \"{}\"", rel));
        }
        int16_t attnum = 0;
        if (rk == 't' || rk == 'm') {
            auto t = st.catalog().table(st.catalog().resolve(schema, rel));
            const int i = t->find(col);
            if (i >= 0) attnum = attnum_of(*t, size_t(i));
        }
        else {
            auto v = st.catalog().view(st.catalog().resolve(schema, rel));
            if (auto cols = view_column_names(st, *v)) {
                for (size_t i = 0; i < cols->size(); i++) {
                    if ((*cols)[i] == col) attnum = int16_t(i + 1);
                }
            }
        }
        if (!attnum) return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", col, rel));
        LOGOS_TRY_VOID(must_own(e, rid, rk == 't' ? "table" : "view", rel));
        return st.set_comment(rid, 'c', std::to_string(attnum), std::move(text));
    }
    if (k == "collation") {
        // G15: a user collation's (the built-ins' are the bootstrap superuser's).
        auto c = st.catalog().user_collation_named(a.schema(), a.name());
        if (!c) return sql_error("42704", std::format("collation \"{}\" for encoding \"UTF8\" does not exist", SessionCatalog::shown(a.schema(), a.name())));
        LOGOS_TRY_VOID(must_own(e, c->oid, "collation", c->name));
        return st.set_comment(c->oid, 'o', {}, std::move(text));
    }
    if (k.starts_with("text search ")) {
        // FTS3: the database's objects (the built-ins' descriptions are pg_catalog's).
        const char kind = k.ends_with("parser") ? 'p' : k.ends_with("template") ? 't' : k.ends_with("dictionary") ? 'd' : 'c';
        LOGOS_TRY(auto o, ts_named(st, kind, a.schema(), a.name()));
        if (o->builtin()) return sql_error("0A000", std::format("the built-in {} {} cannot be changed", k, o->name));
        if (kind == 'd' || kind == 'c') {
            LOGOS_TRY_VOID(must_own(e, o->rid, k, o->name));
        }
        else if (!current_who(e).super) {
            return sql_error("42501", std::format("must be owner of {} {}", k, o->name));
        }
        return st.set_comment(o->rid, 'o', {}, std::move(text));
    }
    if (k == "extension") {   // docs/sql-pg-dump-design.md
        auto x = st.catalog().extension(a.name());
        if (!x) return sql_error("42704", std::format("extension \"{}\" does not exist", a.name()));
        LOGOS_TRY_VOID(must_own(e, x->oid, "extension", x->name));
        return st.set_comment(x->oid, 'o', {}, std::move(text));
    }
    if (k == "server") {   // SV1 (docs/reeve-services-design.md)
        LOGOS_TRY(auto x, server_named(st, a.name()));
        LOGOS_TRY_VOID(must_own(e, x->oid, "foreign server", x->name));
        return st.set_comment(x->oid, 'o', {}, std::move(text));
    }
    if (k == "wrapper") {
        LOGOS_TRY_VOID(wrapper_named(a.name()));
        LOGOS_TRY_VOID(must_own(e, st.catalog().wrapper(), "foreign-data wrapper", a.name()));
        LOGOS_TRY(const uint64_t rid, st.make_wrapper());
        return st.set_comment(rid, 'o', {}, std::move(text));
    }
    if (k == "schema") {
        auto o = st.catalog().schema_oid(a.name());
        if (!o) return sql_error("3F000", std::format("schema \"{}\" does not exist", a.name()));
        LOGOS_TRY_VOID(must_own(e, *o, "schema", a.name()));
        return st.set_comment(*o, 'o', {}, std::move(text));
    }
    if (k == "type" || k == "domain") {
        auto u = st.catalog().user_type_named(a.schema(), a.name());
        if (!u) return sql_error("42704", std::format("type \"{}\" does not exist", SessionCatalog::shown(a.schema(), a.name())));
        if (k == "domain" && u->kind != 'd') return sql_error("42809", std::format("\"{}\" is not a domain", u->shown));
        LOGOS_TRY_VOID(must_own(e, u->oid, u->kind == 'd' ? "domain" : "type", u->shown));
        return st.set_comment(u->oid, 'o', {}, std::move(text));
    }
    if (k == "function" || k == "procedure" || k == "routine") {
        std::string missing;
        LOGOS_TRY(auto f, find_function(st, a_fn_refs[0], k, missing));
        if (!f) return sql_error("42883", missing);
        LOGOS_TRY_VOID(must_own(e, f->oid, f->kind == 'p' ? "procedure" : "function", f->name));
        return st.set_comment(f->oid, 'o', {}, std::move(text));
    }
    if (k == "constraint") {
        if (a.alter_op() == "domain") {
            auto u = st.catalog().user_type_named(a.table_schema(), a.table());
            if (!u || u->kind != 'd') return sql_error("42704", std::format("type \"{}\" does not exist", SessionCatalog::shown(a.table_schema(), a.table())));
            if (std::ranges::none_of(u->checks, [&](const auto& c) { return c.name == a.name(); })) {
                return sql_error("42704", std::format("constraint \"{}\" for domain {} does not exist", a.name(), u->shown));
            }
            LOGOS_TRY_VOID(must_own(e, u->oid, "domain", u->shown));
            return st.set_comment(u->oid, 'k', a.name(), std::move(text));
        }
        auto t = st.catalog().table(st.catalog().resolve(a.table_schema(), a.table()));
        if (!t) return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(a.table_schema(), a.table())));
        LOGOS_TRY_VOID(must_own(e, t->oid, "table", t->name));
        for (const auto& fk: t->fkeys) {
            if (fk.name == a.name()) return st.set_comment(fk.oid, 'o', {}, std::move(text));
        }
        const bool there = std::ranges::any_of(t->checks, [&](const auto& c) { return c.name == a.name(); })
                           || std::ranges::any_of(t->cols, [&](const Column& c) { return c.nn_name == a.name(); })   // S16: a NOT NULL's
                           || std::ranges::any_of(t->uniques, [&](const auto& u) { return u.name == a.name() && !st.catalog().index(rel_key(t->schema, u.name)); });
        if (!there) return sql_error("42704", std::format("constraint \"{}\" for table \"{}\" does not exist", a.name(), t->name));
        return st.set_comment(t->oid, 'k', a.name(), std::move(text));
    }
    if (k == "trigger") {
        auto t = st.catalog().table(st.catalog().resolve(a.table_schema(), a.table()));
        if (!t) return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(a.table_schema(), a.table())));
        for (const auto& tr: t->triggers) {
            if (tr.name != a.name()) continue;
            LOGOS_TRY_VOID(must_own(e, t->oid, "table", t->name));
            return st.set_comment(tr.oid, 'o', {}, std::move(text));
        }
        return sql_error("42704", std::format("trigger \"{}\" for table \"{}\" does not exist", a.name(), t->name));
    }
    if (k == "policy") {   // G16
        auto t = st.catalog().table(st.catalog().resolve(a.table_schema(), a.table()));
        if (!t) return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(a.table_schema(), a.table())));
        for (const auto& pol: t->policies) {
            if (pol.name != a.name()) continue;
            LOGOS_TRY_VOID(must_own(e, t->oid, "table", t->name));
            return st.set_comment(pol.oid, 'o', {}, std::move(text));
        }
        return sql_error("42704", std::format("policy \"{}\" for table \"{}\" does not exist", a.name(), t->name));
    }
    if (k == "role") {
        auto r = st.catalog().role(a.name());
        if (!r) return sql_error("42704", std::format("role \"{}\" does not exist", a.name()));
        const Who me = current_who(e);
        if (!me.super && !has_privs_of(st, me, r->oid)) {
            return sql_error("42501", std::format("must have admin option on role \"{}\"", a.name()));
        }
        return st.set_role_comment(r->oid, std::move(text));
    }
    if (k == "database") {
        if (a.name() != database_name(st)) {   // H-R7: CommentObject's WARNING, nothing done
            notice(p, "3D000", std::format("database \"{}\" does not exist", a.name()), {}, "WARNING");
            return {};
        }
        constexpr uint64_t DatabaseRid = 1;   // the database's object (lib/storage's DatabaseOid)
        LOGOS_TRY_VOID(must_own(e, db_rid(st.catalog().database_oid()), "database", a.name()));
        return st.set_comment(DatabaseRid, 'o', {}, std::move(text));
    }
    return sql_error("0A000", std::format("COMMENT ON {} is not supported", k));
}
}   // namespace session_impl

}   // namespace memoria::sql

