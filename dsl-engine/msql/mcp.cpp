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


#include "mcp.hpp"

#include <memoria/mcp/server.hpp>
#include <memoria/sql/parser.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <iostream>
#include <map>

namespace memoria::msql {

namespace {

using logos::writ::Object;
using mcp::JsonWriter;
using mcp::ToolError;

constexpr unsigned char Brief[] = {
#embed "../../docs/reeve-brief.md"
    , 0};

constexpr std::string_view instructions =
    "A database with SQL (PostgreSQL's dialect), Datalog (Souffle's dialect) and Reeve, a small language that joins the two with functions, documents and tests. "
    "Read explain(about: \"reeve\") before the first program in Reeve: two pages, and six programs.\n"
    "Work in short rounds. ask reads. run tries a piece of code: it is undone, and the answer has its value and the rows that it would have changed; with commit: true "
    "it stays. define makes a module, or changes one item of it, and runs its tests. When a run failed, its answer has the line and the values of the variables there; "
    "explain(run: n) has its steps.\n"
    "In run the modules of the database are known by their names: shop.take(@{id: 1}). SQL in Reeve begins with the word sql: sql select * from orders.\n"
    "What there is: ask select schemaname, relname from pg_stat_user_tables. The program is relations too: reeve_modules(name, text, functions, tests, error, library), "
    "reeve_functions(module, name, kind, open, arguments, result, line, last_line, text), reeve_calls(module, function, line, callee_module, callee, kind, problem), "
    "reeve_uses(module, function, line, does, schema, relation, column, problem), reeve_methods(service, method, field, type, required, direction). Before a column is changed: select module, function, line from reeve_uses where relation = 'orders' and \"column\" = 'note'.";

constexpr mcp::Tool tool_list[] = {
    {"define", "Define a module or an item of it",
     "Make a module of Reeve, or change it. text: a whole module, which begins with `module name;`, or, with module, one or more items (fn, task, rules, schema, const, test, use, actor): "
     "each takes the place of the one of its name, or is added. Then the module's tests run. Returns {ok, module, functions, notes, tests, kept}, or {ok: false, errors: [{line, column, message, text}]}.",
     R"({"type":"object","properties":{"text":{"type":"string","description":"The module's text, or items of it"},)"
     R"("module":{"type":"string","description":"The module that the items go into; it is there already"},)"
     R"("try":{"type":"boolean","default":false,"description":"Check and test it, and leave the database as it was"}},)"
     R"("required":["text"],"additionalProperties":false})",
     false},
    {"run", "Run a piece of code",
     "Run statements of Reeve, with fn, rules, schema among them if you need some. The value is that of the last expression, or of return. What it did is undone unless commit is true. Returns {ok, value, "
     "changes: [{table, inserted, updated, deleted, rows: [{was, now}]}], log, run, steps}, and if it failed error: {kind, message, hint, frames: [{function, line, text, vars}]}, the place first.",
     R"({"type":"object","properties":{"code":{"type":"string","description":"shop.take(@{id: 1}) or let n = value(sql select count(*) from orders); n * 2"},)"
     R"("commit":{"type":"boolean","default":false,"description":"Keep what it did"},)"
     R"("timeout":{"type":"integer","minimum":1,"maximum":600,"default":30,"description":"Seconds"}},)"
     R"("required":["code"],"additionalProperties":false})",
     false},
    {"ask", "Ask a question",
     "The rows of one query, in SQL or in Datalog; it cannot change anything. A Datalog program names the database's tables by .table and its result by .output. Returns {columns, rows, row_count, truncated}.",
     R"({"type":"object","properties":{"sql":{"type":"string","description":"select .., with .., show .."},)"
     R"("datalog":{"type":"string","description":"A program instead: .table road(a, b) .decl r(a: symbol, b: symbol) .output r r(a, b) :- road(a, b)."},)"
     R"("limit":{"type":"integer","minimum":1,"maximum":10000,"default":200,"description":"At most this many rows are returned"},)"
     R"("timeout":{"type":"integer","minimum":1,"maximum":600,"default":30,"description":"Seconds"}},"additionalProperties":false})",
     true},
    {"explain", "Explain a plan, a run, the language",
     "One of: sql, the plan of a query, with analyze its times and rows; run, the steps of one of the last 10 runs, a line each (calls, values of variables, statements of SQL, errors), with step the "
     "variables as they were there; why, a piece of code whose value is a relation of a set of rules, routes(sql select a, b from road).reach, with row, some of its columns: why the row is there, a tree of rules "
     "and rows, or what is missing for it; about: \"reeve\", the language in brief with six programs, or the name of a service, its methods with what they take and give.",
     R"({"type":"object","properties":{"sql":{"type":"string"},"analyze":{"type":"boolean","default":false,"description":"Run it, and undo what it did"},)"
     R"("run":{"type":"integer","minimum":1},"step":{"type":"integer","minimum":1,"description":"The variables at this step"},)"
     R"("after":{"type":"integer","minimum":0,"default":0,"description":"Steps after this one"},)"
     R"("limit":{"type":"integer","minimum":1,"maximum":10000,"default":200,"description":"At most this many steps"},)"
     R"("why":{"type":"string"},"row":{"type":"object","description":"The row asked about, {\"a\": \"x\", \"b\": \"z\"}; a column left out may be anything"},)"
     R"("about":{"type":"string","description":"reeve, or a service"}},"additionalProperties":false})",
     true},
};

constexpr mcp::About about_msql{"msql", "Memoria SQL and Reeve", "0.1.0", instructions};

using Answer = std::expected<std::string, ToolError>;
template <class T> using Got = std::expected<T, ToolError>;

std::unexpected<ToolError> wrong(std::string message) { return std::unexpected(ToolError{std::move(message)}); }

Got<std::optional<std::string>> text_of(const Object& args, std::string_view key)
{
    const auto v = args.is_map() ? args.get(key) : logos::writ::MaybeObject{};
    if (!v || v->is_null()) return std::nullopt;
    if (const auto s = v->as_str()) return std::string(*s);
    return wrong(std::string(key) + " must be a string");
}
Got<std::optional<int64_t>> number_of(const Object& args, std::string_view key, int64_t least, int64_t most)
{
    const auto v = args.is_map() ? args.get(key) : logos::writ::MaybeObject{};
    if (!v || v->is_null()) return std::nullopt;
    const auto n = v->as_i64();
    if (!n) return wrong(std::string(key) + " must be an integer");
    if (*n < least || *n > most) return wrong(std::format("{} must be from {} to {}", key, least, most));
    return *n;
}
Got<bool> flag_of(const Object& args, std::string_view key)
{
    const auto v = args.is_map() ? args.get(key) : logos::writ::MaybeObject{};
    if (!v || v->is_null()) return false;
    const auto b = v->as_bool();
    if (!b) return wrong(std::string(key) + " must be true or false");
    return *b;
}

std::string literal(std::string_view s)
{
    std::string r = "'";
    for (char c: s) r += c == '\'' ? std::string("''") : std::string(1, c);
    return r + "'";
}
std::string dollars(std::string_view s)
{
    std::string tag = "$reeve$";
    for (int i = 1; s.find(tag) != std::string_view::npos; i++) tag = std::format("$reeve{}$", i);
    return tag + std::string(s) + tag;
}
std::string name_quoted(std::string_view s)
{
    std::string r = "\"";
    for (char c: s) r += c == '"' ? std::string("\"\"") : std::string(1, c);
    return r + "\"";
}
std::string_view line_of(std::string_view text, int line)
{
    size_t b = 0;
    for (int i = 1; i < line; i++) {
        b = text.find('\n', b);
        if (b == std::string_view::npos) return {};
        b++;
    }
    return text.substr(b, std::min(text.find('\n', b), text.size()) - b);
}

// An error for a model: what is wrong, where, what helps.
std::string told(const RunError& e)
{
    std::string r = e.sqlstate + ": " + e.message;
    if (e.position > 0 && !e.query.empty()) {
        int line = 1, column = 1, n = 1;
        for (size_t i = 0; i < e.query.size() && n < e.position; i++) {
            if (e.query[i] == '\n') line++, column = 1, n++;
            else if ((uint8_t(e.query[i]) & 0xC0) != 0x80) column++, n++;
        }
        r += std::format("\nat {}:{}: {}", line, column, line_of(e.query, line));
    }
    if (!e.detail.empty()) r += "\n" + e.detail;
    if (!e.hint.empty()) r += "\nhint: " + e.hint;
    if (!e.context.empty()) r += "\n" + e.context;
    return r;
}

// A value as JSON, by its type's OID.
void cell(JsonWriter& w, const std::optional<std::string>& v, uint32_t type)
{
    if (!v) {
        w.null();
        return;
    }
    switch (type) {
        case 16: w.value(*v == "t" || *v == "true"); return;
        case 20: case 21: case 23: case 26: case 700: case 701: case 1700:
            if (!v->empty() && std::ranges::all_of(*v, [](char c) { return (c >= '0' && c <= '9') || c == '-' || c == '.' || c == 'e' || c == 'E' || c == '+'; })) {
                w.raw(*v);
                return;
            }
            break;
        case 114: case 3802: w.raw(*v); return;
        default: break;
    }
    w.value(*v);
}

class DatabaseService: public mcp::Service {
public:
    explicit DatabaseService(Connection& c): c_(c) {}
    const mcp::About& about() const noexcept override { return about_msql; }
    std::span<const mcp::Tool> tools() const noexcept override { return tool_list; }

