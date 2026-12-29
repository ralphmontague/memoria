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

// Reeve's machine and actors (docs/reeve-actors-design.md): what a program does to one, from
// outside of a step and in it.

#include "actor_server.hpp"
#include "services.hpp"
#include "vm_impl.hpp"

#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <format>

namespace memoria::sql::reeve {

Expected<Actors*> Run::actors()
{
    if (step_host) return fail("0A000", "a step does not wait for another actor", "send a message; the answer comes as an event");
    if (state_.actors) return state_.actors;
    if (!state_.own_actors) state_.own_actors = session_actors();
    return state_.own_actors.get();
}

uint64_t Run::mark() const
{
    if (step_host) return step_host->sent();
    return state_.actors ? state_.actors->sent() : session_.at_commits();
}
void Run::back(uint64_t mark)
{
    if (step_host) step_host->take_back(mark);
    else if (state_.actors) state_.actors->take_back(mark);
    else session_.forget_at_commit(mark);
}

bool Run::between_transactions() const noexcept
{
    return !frames_.empty() && std::ranges::all_of(frames_, [](const Frame& f) { return f.code->fn && (f.code->fn->kind == FnKind::task || f.code->fn->kind == FnKind::action); })
        && std::ranges::none_of(handlers_, [](const Handler& h) { return h.pc == 0 && !h.task; });
}
Expected<void> Run::end_transaction()
{
    ran_ = true;                      // so that it is known whether it can end
    return transaction_end(false);
}

Expected<void> Run::keep_description(const ForeignServer& of, std::shared_ptr<const ServiceDescription> d)
{
    auto kept = before_write();
    if (kept) kept = session_.keep_description(of, std::move(d));
    const bool stopped = !kept && sqlstate(kept.error()) == "57014";
    auto ended = transaction_end(!kept);
    if (stopped) return kept;
    return ended;
}

static bool may_have_rows(const Val& v) noexcept { return v.is(VT::relation) || v.is(VT::array) || v.is(VT::doc) || v.is(VT::draft); }

// A document with the rows of the queries in it, read now: a service gets no query. What has none
// stays as it is; a part that stands in many places is looked at once.
Expected<Val> Run::with_rows(const Val& v, std::unordered_map<const Obj*, Val>& read)
{
    if (!may_have_rows(v)) return v;
    HeapStack stack;
    auto r = with_rows_in(stack, v, read).run();
    if (!r) return fail("54001", "a document is nested too deeply");
    return std::move(*r);
}

Deep<Expected<Val>> Run::with_rows_in(HeapStack& stack, const Val& v, std::unordered_map<const Obj*, Val>& read)
{
    const Obj* at = &v.as<Obj>();
    if (const auto it = read.find(at); it != read.end()) co_return it->second;
    Val r = v;
    if (v.is(VT::relation)) r = co_await rows(v);
    else {
        const auto& of = v.is(VT::array) ? v.as<ArrayO>().v : v.as<DocO>().v;
        std::vector<Val>* made = nullptr;
        for (size_t i = 0; i < of.size(); i++) {
            if (!may_have_rows(of[i])) continue;
            Val x = co_await co_await with_rows_in(stack, of[i], read);
            if (x.type() == of[i].type() && x.obj() == of[i].obj()) continue;
            if (!made) {
                if (v.is(VT::array)) {
                    auto* o = new ArrayO;
                    r = Val::of(VT::array, o);
                    made = &o->v;
                }
                else {
                    auto* o = new DocO;
                    r = Val::of(VT::doc, o);
                    o->shape = v.as<DocO>().shape;
                    made = &o->v;
                }
                *made = of;
            }
            (*made)[i] = std::move(x);
        }
    }
    read.emplace(at, r);
    co_return r;
}

Expected<void> Run::may_write() const
{
    if (step_host && step_host->reading) return fail("25006", "`ask` only reads", "`send` or `call` an event of the actor: its handler writes");
    return {};
}
Expected<void> Run::wrote()
{
    if (step_host && !step_host->reading) return step_host->wrote();
    return {};
}

// The actor and the arguments on the stack.
Expected<EventMessage> Run::to_actor(const Program& p, const std::string& event, size_t args)
{
    EventMessage m;
    m.event = event;
    m.from = p.module->name;
    m.args = take(args);
    Val to = take();
    if (to.is(VT::scalar) && to.as<ScalarO>().type.id == TypeId::uuid) {      // as a state or a table keeps it
        LOGOS_TRY(auto id, show(to));
        to = actor_value(std::move(id));
    }
    if (!to.is(VT::actor)) {
        return fail("42804", std::format("a message goes to an actor, and here is {}", kind_of(to)), to.is(VT::text) ? "`x as uuid` makes one of its identifier" : "`name.new(..)` gives one");
    }
    m.to = to.as<ActorO>().id;
    if (event == "new") return fail("42883", "`new` is sent once, by `name.new(..)`");
    for (auto& a: m.args) {
        if (a.is(VT::relation)) { LOGOS_TRY(a, rows(a)); }
    }
    return m;
}

// `m.actor_name(..)` of SQL: `new`, an event, a function.
Expected<Val> Run::from_sql_to(const Program& p, int actor, const std::string& what, std::vector<Val> args)
{
    LOGOS_TRY(auto* to, actors());
    if (what == "new") return to->make(*this, p.shared_from_this(), actor, std::move(args));
    if (args.empty() || !(args[0].is(VT::actor) || (args[0].is(VT::scalar) && args[0].as<ScalarO>().type.id == TypeId::uuid))) return fail("22004", "an actor is wanted, and here is null");
    LOGOS_TRY(const auto id, show(args[0]));
    args.erase(args.begin());
    const auto& rels = p.module->actors[size_t(actor)].rels;
    if (std::ranges::any_of(rels, [&](const Rel& r) { return r.is_event(what); })) {
        EventMessage m;
        m.to = id;
        m.event = what;
        m.args = std::move(args);
        m.kind = p.module->name + "." + p.module->actors[size_t(actor)].name;
        LOGOS_TRY_VOID(to->send(*this, std::move(m)));
        return Val();
    }
    return to->ask(*this, id, "", p.module->name + "." + p.module->actors[size_t(actor)].name, what, std::move(args));
}

// As `a.what(..)` of a task, from outside: an event is waited for, and gives its `reply`.
Expected<Val> Run::ask_actor(const Program& p, int actor, const std::string& what, const std::string& id, std::vector<Val> args, bool event)
{
    LOGOS_TRY(auto* to, actors());
    const std::string kind = p.module->name + "." + p.module->actors[size_t(actor)].name;
    if (!event) return to->ask(*this, id, "", kind, what, std::move(args));
    EventMessage m;
    m.to = id;
    m.event = what;
    m.args = std::move(args);
    m.kind = kind;
    auto v = to->call(*this, std::move(m));
    if (!v && action && (!has_sqlstate(v.error()) || sqlstate(v.error()) == "57014")) action->unsure = true;      // it has the event, and may yet do it
    return v;
}

Expected<void> Run::actor_step(Frame& f, const Ins& i)
{
    const Program& p = *f.program;
    const std::string none;
    const auto& text = i.op == Op::send || i.op == Op::call_actor || i.op == Op::ask || i.op == Op::service || i.op == Op::stub ? p.strings[size_t(i.a)] : none;
    switch (i.op) {
        case Op::self:
            if (step_host) push(actor_value(step_host->self()));
            else if (action) push(actor_value(action->self));
            else return fail("0A000", "there is no actor here whose `self` it could be");
            return {};
        case Op::action_id:
            if (!action) return fail("0A000", "there is no action here");
            push(Val::of_text(action->key));
            return {};
        case Op::actor_new: {
            auto args = take(size_t(i.b));
            for (auto& a: args) {
                if (a.is(VT::relation)) { LOGOS_TRY(a, rows(a)); }
            }
            if (step_host) return fail("0A000", "a step does not make actors yet", "an action can: `do name(..)`, and it sends what it made to `self`");
            LOGOS_TRY(auto* to, actors());
            LOGOS_TRY(auto v, to->make(*this, p.shared_from_this(), i.a, std::move(args)));
            ran_ = true;
            push(std::move(v));
            return {};
        }
        case Op::actor_upgraded: {
            Val had = take();
            LOGOS_TRY(auto* to, actors());
            LOGOS_TRY(auto v, to->upgraded(*this, p.shared_from_this(), i.a, std::move(had)));
            push(std::move(v));
            return {};
        }
        case Op::send: {
            LOGOS_TRY(auto m, to_actor(p, text, size_t(i.b)));
            if (step_host) return step_host->send(std::move(m));
            LOGOS_TRY(auto* to, actors());
            ran_ = true;              // a task's: it goes with the statement's end
            return to->send(*this, std::move(m));
        }
        case Op::call_actor: {
            LOGOS_TRY(auto m, to_actor(p, text, size_t(i.b)));
            LOGOS_TRY(auto* to, actors());
            LOGOS_TRY(auto v, to->call(*this, std::move(m)));
            push(std::move(v));
            return {};
        }
        case Op::ask: {
            LOGOS_TRY(auto m, to_actor(p, text, size_t(i.b)));
            LOGOS_TRY(auto* to, actors());
            LOGOS_TRY(auto v, to->ask(*this, m.to, m.from, "", m.event, std::move(m.args)));
            push(std::move(v));
            return {};
        }
        case Op::do_: {
            auto args = take(size_t(i.b));
            if (!step_host) return fail("0A000", "an action is ordered by an actor's step");
            return step_host->order(*this, i.a, std::move(args));
        }
        case Op::cancel: {
            const auto& one = p.makes[size_t(i.b)].one;
            auto given = take(size_t(std::ranges::count(one, 1)));
            std::vector<std::optional<Val>> args;
            size_t n = 0;
            for (const auto x: one) args.push_back(x ? std::optional(std::move(given[n++])) : std::nullopt);
            if (!step_host) return fail("0A000", "an action is cancelled by an actor's step");
            return step_host->cancel(*this, i.a, args);
        }
        case Op::service: {
            const auto& name = p.strings[size_t(f.code->code[f.pc++].a)];
            auto args = take(size_t(i.b));
            return service_step(i, text, Val(), name, std::move(args));
        }
        case Op::stub: {
            const auto& name = p.strings[size_t(f.code->code[f.pc++].a)];
            LOGOS_TRY(auto* to, actors());
            to->stub(text, name, take());
            return {};
        }
        default: return fail("XX000", "an instruction that the machine does not know");
    }
}

Expected<void> Run::service_step(const Ins& i, const std::string& service, Val of, const std::string& method, std::vector<Val> args)
{
    const std::string who = Callee{service, of}.shown() + "." + method;
    if (step_host) return fail("0A000", "a step does not call a service", "order an action: `do name(..);`");
    if (!may_wait()) return cannot_wait(std::format("`{}` cannot be called", who));
    std::vector<Val> given;
    std::unordered_map<const Obj*, Val> read;      // of what `args` holds
    for (const auto& a: args) {
        LOGOS_TRY(auto x, with_rows(a, read));
        given.push_back(std::move(x));
    }
    LOGOS_TRY(auto* to, actors());
    const bool seen = trace_ && trace_->writes_steps;
    const auto began = seen ? microseconds() : 0;
    const auto with = seen && !given.empty() ? brief(given[0]) : std::string("null");
    auto v = to->service(*this, service, of, method, std::move(given));
    auto* s = v && v->is(VT::stream) ? &v->as<StreamO>() : nullptr;
    if (s) {
        s->name = who;
        s->began = began;
        if (action) {
            s->acts = true;
            action->open++;
        }
    }
    if (seen) {
        step(frames_.back(), i.pos, "service", who,
             s ? std::format("{{\"given\": {}, \"stream\": true}}", with) : v ? std::format("{{\"given\": {}, \"got\": {}}}", with, brief(*v)) : std::format("{{\"given\": {}, \"error\": {}}}", with, json_text(sql_message(v.error()))),
             -1, microseconds() - began);
    }
    if (!v) return Unexpected(std::move(v.error()));
    if (action && !s) action->answered = true;
    push(std::move(*v));
    return {};
}

Expected<Val> Run::actor_builtin(BI b, std::vector<Val> a)
{
    if (b == BI::pass) {
        LOGOS_TRY(auto* to, actors());
        if (!a[0].is(VT::text) && !(a[0].is(VT::scalar) && a[0].as<ScalarO>().type.id == TypeId::interval)) {
            return fail("42804", std::format("`pass` takes an interval, and here is {}", kind_of(a[0])), "`pass(interval(\"3 days\"))`");
        }
        LOGOS_TRY(const auto until, scalar_sql("select now() + $1::text::interval", {&a[0], 1}));
        LOGOS_TRY(const auto now, scalar_sql("select now()", {}));
        const int64_t to_time = until.as<ScalarO>().v.i;
        if (to_time < now.as<ScalarO>().v.i) return fail("22023", "`pass` does not turn a clock back");
        LOGOS_TRY_VOID(to->pass(*this, to_time));
        return Val();
    }
    if (!step_host) return fail("0A000", "this belongs to an actor's handler", b == BI::reject ? "elsewhere `fail(\"kind\", \"message\")`" : "");
    if (b == BI::reject) {
        LOGOS_TRY(auto m, show(a[0]));
        return raised("rejected", std::move(m), {});
    }
    if (b == BI::next_id) return step_host->next_id();
    if (a[0].is(VT::relation)) { LOGOS_TRY(a[0], rows(a[0])); }
    LOGOS_TRY_VOID(step_host->reply(std::move(a[0])));
    return Val();
}

}
