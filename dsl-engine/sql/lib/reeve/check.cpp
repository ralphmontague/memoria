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

// Reeve's checker (docs/reeve-design.md, 3, 7, 8): what every name of a module is, where a
// thing may stand, how many arguments a call has; each piece of SQL read by SQL's parser.

#include "ast.hpp"

#include "../analyze/analyze.hpp"

#include <memoria/sql/errors.hpp>
#include <memoria/sql/parser.hpp>

#include <algorithm>
#include <format>
#include <set>

namespace memoria::sql::reeve {

namespace {

constexpr Builtin Builtins[] = {
    {"now", BI::now, 0, 0}, {"interval", BI::interval, 1, 1}, {"len", BI::len, 1, 1}, {"coalesce", BI::coalesce, 1, -1},
    {"rows", BI::rows, 1, 1}, {"row", BI::row, 1, 1}, {"value", BI::value, 1, 1}, {"exists", BI::exists, 1, 1}, {"count", BI::count, 1, 1},
    {"keep", BI::keep, 1, 1}, {"table", BI::table, 1, 1}, {"sql_text", BI::sql_text, 1, 2}, {"fail", BI::fail, 1, 3},
    {"assert", BI::assert_, 1, 2}, {"error_of", BI::error_of, 1, 1}, {"draft", BI::draft, 0, 1}, {"sum", BI::sum, 1, 1},
    {"min", BI::min, 1, -1}, {"max", BI::max, 1, -1}, {"log", BI::log, 1, 1}, {"keys", BI::keys, 1, 1}, {"has", BI::has, 2, 2},
    {"get", BI::get, 2, 3}, {"random", BI::random, 0, 0}, {"reject", BI::reject, 1, 1}, {"reply", BI::reply, 1, 1},
    {"next_id", BI::next_id, 0, 0}, {"pass", BI::pass, 1, 1}, {"stream", BI::stream, 1, 2}};

// The types of the language; SQL's others are known by their names.
constexpr std::string_view Types[] = {"any", "bool", "int", "bigint", "float", "numeric", "text", "bytes", "uuid", "date", "time", "timestamp",
                                      "timestamptz", "interval", "relation", "actor", "fn"};

class Checker {
public:
    Checker(Module& m, std::string_view text, std::vector<Diag>& errors, const DatalogLibrary* library): m_(m), text_(text), errors_(errors), library_(library) {}

    void run()
    {
        top_names();
        for (auto& s: m_.schemas) {
            for (auto& f: s.fields) type(f.type);
        }
        for (auto& c: m_.consts) {
            begin(*c, nullptr);
            in_const_ = true;
            expr(c->value);
            in_const_ = false;
            end();
        }
        for (auto& f: m_.fns) function(*f, nullptr);
        for (auto& r: m_.rules) rules(r, nullptr);
        for (auto& a: m_.actors) actor(a);
        for (auto& t: m_.tests) function(*t, nullptr);
        signatures();
        if (!used_.empty()) m_.library = std::make_shared<const LibraryTexts>(std::move(used_));
    }

private:
    struct Frame {
        Fn* fn;
        Frame* up;
        size_t scope0;       // its first scope in scopes_
        int loops{};
        bool transaction{};
        FnKind kind;         // a lambda's: that of the function it is in
    };
    Module& m_;
    std::string_view text_;
    std::vector<Diag>& errors_;
    const DatalogLibrary* library_;
    LibraryTexts used_;
    std::vector<std::vector<Var*>> scopes_;
    Frame* fr_{};
    std::vector<std::unique_ptr<Frame>> frames_;
    const Actor* actor_{};
    bool in_const_{};
    std::set<std::string, std::less<>> stubs_;

    void error(Pos at, std::string what, std::string hint = {})
    {
        if (errors_.size() < 40) errors_.push_back({at, std::move(what), std::move(hint)});
    }

    void top_names()
    {
        std::set<std::string, std::less<>> seen;
        auto once = [&](const std::string& n, Pos at) {
            if (!n.empty() && !seen.insert(n).second) error(at, std::format("the module has `{}` already", n));
        };
        for (const auto& u: m_.uses) once(u.as, u.pos);
        for (const auto& c: m_.consts) once(c->name, c->pos);
        for (const auto& s: m_.schemas) {
            once(s.name, s.pos);
            if (std::ranges::find(Types, s.name) != std::end(Types)) error(s.pos, std::format("`{}` is a type of the language", s.name));
        }
        for (const auto& f: m_.fns) {
            if (f->actor < 0) once(f->name, f->pos);
            if (f->actor < 0 && f->pub && (f->name == "module" || f->name == "test")) {
                error(f->pos, std::format("a module has a function `{}` of its own", f->name), "choose another name");
            }
        }
        for (const auto& r: m_.rules) once(r.name, r.pos);
        for (const auto& a: m_.actors) once(a.name, a.pos);
        std::set<std::string, std::less<>> titles;
        for (const auto& t: m_.tests) {
            if (!titles.insert(t->name).second) error(t->pos, std::format("two tests are called \"{}\"", t->name));
        }
    }

    // ---- Frames and variables