    Answer call(std::string_view tool, const Object& args) override
    {
        if (tool == "define") return define(args);
        if (tool == "run") return run(args);
        if (tool == "ask") return ask(args);
        return explain(args);
    }

private:
    Connection& c_;

    std::optional<RunError> exec(const std::string& sql, ResultSet* last = nullptr)
    {
        auto e = c_.run(sql, [&](ResultSet&& r) { if (last) *last = std::move(r); });
        (void)c_.notices();
        return e;
    }
    // A block of statements, undone unless `keep` says so.
    struct Block {
        DatabaseService& s;
        bool open{};
        ~Block() { if (open) (void)s.exec("rollback"); }
        std::optional<RunError> begin(const char* how = "begin")
        {
            auto e = s.exec(how);
            open = !e;
            return e;
        }
        std::optional<RunError> commit()
        {
            open = false;
            auto e = s.exec("commit");
            if (e) (void)s.exec("rollback");
            return e;
        }
    };
    std::optional<RunError> limit_time(const Object& args, std::string& bad)
    {
        const auto t = number_of(args, "timeout", 1, 600);
        if (!t) {
            bad = t.error().message;
            return std::nullopt;
        }
        return exec(std::format("set statement_timeout = '{}s'", t->value_or(30)));
    }

    // ---- define

