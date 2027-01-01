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

// Reeve's compiler: a checked module to instructions (program.hpp).

#include "program.hpp"

#include <algorithm>
#include <atomic>
#include <deque>
#include <format>
#include <map>

namespace memoria::sql::reeve {

namespace {

class Compiler {
public:
    explicit Compiler(Program& p): p_(p), m_(*p.module) {}

    void run()
    {
        p_.codes.resize(m_.fns.size());
        for (size_t i = 0; i < m_.fns.size(); i++) function(int(i), *m_.fns[i], (m_.fns[i]->actor >= 0 ? m_.actors[size_t(m_.fns[i]->actor)].name + "." : std::string()) + m_.fns[i]->name);
        for (const auto& c: m_.consts) {
            const int n = add();
            p_.const_codes.push_back(n);
            begin(n, *c, c->name);
            expr(*c->value);
            emit(Op::ret, c->value->pos);
            end();
        }
        for (const auto& t: m_.tests) {
            const int n = add();
            p_.test_codes.push_back(n);
            function(n, *t, std::format("test \"{}\"", t->name));
        }
        const LibraryTexts none;
        const DatalogLibrary library = library_of(m_.library ? *m_.library : none);
        for (const auto& r: m_.rules) {
            p_.rules_codes.push_back(captures(r));
            p_.rules.push_back(*read_rules(r, &library));   // read at the check
        }
        for (const auto& a: m_.actors) {
            auto& hs = p_.handler_codes.emplace_back();
            for (const auto& h: a.handlers) {
                hs.push_back(add());
                function(hs.back(), *h, std::format("{}.on {}{}{}", a.name, h->event, h->outcome.empty() ? "" : ".", h->outcome));
            }
            auto& rs = p_.actor_rules_codes.emplace_back();
            for (const auto& r: a.rules) rs.push_back(captures(r));
        }
    }

private:
    Program& p_;
    const Module& m_;
    struct Loop {
        std::vector<size_t> breaks, continues;
        int tries, depth;      // of the loop's outside
    };
    struct Ctx {
        int no;
        const Fn* fn;
        std::vector<Loop> loops;
        int tries{};           // `try`s open here
        int depth{};           // iterators open here, on the stack
        bool task{};           // its statements are transactions
        bool transaction{};
    };
    std::deque<Ctx> ctx_;   // a frame stays where it is while another is made
    std::map<std::string, int, std::less<>> strings_;

    Code& code() { return p_.codes[size_t(ctx_.back().no)]; }
    int add()
    {
        p_.codes.emplace_back();
        return int(p_.codes.size() - 1);
    }
    void begin(int no, const Fn& f, std::string name)
    {
        ctx_.push_back({no, &f, {}, 0, 0, f.kind == FnKind::task || f.kind == FnKind::action, false});
        auto& c = code();
        c.fn = &f;
        c.name = std::move(name);
        c.params = int(f.params.size());
        c.slots = f.slots;
        for (const auto& v: f.vars) {
            c.boxed_param.push_back(v->boxed);
            c.seen.push_back({v.get()});
        }
        for (const auto& a: f.params) {
            const auto& t = a.type;
            c.quick.push_back(!t.given() || t.name == "any" ? VT::null : t.elem ? VT::bound : t.name == "text" ? VT::text : t.name == "bool" ? VT::boolean
                              : t.name == "int" ? VT::integer : t.name == "float" ? VT::real : t.name == "relation" ? VT::relation : VT::bound);
        }
    }
    void end() { ctx_.pop_back(); }

    size_t emit(Op op, Pos at, int a = 0, int b = 0)
    {
        code().code.push_back({op, a, b, at});
        return code().code.size() - 1;
    }
    int here() { return int(code().code.size()); }
    void to_here(size_t at) { code().code[at].a = here(); }
    int string(std::string_view s)
    {
        auto it = strings_.find(s);
        if (it == strings_.end()) {
            it = strings_.emplace(std::string(s), int(p_.strings.size())).first;
            p_.strings.emplace_back(s);
        }
        return it->second;
    }
    int constant(Val v)
    {
        p_.consts.push_back(std::move(v));
        return int(p_.consts.size() - 1);
    }