    void begin(Fn& f, Frame* up)
    {
        const FnKind kind = f.kind == FnKind::lambda && up ? up->kind : f.kind;
        frames_.push_back(std::make_unique<Frame>(Frame{&f, up, scopes_.size(), 0, up && f.kind == FnKind::lambda && up->transaction, kind}));
        fr_ = frames_.back().get();
        f.parent = up ? up->fn : nullptr;
        scopes_.emplace_back();
        for (auto& v: f.vars) declare(*v);
    }
    void end()
    {
        scopes_.resize(fr_->scope0);
        fr_ = fr_->up;
        frames_.pop_back();
    }
    void declare(Var& v)
    {
        if (v.name.empty()) return;
        for (const Var* o: scopes_.back()) {
            if (o->name == v.name) {
                error(v.pos, std::format("there is a variable `{}` here already", v.name), std::format("`{} = ..;` changes it", v.name));
            }
        }
        v.fn = fr_->fn;
        v.slot = fr_->fn->slots++;
        scopes_.back().push_back(&v);
    }
    // The variable of a name; one of a function around is boxed, and each function between takes it along.
    Var* find(std::string_view name)
    {
        for (size_t i = scopes_.size(); i-- > 0;) {
            for (Var* v: scopes_[i]) {
                if (v->name != name) continue;
                for (Frame* f = fr_; f && f->fn != v->fn; f = f->up) {
                    v->boxed = true;
                    if (std::ranges::find(f->fn->outer, v) == f->fn->outer.end()) f->fn->outer.push_back(v);
                }
                return v;
            }
        }
        return nullptr;
    }
    struct Scope {
        Checker& c;
        explicit Scope(Checker& x): c(x) { c.scopes_.emplace_back(); }
        ~Scope() { c.scopes_.pop_back(); }
    };

    bool in_step() const { return fr_->kind == FnKind::on || (fr_->fn->actor >= 0 && fr_->kind == FnKind::fn); }
    bool outside() const { return fr_->kind == FnKind::task || fr_->kind == FnKind::action; }

    // ---- Names

    template <class V, class F>
    static int index_of(const V& v, std::string_view name, F&& named)
    {
        for (size_t i = 0; i < v.size(); i++) {
            if (named(v[i]) == name) return int(i);
        }
        return -1;
    }
    int schema_index(std::string_view n) const { return index_of(m_.schemas, n, [](const Schema& s) -> std::string_view { return s.name; }); }

    bool top(Expr& e)
    {
        const auto& n = e.text;
        if (actor_) {
            for (int i: actor_->fns) {
                if (m_.fns[size_t(i)]->name == n && m_.fns[size_t(i)]->kind == FnKind::fn) return e.is = NameKind::fn, e.index = i, true;
            }
            if (n == "self") return e.is = NameKind::self, true;
        }
        for (size_t i = 0; i < m_.fns.size(); i++) {
            if (m_.fns[i]->actor < 0 && m_.fns[i]->name == n) return e.is = NameKind::fn, e.index = int(i), true;
        }
        if ((e.index = index_of(m_.consts, n, [](const auto& c) -> std::string_view { return c->name; })) >= 0) return e.is = NameKind::constant, true;
        if ((e.index = index_of(m_.rules, n, [](const Rules& r) -> std::string_view { return r.name; })) >= 0) return e.is = NameKind::rules, true;
        if ((e.index = index_of(m_.actors, n, [](const Actor& a) -> std::string_view { return a.name; })) >= 0) return e.is = NameKind::actor, true;
        if ((e.index = schema_index(n)) >= 0) return e.is = NameKind::schema, true;
        if ((e.index = index_of(m_.uses, n, [](const Use& u) -> std::string_view { return u.as; })) >= 0) {
            return e.is = m_.uses[size_t(e.index)].service ? NameKind::service : NameKind::module, true;
        }
        if ((e.index = index_of(Builtins, n, [](const Builtin& b) { return b.name; })) >= 0) return e.is = NameKind::builtin, true;
        return false;
    }
    template <size_t N>
    static int index_of(const Builtin (&v)[N], std::string_view name, auto&& named)
    {
        for (size_t i = 0; i < N; i++) {
            if (named(v[i]) == name) return int(i);
        }
        return -1;
    }
    std::vector<std::string> known_names() const
    {
        std::vector<std::string> r;
        for (const auto& s: scopes_) for (const Var* v: s) r.push_back(v->name);
        for (const auto& f: m_.fns) r.push_back(f->name);
        for (const auto& c: m_.consts) r.push_back(c->name);
        for (const auto& x: m_.rules) r.push_back(x.name);
        for (const auto& a: m_.actors) r.push_back(a.name);
        for (const auto& u: m_.uses) r.push_back(u.as);
        for (const auto& b: Builtins) r.emplace_back(b.name);
        return r;
    }
    // A name as a value. `called`: before `(`.
    void name(Expr& e, bool called)
    {
        if (e.text.empty()) return;
        if (Var* v = find(e.text)) {
            e.is = NameKind::var;
            e.var = v;
            return;
        }
        if (top(e)) {
            if (called) return;
            if (e.is == NameKind::fn || e.is == NameKind::constant) refer(e.pos, {}, e.text, e.is == NameKind::fn ? "fn" : "const");
            switch (e.is) {
                case NameKind::fn:
                    if (m_.fns[size_t(e.index)]->kind == FnKind::task) error(e.pos, std::format("`{}` is a task: it can only be called", e.text));
                    return;
                case NameKind::constant: case NameKind::self: return;
                case NameKind::actor: error(e.pos, std::format("`{}` is an actor: `{}.new(..)` makes one", e.text, e.text)); return;
                case NameKind::schema: error(e.pos, std::format("`{}` is a schema: `x as {}` checks a value", e.text, e.text)); return;
                case NameKind::builtin: case NameKind::rules: error(e.pos, std::format("`{}` is a function: write `{}(..)`", e.text, e.text)); return;
                case NameKind::module: case NameKind::service: error(e.pos, std::format("`{}` is a {}: write `{}.name(..)`", e.text, e.is == NameKind::module ? "module" : "service", e.text)); return;
                default: return;
            }
        }
        if (called) {
            e.is = NameKind::sqlfn;   // of SQL's own, looked for at the definition
            m_.sql_functions.emplace_back(e.text, e.pos);
            refer(e.pos, {}, e.text, "sql");
            return;
        }
        if (e.text == "_") {
            error(e.pos, "`_` is a pattern, not a value");
            return;
        }
        auto all = known_names();
        for (const char* w: {"return", "let", "while", "match", "break", "continue", "transaction"}) all.emplace_back(w);
        const auto near = nearest(e.text, all);
        error(e.pos, std::format("there is no `{}` here", e.text), near.empty() ? std::string() : std::format("is `{}` meant?", near));
    }