    // The module that a text says it is of.
    static std::string module_of(std::string_view t)
    {
        auto space = [&] {
            for (;;) {
                while (!t.empty() && std::isspace(uint8_t(t[0]))) t.remove_prefix(1);
                if (t.starts_with("//")) t.remove_prefix(std::min(t.find('\n'), t.size()));
                else if (t.starts_with("/*")) {
                    const size_t e = t.find("*/", 2);
                    t.remove_prefix(e == std::string_view::npos ? t.size() : e + 2);
                }
                else return;
            }
        };
        space();
        if (!t.starts_with("module")) return {};
        t.remove_prefix(6);
        space();
        size_t n = 0;
        while (n < t.size() && (std::isalnum(uint8_t(t[n])) || t[n] == '_' || t[n] == '.' || (uint8_t(t[n]) & 0x80))) n++;
        return std::string(t.substr(0, n));
    }
    // "line 3:5: what (hint)", a line each, with the text's lines beside them.
    static std::string errors(const RunError& e, std::string_view text)
    {
        JsonWriter w;
        w.begin_object().key("ok").value(false).key("errors").begin_array();
        std::string all = e.detail.starts_with("line ") ? e.detail : e.message;
        bool hinted = false;
        for (size_t b = 0; b < all.size();) {
            const size_t z = std::min(all.find('\n', b), all.size());
            std::string_view l = std::string_view(all).substr(b, z - b);
            b = z + 1;
            int line = 0, column = 0;
            w.begin_object();
            if (l.starts_with("line ")) {
                const char* end = l.data() + l.size();
                auto r = std::from_chars(l.data() + 5, end, line);
                if (r.ec == std::errc{} && r.ptr < end && *r.ptr == ':') {
                    auto q = std::from_chars(r.ptr + 1, end, column);
                    if (q.ec == std::errc{} && end - q.ptr > 1 && *q.ptr == ':') {
                        l = std::string_view(q.ptr + 2, size_t(end - q.ptr - 2));
                        w.key("line").value(line).key("column").value(column);
                        w.key("text").value(line_of(text, line));
                    }
                }
            }
            w.key("message").value(l);
            if (all == e.message && !e.hint.empty() && !hinted) {
                w.key("hint").value(e.hint);
                hinted = true;
            }
            w.end_object();
        }
        w.end_array();
        if (!e.detail.empty() && !e.detail.starts_with("line ")) w.key("detail").value(e.detail);
        w.end_object();
        return w.take();
    }
    Answer define(const Object& args)
    {
        const auto text = text_of(args, "text"), module = text_of(args, "module");
        const auto trying = flag_of(args, "try");
        if (!text) return std::unexpected(text.error());
        if (!module) return std::unexpected(module.error());
        if (!trying) return std::unexpected(trying.error());
        if (!*text) return wrong("text is missing");
        std::string all = **text, name = module_of(all);
        if (*module && name.empty()) {
            name = **module;
            ResultSet r;
            if (auto e = exec("select reeve_with(" + literal(name) + ", " + literal(all) + ")", &r)) return e->message.starts_with("line ") ? Answer(errors(*e, all)) : wrong(told(*e));
            all = r.rows.at(0).at(0).value_or("");
        }
        else if (*module && **module != name) return wrong(std::format("the text is of the module {}, and module says {}", name, **module));
        else if (name.empty()) return wrong("the text begins with `module name;`; or give items of a module, and its name as module");
        std::string bad;
        if (auto e = limit_time(args, bad)) return wrong(told(*e));
        Block block{*this};
        if (auto e = block.begin()) return wrong(told(*e));
        if (auto e = exec("create or replace module as " + dollars(all))) return e->sqlstate == "42601" && e->message.starts_with("line ") ? Answer(errors(*e, all)) : wrong(told(*e));
        ResultSet fns, notes, tests;
        if (auto e = exec("select p.proname, case p.prokind when 'p' then 'task' else 'fn' end, replace(pg_get_function_arguments(p.oid), 'IN ', ''), pg_get_function_result(p.oid) from pg_proc p "
                          "join pg_namespace n on n.oid = p.pronamespace where n.nspname = " + literal(name) + " and p.proname not in ('module', 'test') order by 1", &fns)) return wrong(told(*e));
        // What may be right and looks wrong: a table that is not there now, a function of another module that is not.
        if (auto e = exec("select function, line, problem from reeve_uses where module = " + literal(name) + " and problem is not null union all "
                          "select function, line, problem from reeve_calls where module = " + literal(name) + " and problem is not null order by 2", &notes)) return wrong(told(*e));
        if (auto e = exec("select test, ok, error from " + name_quoted(name) + ".test()", &tests)) return wrong(told(*e));
        if (!*trying) {
            if (auto e = block.commit()) return wrong(told(*e));
        }
        JsonWriter w;
        const bool good = std::ranges::all_of(tests.rows, [](const auto& r) { return r[1] == "t" || r[1] == "true"; });
        w.begin_object().key("ok").value(true).key("module").value(name).key("kept").value(!*trying).key("functions").begin_array();
        for (const auto& r: fns.rows) w.value(std::format("{} {}({}){}", r[1].value_or(""), r[0].value_or(""), r[2].value_or(""), r[3] ? " -> " + *r[3] : ""));
        w.end_array().key("notes").begin_array();
        for (const auto& r: notes.rows) {
            w.begin_object().key("function").value(r[0].value_or("")).key("line");
            cell(w, r[1], 23);
            w.key("text").value(line_of(all, std::atoi(r[1].value_or("0").c_str()))).key("note").value(r[2].value_or("")).end_object();
        }
        w.end_array().key("tests_hold").value(good).key("tests").begin_array();
        for (const auto& r: tests.rows) {
            w.begin_object().key("test").value(r[0].value_or("")).key("ok");
            cell(w, r[1], 16);
            if (r[2]) {
                w.key("error");
                cell(w, r[2], 3802);
            }
            w.end_object();
        }
        w.end_array().end_object();
        return w.take();
    }