    // Gives the captures of a set of rules.
    int captures(const Rules& r)
    {
        const int n = add();
        static const Fn none{};
        begin(n, none, r.name);
        code().params = int(r.params.size());
        code().slots = r.slots;
        code().boxed_param.assign(r.params.size(), false);
        Make k;
        for (const auto& c: r.text.captures) {
            expr(*c.expr);
            k.one.push_back(1);
        }
        p_.makes.push_back(std::move(k));
        emit(Op::array, r.pos, int(p_.makes.size() - 1));
        emit(Op::ret, r.pos);
        end();
        return n;
    }

    void function(int no, const Fn& f, std::string name)
    {
        begin(no, f, std::move(name));
        block(f.body);
        emit(Op::null_, f.pos);
        emit(Op::ret, f.pos);
        end();
    }

    // ---- Variables

    int cell_of(const Var& v)
    {
        const auto& o = ctx_.back().fn->outer;
        return int(std::ranges::find(o, &v) - o.begin());
    }
    void load(const Var& v, Pos at)
    {
        if (v.fn != ctx_.back().fn && v.boxed) emit(Op::load_cell, at, cell_of(v));
        else emit(v.boxed ? Op::load_box : Op::load, at, v.slot);
    }
    void store(const Var& v, Pos at)
    {
        if (v.fn != ctx_.back().fn && v.boxed) emit(Op::store_cell, at, cell_of(v));
        else emit(v.boxed ? Op::store_box : Op::store, at, v.slot);
    }
    void define(const Var& v, Pos at)
    {
        emit(v.boxed ? Op::new_box : Op::store, at, v.slot);
        code().seen.push_back({&v, here()});
    }
    void define(const Pattern& p)
    {
        if (p.var) code().seen.push_back({p.var.get(), here()});
        for (const auto& f: p.fields) define(*f.second);
    }
    // The variables made since `first` end here.
    size_t scope() { return code().seen.size(); }
    void end_scope(size_t first)
    {
        for (auto& c = code(); first < c.seen.size(); first++) c.seen[first].to = std::min(c.seen[first].to, here());
    }

    // ---- Expressions