    void refer(Pos at, std::string module, std::string name, std::string kind, int args = -1)
    {
        m_.references.push_back({at, std::move(module), std::move(name), std::move(kind), args});
    }
    void type(const Type& t)
    {
        if (t.elem) return type(*t.elem);
        if (t.name.empty() || std::ranges::find(Types, t.name) != std::end(Types)) return;
        if (schema_index(t.name) >= 0) return refer(t.pos, {}, t.name, "schema");
        if (const size_t dot = t.name.find('.'); dot != std::string::npos) {
            const int u = index_of(m_.uses, t.name.substr(0, dot), [](const Use& u) -> std::string_view { return u.as; });
            if (u < 0) error(t.pos, std::format("there is no module `{}` here", t.name.substr(0, dot)), std::format("write `use {};`", t.name.substr(0, dot)));
            else refer(t.pos, m_.uses[size_t(u)].name, t.name.substr(dot + 1), "schema");
            return;
        }
        static constexpr std::pair<std::string_view, std::string_view> other[] = {
            {"integer", "int"}, {"string", "text"}, {"str", "text"}, {"varchar", "text"}, {"boolean", "bool"}, {"number", "numeric"}, {"decimal", "numeric"},
            {"double", "float"}, {"real", "float"}, {"json", "any"}, {"jsonb", "any"}, {"object", "any"}, {"bytea", "bytes"}, {"int8", "bigint"},
            {"int4", "int"}, {"fact", "text"}, {"datetime", "timestamptz"}, {"rows", "[any]"}, {"list", "[any]"}, {"array", "[any]"}, {"table", "relation"}};
        for (const auto& [n, is]: other) {
            if (t.name == n) {
                error(t.pos, std::format("there is no type `{}`", t.name), std::format("write `{}`", is));
                return;
            }
        }
        std::vector<std::string> all(std::begin(Types), std::end(Types));
        for (const auto& s: m_.schemas) all.push_back(s.name);
        const auto near = nearest(t.name, all);
        error(t.pos, std::format("there is no type `{}`", t.name), near.empty() ? "a schema of the module, or bool int bigint float numeric text bytes uuid date time timestamp timestamptz interval relation any"
                                                                              : std::format("is `{}` meant?", near));
    }

    // ---- Expressions

    void arguments(const Expr& e, size_t want, std::string_view what)
    {
        if (e.args.size() != want) error(e.pos, std::format("{} takes {} argument{}, {} given", what, want, want == 1 ? "" : "s", e.args.size()));
    }
    // Whether the last argument is a query without braces, with a comma after its FROM.
    static bool comma_taken(const Expr& e)
    {
        if (e.args.empty() || !e.args.back() || e.args.back()->k != EK::sql || e.args.back()->b) return false;
        int depth = 0;
        bool from = false;
        for (const auto& part: e.args.back()->sql[0].parts) {
            for (size_t i = 0; i < part.size(); i++) {
                if (part[i] == '(') depth++;
                else if (part[i] == ')') depth--;
                else if (depth) continue;
                else if (part[i] == ',' && from) return true;
                else if (part.size() - i > 4 && std::isspace(uint8_t(part[i])) && lower(part.substr(i + 1, 4)) == "from") from = true;
            }
        }
        return false;
    }
    static std::string lower(std::string s)
    {
        for (char& c: s) c = char(std::tolower(uint8_t(c)));
        return s;
    }
    static std::string signature(const Fn& f)
    {
        std::string r = f.name + "(";
        for (size_t i = 0; i < f.params.size(); i++) r += (i ? ", " : "") + f.params[i].name + (f.params[i].type.given() ? ": " + type_text(f.params[i].type) : "");
        return r + ")";
    }
    void function_call(const Expr& e, const Fn& f)
    {
        refer(e.pos, {}, f.actor >= 0 ? m_.actors[size_t(f.actor)].name + "." + f.name : f.name, f.kind == FnKind::task ? "task" : "fn", int(e.args.size()));
        if (e.args.size() != f.params.size()) {
            error(e.pos, std::format("`{}` takes {} argument{}, {} given", f.name, f.params.size(), f.params.size() == 1 ? "" : "s", e.args.size()),
                  e.args.size() < f.params.size() && comma_taken(e) ? std::string(CommaHint) : signature(f));
        }
        if (f.kind == FnKind::task) {
            if (fr_->kind != FnKind::task && fr_->kind != FnKind::action && fr_->kind != FnKind::test) {
                error(e.pos, std::format("`{}` is a task: a function runs in a transaction and cannot call it", f.name), "make this a `task`, or call it from an action");
            }
            else if (fr_->transaction) error(e.pos, "a task cannot be called inside `transaction { .. }`");
            m_.tasks = true;
        }
    }
    void builtin_call(const Expr& e, const Builtin& b)
    {
        const int n = int(e.args.size());
        if (n < b.least || (b.most >= 0 && n > b.most)) {
            error(e.pos, std::format("`{}` takes {} argument{}, {} given", b.name, b.least == b.most ? std::to_string(b.least) : b.most < 0 ? std::format("{} or more", b.least) : std::format("{} to {}", b.least, b.most),
                                     b.most == 1 ? "" : "s", n));
        }
        // A table or a query of a text that stands here.
        const bool given = n && e.args[0]->k == EK::str && e.args[0]->args.empty() && !e.args[0]->parts.empty();
        if (given && b.is == BI::table) {
            std::string q;
            for (char c: e.args[0]->parts[0]) q += c == '.' ? std::string("\".\"") : c == '"' ? std::string("\"\"") : std::string(1, c);
            m_.texts.emplace_back(e.pos, "select 1 from \"" + q + "\"");
        }
        if (given && b.is == BI::sql_text) m_.texts.emplace_back(e.pos, e.args[0]->parts[0]);
        switch (b.is) {
            case BI::random: if (in_step()) error(e.pos, "`random()` is not known in a step: a replay would go another way", "use `next_id()`, or an action"); break;
            case BI::reject: case BI::next_id:
                if (!in_step()) error(e.pos, std::format("`{}` belongs to an actor's handler", b.name), b.is == BI::reject ? "elsewhere `fail(\"kind\", \"message\")`" : "");
                break;
            case BI::reply: if (!in_step()) error(e.pos, "`reply` belongs to an actor's handler"); break;
            case BI::pass: if (fr_->kind != FnKind::test) error(e.pos, "`pass` moves the clock of a test"); break;
            case BI::stream: if (fr_->kind != FnKind::test) error(e.pos, "`stream` makes what a stub gives, in a test", "elsewhere a stream is what a service's method gives"); break;
            default: break;
        }
    }