    // ---- run

    Answer run(const Object& args)
    {
        const auto code = text_of(args, "code");
        const auto commit = flag_of(args, "commit");
        if (!code) return std::unexpected(code.error());
        if (!commit) return std::unexpected(commit.error());
        if (!*code) return wrong("code is missing");
        std::string bad;
        if (auto e = limit_time(args, bad)) return wrong(told(*e));
        if (!bad.empty()) return wrong(bad);
        ResultSet r;
        const auto e = exec(*commit ? "do " + dollars(**code) + " language reeve" : "select reeve_try(" + literal(**code) + ")", &r);
        if (!e && !*commit) return r.rows.at(0).at(0).value_or("null");
        // What was kept, and what broke off: the session has the report.
        ResultSet last;
        const auto none = exec("select reeve_report(), reeve_report() -> 'error' ->> 'message'", &last);
        if (e && (none || last.rows.empty() || last.rows[0][1] != e->message)) return wrong(told(*e));
        if (none) return wrong(told(*none));
        return last.rows.at(0).at(0).value_or("null");
    }

    // ---- ask

    static std::string rows_json(const ResultSet& r, size_t limit)
    {
        JsonWriter w;
        w.begin_object().key("columns").begin_array();
        for (const auto& n: r.names) w.value(n);
        w.end_array().key("rows").begin_array();
        const size_t n = std::min(limit, r.rows.size());
        for (size_t i = 0; i < n; i++) {
            w.begin_array();
            for (size_t c = 0; c < r.rows[i].size(); c++) cell(w, r.rows[i][c], r.types[c]);
            w.end_array();
        }
        w.end_array().key("row_count").value(int64_t(n)).key("truncated").value(r.rows.size() > limit).end_object();
        return w.take();
    }
    // What there is, when a query named what is not: the tables, or the columns of those it names.
    std::string there_is(const RunError& e, const std::string& text)
    {
        const bool table = e.sqlstate == "42P01";
        if (!table && e.sqlstate != "42703") return {};
        (void)exec("rollback");
        ResultSet r;
        const std::string from = " from information_schema.columns where table_schema not in ('pg_catalog', 'information_schema')";
        if (exec(table ? "select distinct table_schema || '.' || table_name" + from + " order by 1 limit 100"
                       : "select table_name || '(' || string_agg(column_name, ', ' order by ordinal_position) || ')'" + from + " and strpos(lower(" + literal(text) + "), lower(table_name)) > 0 group by table_schema, table_name", &r)) return {};
        std::string s;
        for (const auto& x: r.rows) s += (s.empty() ? table ? "\nthe tables: " : "\nthe columns: " : ", ") + x.at(0).value_or("");
        return s;
    }
    Answer ask(const Object& args)
    {
        const auto sql = text_of(args, "sql"), datalog = text_of(args, "datalog");
        const auto limit = number_of(args, "limit", 1, 10000);
        if (!sql) return std::unexpected(sql.error());
        if (!datalog) return std::unexpected(datalog.error());
        if (!limit) return std::unexpected(limit.error());
        if (bool(*sql) == bool(*datalog)) return wrong("give sql or datalog");
        constexpr std::string_view around = "select * from (datalog '";
        const std::string text = *sql ? **sql : "select * from (datalog " + literal(**datalog) + ") x";
        // An error's place is told in the text that the model gave, with what there is by such names.
        auto failed = [&](RunError e, size_t before) {
            if (*datalog) before += around.size();
            if (e.position > int(before)) {
                e.position -= int(before);
                e.query = *sql ? **sql : **datalog;
            }
            return wrong(told(e) + there_is(e, text));
        };
        const auto parsed = sql::parse_sql(text);
        bool cursor = false;
        if (parsed) {
            if (parsed->size() != 1) return wrong("one query, please; statements that belong together are for run");
            const auto kind = parsed->front()->kind;
            cursor = kind == sql::SK::select;
            if (!cursor && kind != sql::SK::show && kind != sql::SK::explain) return wrong("ask only reads: use run, `sql " + text.substr(0, 60) + "`, which is undone unless commit is true");
        }
        std::string bad;
        if (auto e = limit_time(args, bad)) return wrong(told(*e));
        if (!bad.empty()) return wrong(bad);
        const size_t most = size_t(limit->value_or(200));
        Block block{*this};
        if (auto e = block.begin("begin read only")) return wrong(told(*e));
        ResultSet r;
        if (!cursor) {
            if (auto e = exec(text, &r)) return failed(std::move(*e), 0);
            return rows_json(r, most);
        }
        // Not more rows than are asked for.
        const std::string before = "declare mcp_ask no scroll cursor for ";
        if (auto e = exec(before + text)) return failed(std::move(*e), before.size());
        if (auto e = exec(std::format("fetch {} from mcp_ask", most + 1), &r)) return wrong(told(*e));
        return rows_json(r, most);
    }