    void args(const std::vector<ExprP>& as)
    {
        for (const auto& a: as) expr(*a);
    }
    void expr(const Expr& e)
    {
        switch (e.k) {
            case EK::null_: emit(Op::null_, e.pos); return;
            case EK::bool_: emit(Op::constant, e.pos, constant(Val::of(e.b))); return;
            case EK::int_: emit(Op::constant, e.pos, constant(Val::of_literal(e.i))); return;
            case EK::num: {
                TextPool pool;
                auto v = parse_value(e.text, SqlType{TypeId::numeric}, pool);
                emit(Op::constant, e.pos, constant(v ? scalar(*v, SqlType{TypeId::numeric}) : Val()));
                return;
            }
            case EK::str:
                if (e.args.empty()) {
                    emit(Op::constant, e.pos, constant(Val::of_text(e.parts[0])));
                    return;
                }
                args(e.args);
                p_.texts.push_back(e.parts);
                emit(Op::text, e.pos, int(p_.texts.size() - 1), int(e.args.size()));
                return;
            case EK::name:
                switch (e.is) {
                    case NameKind::var: return load(*e.var, e.pos);
                    case NameKind::fn: emit(Op::closure, e.pos, e.index); return;
                    case NameKind::constant: emit(Op::module_const, e.pos, e.index); return;
                    default: emit(Op::self, e.pos); return;
                }
            case EK::field:
                if (e.a->k == EK::name && e.a->is == NameKind::module) {
                    emit(Op::foreign_const, e.pos, string(m_.uses[size_t(e.a->index)].name), string(e.text));
                    return;
                }
                if (e.a->k == EK::name && e.a->is == NameKind::self) {   // action.id
                    emit(Op::action_id, e.pos);
                    return;
                }
                expr(*e.a);
                emit(Op::field, e.pos, string(e.text), e.b);
                return;
            case EK::index:
                expr(*e.a);
                expr(*e.c);
                emit(Op::index, e.pos);
                return;
            case EK::slice:
                expr(*e.a);
                if (e.c) expr(*e.c);
                if (e.d) expr(*e.d);
                emit(Op::slice, e.pos, 0, (e.c ? 1 : 0) | (e.d ? 2 : 0));
                return;
            case EK::call:
                if (e.a->k == EK::name && e.a->is != NameKind::var) {
                    args(e.args);
                    const int n = int(e.args.size());
                    switch (e.a->is) {
                        case NameKind::fn: emit(Op::call_fn, e.pos, e.a->index, n); return;
                        case NameKind::builtin: emit(Op::builtin, e.pos, int(builtins()[size_t(e.a->index)].is), n); return;
                        case NameKind::rules: emit(Op::rules, e.pos, e.a->index, n); return;
                        default: emit(Op::call_sql, e.pos, string(e.a->text), n); return;
                    }
                }
                expr(*e.a);
                args(e.args);
                emit(Op::call, e.pos, int(e.args.size()));
                return;
            case EK::method:
                if (e.a->k == EK::name && e.a->is == NameKind::module) {
                    args(e.args);
                    emit(Op::call_module, e.pos, string(m_.uses[size_t(e.a->index)].name), int(e.args.size()));
                    emit(Op::call_module, e.pos, string(e.text));
                    return;
                }
                if (e.a->k == EK::name && e.a->is == NameKind::service) {
                    args(e.args);
                    emit(Op::service, e.pos, string(m_.uses[size_t(e.a->index)].name), int(e.args.size()));
                    emit(Op::service, e.pos, string(e.text));
                    return;
                }
                if (e.a->k == EK::name && e.a->is == NameKind::actor) {
                    args(e.args);
                    emit(e.text == "upgraded" ? Op::actor_upgraded : Op::actor_new, e.pos, e.a->index, int(e.args.size()));
                    return;
                }
                if (e.text == "push") {
                    // The variable lets its value go first, so that an array of one holder is not copied.
                    expr(*e.args[0]);
                    load(*e.a->var, e.pos);
                    emit(Op::null_, e.pos);
                    store(*e.a->var, e.pos);
                    emit(Op::push, e.pos);
                    store(*e.a->var, e.pos);
                    emit(Op::null_, e.pos);
                    return;
                }
                expr(*e.a);
                args(e.args);
                emit(Op::method, e.pos, string(e.text), int(e.args.size()));
                return;
            case EK::neg:
                expr(*e.a);
                emit(Op::neg, e.pos);
                return;
            case EK::not_: case EK::is_null:
                expr(*e.a);
                emit(Op::not_, e.pos);
                return;
            case EK::bin:
                expr(*e.a);
                expr(*e.c);
                emit(Op::bin, e.pos, int(e.op));
                return;
            case EK::and_: case EK::or_: {
                expr(*e.a);
                const size_t j = emit(e.k == EK::and_ ? Op::and_jump : Op::or_jump, e.pos);
                expr(*e.c);
                emit(e.k == EK::and_ ? Op::and_ : Op::or_, e.pos);
                to_here(j);
                return;
            }
            case EK::as_:
                expr(*e.a);
                p_.types.push_back(&e.type);
                emit(Op::as_, e.pos, int(p_.types.size() - 1));
                return;
            case EK::doc: case EK::array: {
                Make k;
                bool plain = e.k == EK::doc;
                auto s = std::make_shared<Shape>();
                for (const auto& i: e.items) {
                    expr(*i.value);
                    const bool spread = e.k == EK::doc ? i.key.empty() : i.key == "..";
                    k.keys.push_back(i.key);
                    k.one.push_back(!spread);
                    s->names.push_back(i.key);
                    plain = plain && !spread;
                }
                if (plain) k.shape = std::move(s);
                p_.makes.push_back(std::move(k));
                emit(e.k == EK::doc ? Op::doc : Op::array, e.pos, int(p_.makes.size() - 1));
                return;
            }
            case EK::comp: {
                p_.makes.emplace_back();
                emit(Op::array, e.pos, int(p_.makes.size() - 1));
                expr(*e.c);
                if (e.b) {
                    expr(*e.args[0]);
                    emit(Op::range, e.c->pos, 1);
                }
                else emit(Op::iter, e.c->pos);
                const int top = here();
                const size_t vars = scope();
                const size_t next = emit(Op::next, e.pos, 0, e.vars.size() == 2);
                if (e.vars.size() == 2) define(*e.vars[1], e.pos);
                define(*e.vars[0], e.pos);
                if (e.d) {
                    expr(*e.d);
                    emit(Op::jump_false, e.d->pos, top);
                }
                expr(*e.a);
                emit(Op::append, e.pos);
                emit(Op::jump, e.pos, top);
                end_scope(vars);
                to_here(next);
                return;
            }
            case EK::fn: return closure(*e.fn, ctx_.empty() ? std::string("fn") : code().name + ":fn", e.pos);
            case EK::sql: return piece(e.sql[0]);
            case EK::sql_block:
                for (size_t i = 0; i < e.sql.size(); i++) {
                    if (i) emit(Op::pop, e.sql[i].begin);
                    piece(e.sql[i]);
                }
                return;
            case EK::ask: case EK::call_actor: return to_actor(*e.a, e.k == EK::ask ? Op::ask : Op::call_actor);
        }
    }
    void closure(const Fn& f, std::string name, Pos at)
    {
        const int n = add();
        function(n, f, std::move(name));
        auto& c = p_.codes[size_t(n)];
        for (const Var* v: f.outer) c.cells.push_back(v->fn == ctx_.back().fn ? v->slot : ~cell_of(*v));
        emit(Op::closure, at, n);
    }
    // actor.event(args), actor.f(args)
    void to_actor(const Expr& m, Op op)
    {
        expr(*m.a);
        args(m.args);
        emit(op, m.pos, string(m.text), int(m.args.size()));
    }
    void piece(const SqlPiece& p)
    {
        for (const auto& c: p.captures) expr(*c.expr);
        p_.pieces.push_back(&p);
        emit(Op::sql, p.begin, int(p_.pieces.size() - 1));
        if (!p.query) commit(p.begin);
    }
    // A task's statement outside `transaction { .. }` is a transaction.
    void commit(Pos at)
    {
        if (ctx_.back().task && !ctx_.back().transaction) emit(Op::commit, at);
    }