    void expr(ExprP& p)
    {
        if (p) expr(*p);
    }
    void expr(Expr& e)
    {
        switch (e.k) {
            case EK::null_: case EK::bool_: case EK::int_: case EK::num: return;
            case EK::name: return name(e, false);
            case EK::field:
                if (e.a->k == EK::name && !find(e.a->text) && top(*e.a) && e.a->is == NameKind::module) {   // another module's constant
                    return refer(e.pos, m_.uses[size_t(e.a->index)].name, e.text, "const");
                }
                if (e.a->k == EK::name && e.a->text == "action" && !find("action") && fr_->kind == FnKind::action && e.text == "id") {
                    e.a->is = NameKind::self;
                    return;
                }
                return expr(e.a);
            case EK::call:
                for (auto& a: e.args) expr(a);
                if (e.a->k != EK::name) return expr(e.a);
                name(*e.a, true);
                switch (e.a->is) {
                    case NameKind::fn: return function_call(e, *m_.fns[size_t(e.a->index)]);
                    case NameKind::builtin: return builtin_call(e, Builtins[e.a->index]);
                    case NameKind::rules:
                        refer(e.pos, {}, e.a->text, "rules", int(e.args.size()));
                        return arguments(e, m_.rules[size_t(e.a->index)].params.size(), std::format("`{}`", e.a->text));
                    case NameKind::actor: return error(e.pos, std::format("`{}` is an actor", e.a->text), std::format("write `{}.new(..)`", e.a->text));
                    case NameKind::schema: return error(e.pos, std::format("`{}` is a schema", e.a->text), std::format("write `x as {}`", e.a->text));
                    case NameKind::constant: case NameKind::module: case NameKind::service: case NameKind::self:
                        return error(e.pos, std::format("`{}` is no function", e.a->text));
                    default: return;
                }
            case EK::method: return method(e, false);
            case EK::index: case EK::slice: case EK::bin: case EK::and_: case EK::or_:
                expr(e.a);
                expr(e.c);
                return expr(e.d);
            case EK::neg: case EK::not_: case EK::is_null: return expr(e.a);
            case EK::as_:
                type(e.type);
                return expr(e.a);
            case EK::str:
                for (auto& a: e.args) expr(a);
                return;
            case EK::doc: case EK::array:
                for (auto& i: e.items) expr(i.value);
                return;
            case EK::comp: {
                expr(e.c);
                for (auto& x: e.args) expr(x);   // `lo..hi`
                Scope s(*this);
                for (auto& v: e.vars) declare(*v);
                expr(e.d);
                return expr(e.a);
            }
            case EK::fn: return function(*e.fn, fr_);
            case EK::sql: return sql(e, false);
            case EK::sql_block:
                for (auto& p: e.sql) piece(p);
                for (const auto& p: e.sql) {
                    if (p.query) error(p.begin, "a query among several statements: its rows go nowhere", "give it a `sql` of its own and a variable");
                }
                return;
            case EK::ask: case EK::call_actor: {
                if (e.a->k != EK::method) {
                    error(e.pos, e.k == EK::ask ? "`ask` is followed by a function of an actor" : "`call` is followed by an event of an actor",
                          e.k == EK::ask ? "write `ask actor.f(..)`" : "write `call actor.event(..)`; a function is called by its name alone");
                    return expr(e.a);
                }
                method(*e.a, true);
                if (e.k == EK::call_actor) m_.tasks = true;
                if (in_step()) error(e.pos, e.k == EK::ask ? "`ask` waits for another actor and is not known in a step" : "`call` waits for another actor and is not known in a step", "send a message; the answer comes as an event");
                else if (e.k == EK::call_actor && ((!outside() && fr_->kind != FnKind::test) || fr_->transaction)) {
                    error(e.pos, "`call` waits for a step that comes after this transaction's end", fr_->transaction ? "take it out of `transaction { .. }`" : "make this a `task`, or `send` the message");
                }
                return;
            }
        }
    }
    // `s.f(..).g(..)`, s a service: `g` may be of an object that `f` gives.
    void chained(Expr& e)
    {
        std::vector<std::string> by;
        const Expr* x = &*e.a;
        for (; x->k == EK::method; x = &*x->a) by.push_back(x->text);
        if (by.empty() || x->k != EK::name || x->is != NameKind::service) return;
        std::ranges::reverse(by);
        refer(e.pos, m_.uses[size_t(x->index)].name, e.text, "service", int(e.args.size()));
        auto& r = m_.references.back();
        r.argument = e.args.empty() ? nullptr : e.args[0].get();
        r.by = std::move(by);
        of_service_ = &e;
    }
    const Expr* of_service_{};        // the call whose reference is the last
    // a.f(args); `message`: after send, ask, call.
    void method(Expr& e, bool message)
    {
        for (auto& a: e.args) expr(a);
        if (e.a->k == EK::name && !find(e.a->text) && top(*e.a)) {
            switch (e.a->is) {
                case NameKind::module:
                    refer(e.pos, m_.uses[size_t(e.a->index)].name, e.text, "fn", int(e.args.size()));
                    return;
                case NameKind::service:
                    refer(e.pos, m_.uses[size_t(e.a->index)].name, e.text, "service", int(e.args.size()));
                    m_.references.back().argument = e.args.empty() ? nullptr : e.args[0].get();
                    of_service_ = &e;
                    m_.tasks = true;
                    if (!outside() && fr_->kind != FnKind::test) {
                        error(e.pos, "a service cannot be called in a transaction", in_step() ? "order an action: `do name(..);`" : "make this a `task`, or order an action");
                    }
                    else if (fr_->transaction) error(e.pos, "a service cannot be called inside `transaction { .. }`");
                    return;
                case NameKind::actor: {
                    const Actor& a = m_.actors[size_t(e.a->index)];
                    if (e.text == "upgraded" && !message) {
                        arguments(e, 1, "`upgraded`");
                        if (fr_->kind != FnKind::test) error(e.pos, "`upgraded` belongs to a test: it makes an actor that had an older version", "elsewhere CREATE OR REPLACE MODULE gives the new version to the actors that there are");
                        else if (std::ranges::none_of(a.handlers, [](const auto& h) { return h->event == "upgrade"; })) error(e.pos, std::format("the actor `{}` has no `on upgrade`", a.name), "without one, all that it had comes over as it is");
                        return;
                    }
                    if (e.text == "new" && in_step()) error(e.pos, "a step does not make actors yet", "an action can: `do name(..);`, and it sends what it made to `self`");
                    else if (e.text != "new" || message) error(e.pos, std::format("`{}` is the kind of an actor, not one of them", a.name), std::format("`let x = {}.new(..);` makes one", a.name));
                    return;
                }
                case NameKind::self:
                    if (!message) error(e.pos, "`self` is an actor, and gets messages", in_step() ? std::format("a function of the actor is called by its name: `{}(..)`", e.text) : std::format("`send self.{}(..);`, or `ask self.{}(..)`", e.text, e.text));
                    return;
                default: break;
            }
            return name(*e.a, false);
        }
        expr(e.a);
        if (e.text == "push") {
            arguments(e, 1, "`push`");
            if (e.a->k != EK::name || e.a->is != NameKind::var) error(e.pos, "`push` puts a longer array into a variable", "write `list.push(x);`");
            else e.a->var->assigned = true;
        }
        else if (!message) chained(e);
    }