    // ---- explain

    Answer explain(const Object& args)
    {
        const auto sql = text_of(args, "sql"), about = text_of(args, "about"), why = text_of(args, "why");
        const auto analyze = flag_of(args, "analyze");
        const auto run = number_of(args, "run", 1, INT32_MAX), step = number_of(args, "step", 1, INT32_MAX), after = number_of(args, "after", 0, INT32_MAX),
                   limit = number_of(args, "limit", 1, 10000);
        if (!sql) return std::unexpected(sql.error());
        if (!about) return std::unexpected(about.error());
        if (!why) return std::unexpected(why.error());
        if (!analyze) return std::unexpected(analyze.error());
        for (const auto* n: {&run, &step, &after, &limit}) if (!*n) return std::unexpected(n->error());
        if (int(bool(*sql)) + int(bool(*about)) + int(bool(*run)) + int(bool(*why)) != 1) return wrong("give one of sql, run, why and about");
        if (*about) return **about == "reeve" ? Answer(std::string(reinterpret_cast<const char*>(Brief))) : service(**about);
        if (*sql) {
            Block block{*this};
            if (auto e = block.begin()) return wrong(told(*e));
            ResultSet r;
            if (auto e = exec((*analyze ? "explain analyze " : "explain ") + **sql, &r)) return wrong(told(*e));
            std::string text;
            for (const auto& l: r.rows) text += l.at(0).value_or("") + "\n";
            return text;
        }
        if (*why) {
            const auto row = args.get("row");
            if (row && !row->is_null() && !row->is_map()) return wrong("row must be an object, {\"a\": \"x\"}");
            JsonWriter w;
            if (row && !row->is_null()) w.value(*row);
            ResultSet r;
            if (auto e = exec("select reeve_why(" + literal(**why) + ", " + literal(w.take()) + ")", &r)) return wrong(told(*e));
            return r.rows.at(0).at(0).value_or("");
        }
        return *step ? variables(**run, **step) : steps(**run, after->value_or(0), limit->value_or(200));
    }
    // What a service says of itself (docs/reeve-services-design.md, 9); it is asked if nobody has asked it yet.
    Answer service(const std::string& name)
    {
        for (const char* ask: {"", ", true"}) {
            ResultSet r;
            if (auto e = exec("select jsonb_pretty(reeve_service(" + literal(name) + ask + "))", &r)) {
                if (e->sqlstate != "42704") return wrong(told(*e));
                ResultSet all;
                if (auto x = exec("select coalesce(string_agg(srvname, ', ' order by srvname), 'none') from pg_foreign_server", &all)) return wrong(told(*x));
                return wrong(std::format("about is \"reeve\" or the name of a service; the services here: {}", all.rows.at(0).at(0).value_or("")));
            }
            if (r.rows.at(0).at(0)) return *r.rows[0][0];
        }
        return wrong(std::format("the service {} has not said what it is", name));
    }
    Answer steps(int64_t run, int64_t after, int64_t limit)
    {
        ResultSet r;
        if (auto e = exec(std::format("select step, depth, function, line, kind, name, value, rows, us from reeve_steps where run = {} and step > {} order by step limit {}", run, after, limit + 1), &r)) {
            return wrong(told(*e));
        }
        if (r.rows.empty()) {
            ResultSet all;
            if (auto e = exec("select coalesce(string_agg(run::text, ', ' order by run), 'none yet') from reeve_runs", &all)) return wrong(told(*e));
            return wrong(std::format("run {} has no steps after {}; the runs that are kept: {}", run, after, all.rows.at(0).at(0).value_or("")));
        }
        std::string text;
        for (size_t i = 0; i < std::min(size_t(limit), r.rows.size()); i++) {
            const auto& x = r.rows[i];
            auto at = [&](size_t c) { return x[c].value_or(""); };
            const std::string kind = at(4), pad(size_t(std::min(20, std::atoi(at(1).c_str()))) * 2, ' ');
            text += std::format("{:>5} {}{}:{} ", at(0), pad, at(2), at(3));
            if (kind == "set") text += at(5) + " = " + at(6);
            else if (kind == "sql") {
                std::string one = at(5);
                for (char& c: one) if (c == '\n') c = ' ';
                text += one + (at(6) == "[]" ? "" : "  " + at(6)) + (x[7] ? std::format("  -> {} rows, {} us", at(7), at(8)) : "  -> an error");
            }
            else if (kind == "error") text += (at(5).empty() ? "error " : "error, caught: ") + at(6);
            else text += kind + " " + at(5) + (at(5).empty() ? "" : " ") + at(6);
            text += "\n";
        }
        if (r.rows.size() > size_t(limit)) text += std::format("more: after {}\n", r.rows[size_t(limit) - 1][0].value_or(""));
        return text;
    }
    // The variables of the call that a step is in, as they are after it.
    Answer variables(int64_t run, int64_t step)
    {
        ResultSet r;
        if (auto e = exec(std::format("select step, depth, function, line, kind, name, value from reeve_steps where run = {} and step <= {} order by step desc", run, step), &r)) return wrong(told(*e));
        if (r.rows.empty() || r.rows[0][0] != std::to_string(step)) return wrong(std::format("run {} has no step {}", run, step));
        const auto depth = std::atoi(r.rows[0][1].value_or("0").c_str());
        JsonWriter w;
        w.begin_object().key("function").value(r.rows[0][2].value_or("")).key("line").value(int64_t(std::atoi(r.rows[0][3].value_or("0").c_str())));
        std::map<std::string, std::string> vars;
        for (const auto& x: r.rows) {
            if (std::atoi(x[1].value_or("0").c_str()) != depth) continue;
            if (x[4] == "set") vars.emplace(x[5].value_or(""), x[6].value_or("null"));
            if (x[4] == "call") {
                w.key("arguments").raw(x[6].value_or("{}"));
                break;
            }
        }
        w.key("vars").begin_object();
        for (const auto& [n, v]: vars) w.key(n).raw(v);
        w.end_object().end_object();
        return w.take();
    }
};

}

int run_mcp(Connection& c)
{
    DatabaseService service(c);
    mcp::Server server(service);
    server.serve(std::cin, std::cout);
    if (auto e = c.finish()) {
        std::cerr << "msql: " << e->message << "\n";
        return 1;
    }
    return 0;
}

}