    // ---- Statements

    void block(const Stmts& b)
    {
        const size_t vars = scope();
        for (const auto& s: b) {
            statement(*s);
            if (s->k == SK_::let || s->k == SK_::assign || s->k == SK_::expr) commit(s->pos);
        }
        end_scope(vars);
    }
    void loop_body(const Stmts& b, int depth)
    {
        auto& c = ctx_.back();
        c.loops.push_back({{}, {}, c.tries, depth});
        block(b);
    }
    void statement(const Stmt& s)
    {
        auto& c = ctx_.back();
        switch (s.k) {
            case SK_::let:
                expr(*s.e);
                return define(*s.vars[0], s.pos);
            case SK_::assign:
                expr(*s.e);
                if (s.target->k == EK::field) {
                    load(*s.target->a->var, s.pos);
                    emit(Op::set_field, s.target->pos, string(s.target->text));
                    return;
                }
                return store(*s.target->var, s.pos);
            case SK_::expr:
                expr(*s.e);
                emit(Op::pop, s.pos);
                return;
            case SK_::if_: {
                expr(*s.e);
                const size_t no = emit(Op::jump_false, s.e->pos);
                block(s.body);
                if (s.else_.empty()) return to_here(no);
                const size_t out = emit(Op::jump, s.pos);
                to_here(no);
                block(s.else_);
                return to_here(out);
            }
            case SK_::while_: {
                const int top = here();
                expr(*s.e);
                const size_t out = emit(Op::jump_false, s.e->pos);
                loop_body(s.body, c.depth);
                Loop l = std::move(ctx_.back().loops.back());
                ctx_.back().loops.pop_back();
                for (size_t j: l.continues) code().code[j].a = top;
                emit(Op::jump, s.pos, top);
                to_here(out);
                for (size_t j: l.breaks) to_here(j);
                return;
            }
            case SK_::for_: {
                expr(*s.e);
                if (s.range) {
                    if (s.to) expr(*s.to);
                    emit(Op::range, s.e->pos, s.to != nullptr);
                }
                else emit(Op::iter, s.e->pos);
                ctx_.back().depth++;
                const int top = here();
                const size_t vars = scope();
                const size_t next = emit(Op::next, s.pos, 0, s.vars.size() == 2);
                if (s.vars.size() == 2) define(*s.vars[1], s.pos);
                define(*s.vars[0], s.pos);
                loop_body(s.body, ctx_.back().depth);
                Loop l = std::move(ctx_.back().loops.back());
                ctx_.back().loops.pop_back();
                for (size_t j: l.continues) code().code[j].a = top;
                emit(Op::jump, s.pos, top);
                end_scope(vars);
                for (size_t j: l.breaks) to_here(j);
                if (!l.breaks.empty()) emit(Op::pop, s.pos);   // `break` leaves the iterator, `next` takes it away
                ctx_.back().depth--;
                return to_here(next);
            }
            case SK_::match: {
                expr(*s.e);
                std::vector<size_t> outs;
                for (const auto& a: s.arms) {
                    p_.patterns.push_back(a.pat.get());
                    const size_t m = emit(Op::match, a.pat->pos, int(p_.patterns.size() - 1));
                    const size_t vars = scope();
                    define(*a.pat);
                    size_t guard = 0;
                    if (a.guard) {
                        expr(*a.guard);
                        guard = emit(Op::jump_false, a.guard->pos);
                    }
                    emit(Op::pop, a.pat->pos);
                    block(a.body);
                    outs.push_back(emit(Op::jump, a.pat->pos));
                    end_scope(vars);
                    code().code[m].b = here();
                    if (a.guard) to_here(guard);
                }
                emit(Op::no_match, s.pos);
                for (size_t j: outs) to_here(j);
                return;
            }
            case SK_::return_:
                if (s.e) expr(*s.e);
                else emit(Op::null_, s.pos);
                emit(Op::ret, s.pos);
                return;
            case SK_::break_: case SK_::continue_: {
                auto& l = c.loops.back();
                for (int i = c.tries; i > l.tries; i--) emit(Op::end_try, s.pos);
                (s.k == SK_::break_ ? l.breaks : l.continues).push_back(emit(Op::jump, s.pos));
                return;
            }
            case SK_::try_: {
                const size_t t = emit(Op::try_, s.pos, 0, c.task && !c.transaction);
                c.tries++;
                block(s.body);
                ctx_.back().tries--;
                emit(Op::end_try, s.pos);
                const size_t out = emit(Op::jump, s.pos);
                to_here(t);
                const size_t vars = scope();
                if (s.vars.empty()) emit(Op::pop, s.pos);   // the error
                else define(*s.vars[0], s.pos);
                block(s.else_);
                end_scope(vars);
                return to_here(out);
            }
            case SK_::transaction:
                emit(Op::begin, s.pos);
                c.transaction = true;
                c.tries++;
                block(s.body);
                ctx_.back().tries--;
                ctx_.back().transaction = false;
                emit(Op::end, s.pos);
                return;
            case SK_::send:
                to_actor(*s.e, Op::send);
                return commit(s.pos);
            case SK_::do_:
                args(s.args);
                emit(Op::do_, s.pos, s.index, int(s.args.size()));
                return;
            case SK_::cancel: {
                Make k;
                for (const auto& a: s.args) {
                    if (a) expr(*a);
                    k.one.push_back(a != nullptr);
                }
                p_.makes.push_back(std::move(k));
                emit(Op::cancel, s.pos, s.index, int(p_.makes.size() - 1));
                return;
            }
            case SK_::stub:
                for (const auto& f: s.fns) {
                    closure(*f, std::format("{}:{}.{}", code().name, s.name, f->name), f->pos);
                    emit(Op::stub, f->pos, string(m_.uses[size_t(s.index)].name));
                    emit(Op::stub, f->pos, string(f->name));
                }
                return;
            case SK_::block: return block(s.body);
        }
    }
};

}

int Program::schema(std::string_view name) const noexcept
{
    for (size_t i = 0; i < module->schemas.size(); i++) {
        if (module->schemas[i].name == name) return int(i);
    }
    return -1;
}

std::shared_ptr<const Program> compile(std::shared_ptr<const Module> m, std::string text)
{
    static std::atomic<uint64_t> made{0};
    auto p = std::make_shared<Program>();
    p->number = ++made;
    p->module = std::move(m);
    p->text = std::move(text);
    Compiler(*p).run();
    return p;
}

}