    // ---- SQL

    void sql(Expr& e, bool statement)
    {
        SqlPiece& p = e.sql[0];
        piece(p);
        if (statement && p.query) error(e.pos, "a query by itself: its rows go nowhere", "write `let x = value(sql ..);`, `for r in sql .. { }`, or give it to a function");
    }
    // Whether a table to write to or to make stands after this text: `insert into`, `update`,
    // `delete from`, `create table [if not exists]`, `create index .. on`.
    static bool before_target(std::string_view s)
    {
        auto word = [&] {
            while (!s.empty() && std::isspace(uint8_t(s.back()))) s.remove_suffix(1);
            size_t b = s.size();
            while (b && (std::isalnum(uint8_t(s[b - 1])) || s[b - 1] == '_')) b--;
            std::string w(s.substr(b));
            for (char& c: w) c = char(std::tolower(uint8_t(c)));
            s.remove_suffix(s.size() - b);
            return w;
        };
        std::string w = word();
        if (w == "only") w = word();
        if (w == "exists") {   // of a table made or dropped, not of a condition
            w = word();
            return w == "if" || (w == "not" && word() == "if");
        }
        return w == "into" || w == "update" || w == "table" || w == "on" || (w == "from" && word() == "delete");
    }
    void piece(SqlPiece& p)
    {
        for (auto& c: p.captures) expr(c.expr);
        // Where the parser takes no parameter, the capture is a relation.
        for (;;) {
            const SqlText t = sql_text_of(p);
            auto r = parse_sql(t.text);
            if (r) {
                if (r->size() != 1 || !(*r)[0]) {
                    error(p.begin, "one statement of SQL expected");
                    return;
                }
                kind(p, *(*r)[0]);
                if (in_step()) {
                    for (const auto& [schema, name]: called_names(t.text)) {
                        if (auto no = allowed_in_step(name); !no) error(p.begin, sql_message(no.error()), sql_hint(no.error()));
                    }
                }
                for (auto& c: p.captures) c.target = c.relation && !p.query && before_target(p.parts[c.part]);
                m_.statements.push_back(&p);
                return;
            }
            const Error err = std::move(r.error());
            const int at = sql_position(err);
            const int c = at ? t.capture_at(size_t(at) - 1) : -1;
            if (c >= 0 && !p.captures[size_t(c)].relation) {
                p.captures[size_t(c)].relation = true;
                continue;
            }
            std::string hint;
            if (c >= 0) hint = "a name is not taken from a variable here: `table(name)` stands for a table, `sql_text(..)` runs a text";
            else if (at && p.end < text_.size() && text_[p.end] == ')') {
                size_t i = size_t(at) - 1;
                while (i && std::isspace(uint8_t(t.text[i - 1]))) i--;
                if (i && t.text[i - 1] == ',') hint = CommaHint;
            }
            error(at ? t.place(size_t(at) - 1) : p.begin, "SQL: " + sql_message(err), hint);
            return;
        }
    }
    void kind(SqlPiece& p, const sql::Stmt& s)
    {
        switch (s.kind) {
            case sql::SK::select: case sql::SK::show: case sql::SK::explain: p.query = !writes_in_with(s); break;
            case sql::SK::begin: case sql::SK::commit: case sql::SK::rollback: case sql::SK::savepoint: case sql::SK::rollback_to: case sql::SK::release:
                error(p.begin, "a function runs in the transaction of its caller", "`try { .. }` undoes what was done in it; a `task` has `transaction { .. }`");
                break;
            case sql::SK::prepare: case sql::SK::execute: case sql::SK::deallocate: case sql::SK::declare_cursor: case sql::SK::fetch: case sql::SK::close_cursor:
                error(p.begin, "a module has no prepared statements and no cursors of SQL", "a query is a value: `let q = sql select ..;`, `for r in q { .. }`");
                break;
            case sql::SK::copy: case sql::SK::create_database: case sql::SK::drop_database: case sql::SK::alter_database: case sql::SK::checkpoint: case sql::SK::discard:
            case sql::SK::listen: case sql::SK::unlisten:
                error(p.begin, "this statement is a client's, not a function's");
                break;
            case sql::SK::insert: case sql::SK::update: case sql::SK::delete_: case sql::SK::merge: break;
            default:
                if (in_step()) error(p.begin, "a step changes the actor's states and timers and defines nothing", "an action, `do name(..);`, works with the database");
                break;
        }
    }

