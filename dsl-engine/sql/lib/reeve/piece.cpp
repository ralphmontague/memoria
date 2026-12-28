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


// Pieces of code run for a model or a person who tries (docs/reeve-design.md, 11.2, 11.3).

#include "actor_world.hpp"
#include "changes.hpp"
#include "reeve.hpp"
#include "vm.hpp"

#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <format>

namespace memoria::sql::reeve {

// The name that an error says is not there, in quotes or `column q.name does not exist`,
// and the nearest one that is.
std::string near_hint(const SessionCatalog& cat, const Error& e, std::string_view query)
{
    const std::string state = sqlstate(e), m = sql_message(e);
    if (state != "42P01" && state != "42703") return {};
    std::string name;
    if (const size_t b = m.find('"'), z = b == std::string::npos ? b : m.find('"', b + 1); z != std::string::npos) name = m.substr(b + 1, z - b - 1);
    else if (const size_t e = m.find(" does not exist"); m.starts_with("column ") && e != std::string::npos) name = m.substr(7, e - 7);
    else return {};
    name = name.substr(name.rfind('.') + 1);
    std::vector<std::string> all;
    const auto c = cat.contents();
    if (state == "42P01") {
        for (const auto& t: c.tables) all.push_back(t->name);
        for (const auto* v: c.views) all.push_back(v->name);
    }
    else {
        for (const auto& t: c.tables) {
            if (!query.empty() && !query.contains(t->name)) continue;
            for (const auto& x: t->cols) all.push_back(x.name);
        }
    }
    const auto near = nearest(name, all);
    return near.empty() ? std::string() : std::format("is `{}` meant?", near);
}

namespace {

constexpr size_t MostRows = 1000, MostValue = 200000;

// The database's modules that a text names before a dot.
std::vector<std::string> modules_named(const SessionCatalog& cat, std::string_view text)
{
    std::vector<std::string> r;
    for (const auto& f: cat.contents().functions) {
        if (f->language != "reeve" || f->name != "module" || !f->args.empty()) continue;
        std::string name = cat.schema_name(f->schema);
        const std::string as = name.substr(name.rfind('.') + 1);
        auto word = [](char c) { return std::isalnum(uint8_t(c)) || c == '_'; };
        for (size_t i = text.find(as); i != std::string_view::npos; i = text.find(as, i + 1)) {
            if (i && (word(text[i - 1]) || text[i - 1] == '.')) continue;
            size_t e = i + as.size();
            while (e < text.size() && std::isspace(uint8_t(text[e]))) e++;
            if (e < text.size() && text[e] == '.' && !text.substr(e).starts_with("..")) {
                r.push_back(std::move(name));
                break;
            }
        }
    }
    return r;
}

std::string errors_json(std::string_view text, const std::vector<Diag>& errors)
{
    std::string r = "[";
    for (const auto& e: errors) {
        const auto [line, column] = line_column(text, e.pos);
        r += std::format("{}{{\"line\": {}, \"column\": {}, \"message\": {}", r.size() > 1 ? ", " : "", line, column, json_text(e.what));
        if (!e.hint.empty()) r += ", \"hint\": " + json_text(e.hint);
        r += "}";
    }
    return r + "]";
}

std::string frames_of(const Trace& t)
{
    std::string r = "[";
    for (const auto& f: t.frames) {
        r += std::format("{}{{\"function\": {}, \"line\": {}, \"text\": {}, \"vars\": {}}}", r.size() > 1 ? ", " : "", json_text(f.function), f.line, json_text(f.text), f.vars);
    }
    if (t.more_frames) r += std::format("{}{{\"more\": {}}}", r.size() > 1 ? ", " : "", t.more_frames);
    return r + "]";
}

struct Watch {
    SessionState& state;
    Storage& st;
    Trace trace;
    Changes changes;
    ChangeListener* const before;
    Watch(SessionState& s, Storage& storage): state(s), st(storage), before(storage.listen(&changes))
    {
        trace.writes_steps = true;
        state.trace = &trace;
    }
    ~Watch() { stop(); }
    void stop()
    {
        if (state.trace == &trace) {
            state.trace = nullptr;
            st.listen(before);
        }
    }
};

struct Piece {
    std::shared_ptr<const Program> program;
    std::vector<Diag> errors;
};
Piece piece_of(const SessionCatalog& cat, std::string_view text, bool trying)
{
    const auto modules = modules_named(cat, text);
    auto parsed = parse_piece(text, modules, FnKind::test);
    if (parsed.module && !trying) {
        // By what it does it is a task's or a function's.
        const bool task = parsed.module->tasks || std::ranges::any_of(parsed.module->references, [&](const auto& c) {
            const auto schema = c.module.empty() ? std::nullopt : cat.schema_oid(c.module);
            return schema && std::ranges::any_of(cat.functions(*schema, c.name), [](const auto& f) { return f->kind == 'p' && f->language == "reeve"; });
        });
        parsed = parse_piece(text, modules, task ? FnKind::task : FnKind::fn);
    }
    if (!parsed.module) return {nullptr, std::move(parsed.errors)};
    return {compile(parsed.module, std::string(text)), {}};
}

struct Outcome {
    std::string value{"null"};
    bool more{};                      // rows left out
    std::optional<Error> error;
};

Outcome run_piece(Ctx& ctx, const Piece& p, bool trying)
{
    Outcome o;
    Run run(ctx);
    run.testing = trying;
    auto r = run.call(p.program, p.program->module->piece, {});
    if (r && r->is(VT::relation)) r = run.rows(*r, MostRows + 1);
    if (r && r->is(VT::array) && r->as<ArrayO>().rows && r->as<ArrayO>().v.size() > MostRows) {
        r->as<ArrayO>().v.resize(MostRows);
        o.more = true;
    }
    if (r) o.value = brief(*r, MostValue);
    else o.error = std::move(r.error());
    return o;
}

std::string report_of(const SessionCatalog& cat, const Outcome& o, const Watch& w, const Ran& ran)
{
    std::string r = std::format("{{\"ok\": {}, \"run\": {}, \"kept\": {}", !o.error, ran.number, ran.kept);
    if (!o.error) r += ", \"value\": " + o.value;
    if (o.more) r += ", \"more\": true";
    if (o.error) {
        std::string e;
        if (auto v = error_value(*o.error)) {
            auto d = std::make_shared<Shape>();
            auto* doc = new DocO;
            const Val held = Val::of(VT::doc, doc);
            const auto& of = v->as<DocO>();
            std::string near;
            for (size_t i = 0; i < of.v.size(); i++) {
                if (of.shape->names[i] == "hint" && of.v[i].null()) near = near_hint(cat, *o.error, sql_internal_query(*o.error));
                if (of.v[i].null() && near.empty()) continue;
                d->names.push_back(of.shape->names[i]);
                doc->v.push_back(of.v[i].null() && of.shape->names[i] == "hint" ? Val::of_text(std::exchange(near, {})) : of.v[i]);
            }
            doc->shape = std::move(d);
            e = brief(held, 20000);
        }
        if (e.size() > 1) e.pop_back();
        else e = "{\"message\": " + json_text(sql_message(*o.error));
        r += ", \"error\": " + e + ", \"frames\": " + frames_of(w.trace) + "}";
    }
    r += ", \"changes\": " + w.changes.json() + ", \"log\": [";
    for (size_t i = 0; i < w.trace.log.size() && i < 200; i++) r += (i ? ", " : "") + json_text(w.trace.log[i]);
    r += std::format("], \"steps\": {}}}", ran.made);
    return r;
}

void keep_run(SessionState& s, Ran ran)
{
    s.runs.push_back(std::move(ran));
    while (s.runs.size() > SessionState::MostRuns) s.runs.pop_front();
}

bool undone_by_all(const Error& e) { return !has_sqlstate(e) || sqlstate(e) == "57014"; }

}

std::string error_frames(const Trace& t) { return frames_of(t); }

Expected<std::string> try_piece(std::string_view code, Storage& st, Ctx& ctx)
{
    auto& state = state_of(*ctx.session);
    if (state.trace) return fail("0A000", "a run that is watched does not begin another");
    Ran ran;
    ran.number = ++state.last_run;
    ran.code = code;
    const auto p = piece_of(st.catalog(), code, true);
    if (!p.program) {
        const auto [line, column] = line_column(code, p.errors[0].pos);
        ran.report = std::format("{{\"ok\": false, \"run\": {}, \"kept\": false, \"error\": {{\"kind\": \"42601\", \"message\": {}, \"errors\": {}}}, \"changes\": [], \"log\": [], \"steps\": 0}}", ran.number,
                                 json_text(std::format("line {}:{}: {}", line, column, p.errors[0].what)), errors_json(code, p.errors));
        keep_run(state, ran);
        return ran.report;
    }
    const int64_t began = microseconds();
    LOGOS_TRY(const uint64_t sub, ctx.session->sub_begin());
    const ActorsHere actors(*ctx.session, ctx);
    Watch w(state, st);
    auto o = run_piece(ctx, p, true);
    if (!o.error && !w.changes.empty()) {   // a commit would look at these
        auto checked = [&]() -> Expected<void> {
            LOGOS_TRY(auto s, ctx.session->nested_prepare("set constraints all immediate"));
            LOGOS_TRY(auto r, ctx.session->nested_run(*s, nullptr, {}, {}, ctx, 0));
            (void)r;
            return {};
        }();
        if (!checked) o.error = std::move(checked.error());
    }
    if (o.error) w.changes.back(0);
    ran.ok = !o.error;
    ran.us = microseconds() - began;
    ran.made = w.trace.made;
    ran.report = report_of(st.catalog(), o, w, ran);
    w.stop();
    ran.steps = std::move(w.trace.steps);
    LOGOS_TRY_VOID(ctx.session->sub_end(sub, true));
    std::string report = ran.report;
    keep_run(state, std::move(ran));
    if (o.error && undone_by_all(*o.error)) return Unexpected(std::move(*o.error));
    return report;
}

Expected<std::string> why_piece(std::string_view code, std::string_view row, Storage& st, Ctx& ctx)
{
    const auto p = piece_of(st.catalog(), code, true);
    if (!p.program) return told(code, p.errors);
    Val asked;
    if (!row.empty()) { LOGOS_TRY(asked, from_json(row)); }
    LOGOS_TRY(const uint64_t sub, ctx.session->sub_begin());
    auto r = [&]() -> Expected<std::string> {
        const ActorsHere actors(*ctx.session, ctx);
        Run run(ctx);
        run.testing = true;
        LOGOS_TRY(const auto of, run.call(p.program, p.program->module->piece, {}));
        return run.why(of, asked);
    }();
    LOGOS_TRY_VOID(ctx.session->sub_end(sub, true));
    return r;
}

Expected<void> do_piece(std::string_view code, Storage& st, Ctx& ctx)
{
    auto& state = state_of(*ctx.session);
    const auto p = piece_of(st.catalog(), code, false);
    if (!p.program) return told(code, p.errors);
    if (state.trace) {                       // one inside a run that is watched: its part
        auto o = run_piece(ctx, p, false);
        if (o.error) return Unexpected(std::move(*o.error));
        return {};
    }
    Ran ran;
    ran.number = ++state.last_run;
    ran.code = code;
    ran.kept = true;
    const int64_t began = microseconds();
    Watch w(state, st);
    auto o = run_piece(ctx, p, false);
    if (o.error) {
        w.changes.only_committed();
        ran.kept = !w.changes.empty();
    }
    ran.ok = !o.error;
    ran.us = microseconds() - began;
    ran.made = w.trace.made;
    ran.report = report_of(st.catalog(), o, w, ran);
    w.stop();
    ran.steps = std::move(w.trace.steps);
    keep_run(state, std::move(ran));
    if (o.error) return Unexpected(std::move(*o.error));
    return {};
}

std::optional<std::string> last_report(Session& s)
{
    const auto& runs = state_of(s).runs;
    if (runs.empty()) return std::nullopt;
    return runs.back().report;
}

std::vector<std::vector<SessionCell>> run_rows(const std::unordered_map<const void*, std::shared_ptr<void>>& caches, SessionRelation which)
{
    std::vector<std::vector<SessionCell>> r;
    const SessionState* state = state_in(caches);
    if (!state) return r;
    auto text = [](const std::string& x) { return x.empty() ? SessionCell{} : SessionCell{x}; };
    auto number = [](int64_t n) { return n < 0 ? SessionCell{} : SessionCell{n}; };
    for (const auto& x: state->runs) {
        if (which == SessionRelation::runs) {
            r.push_back({int64_t(x.number), x.code, x.kept, x.ok, x.us, int64_t(x.made), x.report});
            continue;
        }
        int64_t n = 0;
        for (const auto& t: x.steps) {
            r.push_back({int64_t(x.number), ++n, int64_t(t.depth), t.function, int64_t(t.line), std::string(t.kind), text(t.name), text(t.value), number(t.rows), number(t.us)});
        }
    }
    return r;
}

}