    // ---- Rules

    void rules(Rules& r, const Actor* a)
    {
        Fn frame;
        frame.kind = FnKind::fn;
        frame.pos = r.pos;
        for (const auto& p: r.params) {
            type(p.type);
            auto v = std::make_unique<Var>();
            v->name = p.name;
            v->pos = p.pos;
            r.vars.push_back(std::move(v));
        }
        begin(frame, nullptr);
        for (auto& v: r.vars) declare(*v);
        for (auto& c: r.text.captures) expr(c.expr);
        end();
        r.slots = frame.slots;
        const size_t before = m_.rule_tables.size();
        check_rules(r, m_, a, errors_, library_, used_);
        for (size_t i = before; i < m_.rule_tables.size(); i++) {
            const auto& t = m_.rule_tables[i];
            m_.texts.emplace_back(t.at, "select 1 from (datalog $rules$" + t.program + "$rules$) x");
        }
    }

    // ---- Statements

    void block(Stmts& b)
    {
        Scope s(*this);
        for (auto& x: b) statement(*x);
    }
    void statement(Stmt& s)
    {
        switch (s.k) {
            case SK_::let:
                expr(s.e);
                return declare(*s.vars[0]);
            case SK_::assign: {
                expr(s.e);
                Expr& t = s.target->k == EK::field ? *s.target->a : *s.target;
                if (Var* v = find(t.text)) {
                    t.is = NameKind::var;
                    t.var = v;
                    v->assigned = true;
                    return;
                }
                if (top(t)) return error(t.pos, std::format("`{}` is {} and does not change", t.text, t.is == NameKind::constant ? "a constant" : "no variable"));
                const auto near = nearest(t.text, known_names());
                return error(t.pos, std::format("there is no variable `{}` here", t.text), near.empty() ? std::format("`let {} = ..;` makes one", t.text) : std::format("is `{}` meant? `let {} = ..;` makes a new one", near, t.text));
            }
            case SK_::expr: {
                Expr& e = *s.e;
                if (e.k == EK::sql) return sql(e, true);
                const size_t before = errors_.size();
                expr(e);
                if (errors_.size() == before && e.k != EK::call && e.k != EK::method && e.k != EK::sql_block && e.k != EK::ask && e.k != EK::call_actor) {
                    error(e.pos, "this value goes nowhere", e.k == EK::bin && e.op == BinOp::eq ? "`=` changes a variable, `==` compares" : "");
                }
                if (e.k == EK::method && of_service_ == &e) m_.references.back().alone = true;
                if (e.k == EK::call && e.a->is == NameKind::builtin && Builtins[e.a->index].is == BI::fail) {
                    // `fail` does not come back: nothing more to say
                }
                return;
            }
            case SK_::if_:
                expr(s.e);
                block(s.body);
                return block(s.else_);
            case SK_::while_:
                expr(s.e);
                fr_->loops++;
                block(s.body);
                fr_->loops--;
                return;
            case SK_::for_: {
                expr(s.e);
                expr(s.to);
                Scope sc(*this);
                for (auto& v: s.vars) declare(*v);
                fr_->loops++;
                block(s.body);
                fr_->loops--;
                return;
            }
            case SK_::match:
                expr(s.e);
                for (size_t i = 0; i < s.arms.size(); i++) {
                    auto& a = s.arms[i];
                    Scope sc(*this);
                    pattern(*a.pat);
                    expr(a.guard);
                    block(a.body);
                    if (!a.guard && (a.pat->k == PK::bind || a.pat->k == PK::any) && i + 1 < s.arms.size()) {
                        error(s.arms[i + 1].pat->pos, "nothing comes to this pattern: the one before takes everything", a.pat->k == PK::bind ? std::format("a text is written \"{}\"", a.pat->var->name) : "");
                    }
                }
                return;
            case SK_::return_: return expr(s.e);
            case SK_::break_: case SK_::continue_:
                if (!fr_->loops) error(s.pos, std::format("`{}` stands outside a loop", s.k == SK_::break_ ? "break" : "continue"));
                return;
            case SK_::try_: {
                block(s.body);
                Scope sc(*this);
                for (auto& v: s.vars) declare(*v);
                return block(s.else_);
            }
            case SK_::transaction: {
                if (!outside() && fr_->kind != FnKind::test) error(s.pos, "a function runs in the transaction of its caller", "`transaction { .. }` belongs in a `task` or an action");
                else if (fr_->transaction) error(s.pos, "a transaction in a transaction");
                m_.tasks = true;
                const bool was = std::exchange(fr_->transaction, true);
                block(s.body);
                fr_->transaction = was;
                return;
            }
            case SK_::send:
                if (s.e->k == EK::method) method(*s.e, true);
                return;
            case SK_::do_: case SK_::cancel: {
                for (auto& a: s.args) expr(a);
                if (!in_step()) return error(s.pos, std::format("`{}` belongs in an actor's handler", s.k == SK_::do_ ? "do" : "cancel"));
                for (int i: actor_->fns) {
                    const Fn& f = *m_.fns[size_t(i)];
                    if (f.kind != FnKind::action || f.name != s.name) continue;
                    s.index = i;
                    refer(s.pos, {}, actor_->name + "." + f.name, "action", int(s.args.size()));
                    if (s.args.size() != f.params.size()) error(s.pos, std::format("`{}` takes {} arguments, {} given", f.name, f.params.size(), s.args.size()), signature(f));
                    return;
                }
                return error(s.pos, std::format("the actor has no action `{}`", s.name));
            }
            case SK_::stub: {
                if (fr_->kind != FnKind::test) error(s.pos, "`stub` takes a service's place in a test");
                s.index = index_of(m_.uses, s.name, [](const Use& u) -> std::string_view { return u.as; });
                if (s.index < 0 || !m_.uses[size_t(s.index)].service) error(s.pos, std::format("the module uses no service `{}`", s.name));
                for (auto& f: s.fns) function(*f, fr_);
                return;
            }
            case SK_::block: return block(s.body);
        }
    }
    void pattern(Pattern& p)
    {
        if (p.var) declare(*p.var);
        for (auto& [n, f]: p.fields) pattern(*f);
    }

    void function(Fn& f, Frame* up)
    {
        const Actor* was = actor_;
        if (f.actor >= 0) actor_ = &m_.actors[size_t(f.actor)];
        for (auto& p: f.params) {
            // What rules hand out as a fact its body has as a text.
            if (f.kind == FnKind::action && p.type.name == "fact" && schema_index(p.type.name) < 0) {
                if (p.type.opt) error(p.type.pos, "a fact is never null");
                p.type.name = "text";
                p.type.fact = true;
            }
            type(p.type);
        }
        type(f.ret);
        begin(f, up);
        block(f.body);
        end();
        actor_ = was;
    }

    // ---- Actors (8)

    void actor(Actor& a)
    {
        actor_ = &a;
        std::set<std::string, std::less<>> seen;
        auto once = [&](const std::string& n, Pos at) {
            if (!n.empty() && !seen.insert(n).second) error(at, std::format("the actor has `{}` already", n));
        };
        for (const auto& r: a.rels) {
            if (r.denies) continue;       // it is as the state before it
            once(r.name, r.pos);
            for (const auto& c: r.cols) type(c.type);
            if (r.name == "new" || r.name == "upgrade") error(r.pos, std::format("`{}` is a name of the language's own", r.name), std::format("`on {}(..) {{ .. }}` is there without an event", r.name));
            if (r.kind == Rel::timer && (r.cols.empty() || r.cols[0].type.name != "timestamptz")) {
                error(r.pos, "a timer's first column is its time", std::format("write `timer {}(at: timestamptz, ..);`", r.name));
            }
            if (r.pub && !a.pub) error(r.pos, std::format("`{}` is `pub` and the actor is not: this opens nothing", r.name), std::format("write `pub actor {}`", a.name));
        }
        for (int i: a.fns) {
            const Fn& f = *m_.fns[size_t(i)];
            once(f.name, f.pos);
            if (f.pub && !a.pub) error(f.pos, std::format("`{}` is `pub` and the actor is not: this opens nothing", f.name), std::format("write `pub actor {}`", a.name));
        }
        for (const auto& r: a.rels) {
            if (r.denies && !seen.insert(r.name).second) {
                error(r.pos, std::format("`{}` is an open state, whose rows that are known not to be so are the table `{}`, and the actor has a `{}` of its own", r.name.substr(4), r.name, r.name), "call one of them otherwise");
            }
        }
        std::set<std::string, std::less<>> on;
        for (auto& h: a.handlers) {
            if (!on.insert(h->event + "." + h->outcome).second) error(h->pos, std::format("a second handler of `{}{}{}`", h->event, h->outcome.empty() ? "" : ".", h->outcome));
            handler(a, *h);
            function(*h, nullptr);
        }
        for (auto& r: a.rules) rules(r, &a);
        actor_ = nullptr;
    }
    void handler(const Actor& a, const Fn& h)
    {
        auto takes = [&](size_t n, std::string what) {
            if (h.params.size() != n) error(h.pos, std::format("the handler takes {} argument{}, {} given", n, n == 1 ? "" : "s", h.params.size()), std::move(what));
        };
        auto names = [](const std::vector<Param>& ps, std::string_view more = {}) {
            std::string r;
            for (const auto& p: ps) r += (r.empty() ? "" : ", ") + p.name;
            if (!more.empty()) r += (r.empty() ? "" : ", ") + std::string(more);
            return r;
        };
        if (!h.outcome.empty()) {
            if (h.outcome != "failed" && h.outcome != "unknown") return error(h.pos, "an action ends as `failed` or `unknown`; what it found it sends itself");
            for (int i: a.fns) {
                const Fn& f = *m_.fns[size_t(i)];
                if (f.kind != FnKind::action || f.name != h.event) continue;
                if (h.outcome == "unknown" && !f.once) error(h.pos, std::format("`{}` is no `once`: it has no `unknown`", f.name), std::format("write `on {}.failed({})`", f.name, names(f.params, "why")));
                else takes(f.params.size() + (h.outcome == "failed"), std::format("on {}.{}({})", f.name, h.outcome, names(f.params, h.outcome == "failed" ? "why" : "")));
                return;
            }
            return error(h.pos, std::format("the actor has no action `{}`", h.event));
        }
        if (h.event == "new") return;
        if (h.event == "upgrade") {
            if (h.params.empty()) error(h.pos, "`on upgrade` names the former states that this version has no place for", "write `on upgrade(balance) { .. }`: each is a list of documents, the rows that it had");
            for (const auto& p: h.params) {
                if (p.type.given()) error(p.pos, std::format("`{}` is a former state: a list of documents, whose type is of no use here", p.name), std::format("write `on upgrade({})`", names(h.params)));
            }
            return;
        }
        for (const auto& r: a.rels) {
            if (r.name != h.event) continue;
            if (r.kind == Rel::state) return error(h.pos, std::format("`{}` is a state: a handler is of an event or a timer", r.name));
            return takes(r.cols.size(), std::format("on {}({})", r.name, names(r.cols)));
        }
        error(h.pos, std::format("the actor has no event and no timer `{}`", h.event));
    }

    // What is `pub` names nothing that is closed (7).
    void open_type(const Type& t, std::string_view of)
    {
        if (t.elem) return open_type(*t.elem, of);
        const int i = schema_index(t.name);
        if (i >= 0 && !m_.schemas[size_t(i)].pub) {
            error(t.pos, std::format("`{}` is `pub` and names the closed schema `{}`", of, t.name), std::format("write `pub schema {}`", t.name));
        }
    }
    void signatures()
    {
        for (const auto& f: m_.fns) {
            if (!f->pub) continue;
            for (const auto& p: f->params) open_type(p.type, f->name);
            open_type(f->ret, f->name);
        }
        for (const auto& s: m_.schemas) {
            if (!s.pub) continue;
            for (const auto& f: s.fields) open_type(f.type, s.name);
        }
        for (const auto& a: m_.actors) {
            for (const auto& r: a.rels) {
                if (!r.pub) continue;
                for (const auto& c: r.cols) open_type(c.type, r.name);
            }
        }
    }
};

}

std::span<const Builtin> builtins() noexcept { return Builtins; }

Pos SqlText::place(size_t at) const noexcept
{
    const Run* r = &runs[0];
    for (const auto& x: runs) {
        if (x.at <= at) r = &x;
    }
    return r->capture ? r->from : Pos(r->from + (at - r->at));
}

int SqlText::capture_at(size_t at) const noexcept
{
    int n = 0;
    for (const auto& x: runs) {
        if (!x.capture) continue;
        if (x.at == at) return n;
        n++;
    }
    return -1;
}

SqlText sql_text_of(const SqlPiece& p)
{
    SqlText r;
    for (size_t i = 0; i < p.parts.size(); i++) {
        r.runs.push_back({uint32_t(r.text.size()), p.starts[i], false});
        r.text += p.parts[i];
        if (i < p.captures.size()) {
            r.runs.push_back({uint32_t(r.text.size()), p.captures[i].at, true});
            r.text += p.captures[i].relation ? std::string(RelationName) : std::format("${}", i + 1);
        }
    }
    return r;
}

void check_module(Module& m, std::string_view text, std::vector<Diag>& errors, const DatalogLibrary* library)
{
    Checker(m, text, errors, library).run();
}

}
