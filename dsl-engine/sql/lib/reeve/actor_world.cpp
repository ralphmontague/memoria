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

#include "actor_world.hpp"

#include "services.hpp"
#include "vm.hpp"

#include <memoria/sql/datetime.hpp>
#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <random>

namespace memoria::sql::reeve {

namespace {

Unexpected nobody() { return fail("02000", "there is no such actor", "an actor's identifier is what `new` gave"); }

// Of the statement and not of the program: nobody takes it.
bool stops_all(const Error& e) { return !has_sqlstate(e) || sqlstate(e) == "57014"; }

}

// The actors of a run that is undone, for as long as it runs; the clock then goes back.
ActorsHere::ActorsHere(Session& s, Ctx& ctx): state_(state_of(s)), ctx_(ctx), was_(state_.actors), now_(ctx.now), stmt_now_(ctx.stmt_now)
{
    state_.actors = &world_;
}
ActorsHere::~ActorsHere()
{
    state_.actors = was_;
    ctx_.now = now_;
    ctx_.stmt_now = stmt_now_;
}

int64_t ActorWorld::clock(Run& by)
{
    if (clock_ == INT64_MIN) {
        const auto since = std::chrono::system_clock::now().time_since_epoch();
        clock_ = by.ctx().now != INT64_MIN ? by.ctx().now : std::chrono::duration_cast<std::chrono::microseconds>(since).count() + UNIX_EPOCH_DAYS * USECS_PER_DAY;
    }
    by.ctx().now = by.ctx().stmt_now = clock_;
    return clock_;
}

ActorWorld::One* ActorWorld::find(const std::string& id)
{
    const auto it = actors_.find(id);
    return it == actors_.end() ? nullptr : &it->second;
}

// What runs there ends with the test's statement.
static void of_statement(Run& by, ActorBench& b) { b.within = {by.ctx().interrupt, by.ctx().deadline}; }

Expected<void> ActorWorld::entry(Run& by, const std::string& id, One& a, std::span<const uint8_t> bytes, bool tick)
{
    of_statement(by, *a.bench);
    std::vector<actors::Message> out;
    LOGOS_TRY_VOID(a.body->take({++a.entries, clock(by), tick, bytes}, out));
    return went_out(id, out);
}

Expected<void> ActorWorld::went_out(const std::string& id, const std::vector<actors::Message>& out)
{
    for (const auto& m: out) {
        LOGOS_TRY(auto from, read_from_body(m.bytes));
        if (auto* s = std::get_if<SendMessage>(&from)) {
            const std::string to = s->what.to;
            LOGOS_TRY_VOID(post(to, std::move(s->what)));
        }
        else if (auto* r = std::get_if<ReplyMessage>(&from)) replies_[r->call] = std::move(r->value);
        else if (auto* t = std::get_if<TryMessage>(&from)) tries_.push_back({id, std::move(*t)});
        else if (std::holds_alternative<CancelMessage>(from)) std::erase_if(tries_, [&](const Try& x) { return x.actor == id && x.what.id == std::get<CancelMessage>(from).id; });
    }
    return {};
}

Expected<void> ActorWorld::post(const std::string& to, const ToBody& m)
{
    LOGOS_TRY(auto bytes, message(m));
    mail_.push_back({++last_mail_, to, std::move(bytes)});
    return {};
}

void ActorWorld::take_back(uint64_t mark)
{
    std::erase_if(mail_, [&](const Mail& m) { return m.number > mark; });
}

// All that was sent, and what comes of it.
Expected<void> ActorWorld::deliver(Run& by)
{
    for (size_t n = 0; !mail_.empty(); n++) {
        if (n == MostMessages) return fail("54000", std::format("{} messages, and the clock stands still", MostMessages), "do two actors answer one another without an end?");
        LOGOS_TRY_VOID(by.ctx().poll_interrupt());
        const Mail m = std::move(mail_.front());
        mail_.pop_front();
        One* a = find(m.to);
        if (!a) return nobody();
        auto r = entry(by, m.to, *a, m.bytes, false);
        // Nobody waits for this answer; an error that is no answer is the test's to know.
        if (!r && (stops_all(r.error()) || error_kind(r.error()) != "rejected")) return r;
    }
    return {};
}

Expected<std::pair<std::string, ActorWorld::One>> ActorWorld::one(Run& by, const std::shared_ptr<const Program>& p, int actor)
{
    LOGOS_TRY_VOID(deliver(by));
    auto& bench = benches_[{p->module->name, p->module->actors[size_t(actor)].name}];
    if (!bench) {
        LOGOS_TRY(auto kind, make_kind(by, p, actor));
        LOGOS_TRY(bench, make_bench(by.session(), std::move(kind)));
    }
    of_statement(by, *bench);
    static thread_local std::mt19937_64 random{(uint64_t(std::random_device{}()) << 32) | std::random_device{}()};
    const uint64_t secret = random(), number = ++made_;
    const std::string id = std::format("{:08x}-{:04x}-{:04x}-{:04x}-{:012x}", number >> 32, (number >> 16) & 0xffff, number & 0xffff, secret >> 48, secret & 0xffffffffffff);
    return std::pair(id, One{bench, std::make_unique<ActorBody>(bench, id)});
}

Expected<Val> ActorWorld::make(Run& by, std::shared_ptr<const Program> p, int actor, std::vector<Val> args)
{
    LOGOS_TRY(auto made, one(by, p, actor));
    auto& [id, body] = made;
    EventMessage m;
    m.to = id;
    m.from = p->module->name;
    m.event = "new";
    m.args = std::move(args);
    LOGOS_TRY_VOID(body.body->begin());
    LOGOS_TRY(const auto bytes, message(ToBody(std::move(m))));
    auto& a = actors_.emplace(id, std::move(body)).first->second;
    if (auto r = entry(by, id, a, bytes, false); !r) {
        actors_.erase(id);
        return Unexpected(std::move(r.error()));
    }
    return actor_value(id);
}

Expected<Val> ActorWorld::upgraded(Run& by, std::shared_ptr<const Program> p, int actor, Val had)
{
    LOGOS_TRY(auto made, one(by, p, actor));
    auto& [id, body] = made;
    const auto& kind = body.body->kind();
    const auto wrong = [&](std::string what) { return fail("42804", std::move(what), std::format("`{}.upgraded(@{{state: @[@{{column: value}}]}})`: the rows that its states had", kind.actor().name)); };
    if (!had.is(VT::doc)) return wrong(std::format("`upgraded` takes a document, and here is {}", kind_of(had)));
    ActorBody::Former former;
    const auto& d = had.as<DocO>();
    for (size_t i = 0; i < d.v.size(); i++) {
        const auto& name = d.shape->names[i];
        if (!kind.upgrades(name)) {
            std::vector<std::string> all;
            for (const auto& q: kind.upgrade->params) all.push_back(q.name);
            const auto near = nearest(name, all);
            return fail("42704", std::format("`on upgrade` of `{}` does not name `{}`", kind.actor().name, name), near.empty() ? "what it does not name comes over as it is, or is lost" : std::format("is `{}` meant?", near));
        }
        Val rows = d.v[i];
        if (rows.is(VT::relation)) { LOGOS_TRY(rows, by.rows(rows)); }
        if (!rows.is(VT::array)) return wrong(std::format("`{}`: a list of documents is wanted, and here is {}", name, kind_of(rows)));
        for (const auto& x: rows.as<ArrayO>().v) if (!x.is(VT::doc)) return wrong(std::format("`{}`: a list of documents is wanted, and in it is {}", name, kind_of(x)));
        former.emplace(name, std::move(rows));
    }
    if (former.empty()) return wrong("`upgraded` was given no state");
    std::vector<actors::Message> out;
    LOGOS_TRY_VOID(body.body->upgraded(std::move(former), clock(by), out));
    actors_.emplace(id, std::move(body));
    LOGOS_TRY_VOID(went_out(id, out));
    return actor_value(id);
}

Expected<void> ActorWorld::send(Run& by, EventMessage m)
{
    clock(by);
    if (!find(m.to)) return nobody();
    const std::string to = m.to;
    return post(to, std::move(m));
}

Expected<Val> ActorWorld::call(Run& by, EventMessage m)
{
    LOGOS_TRY_VOID(deliver(by));
    One* a = find(m.to);
    if (!a) return nobody();
    const std::string to = m.to;
    const uint64_t n = m.call = ++calls_;
    LOGOS_TRY(const auto bytes, message(ToBody(std::move(m))));
    LOGOS_TRY_VOID(entry(by, to, *a, bytes, false));
    auto r = replies_.extract(n);
    return r ? std::move(r.mapped()) : Val();
}

Expected<Val> ActorWorld::ask(Run& by, const std::string& actor, const std::string& from, const std::string& kind, const std::string& fn, std::vector<Val> args)
{
    LOGOS_TRY_VOID(deliver(by));
    One* a = find(actor);
    if (!a) return nobody();
    of_statement(by, *a->bench);
    return a->body->ask(from, kind, fn, std::move(args), clock(by));
}

Expected<std::string> ActorWorld::examine(Ctx& ctx, const std::string& id, bool would, const std::string& facts, const May& may)
{
    Run by(ctx);
    LOGOS_TRY_VOID(deliver(by));
    One* a = find(id);
    if (!a) return nobody();
    LOGOS_TRY_VOID(may(a->body->kind().module()));
    return would ? a->body->would(facts, clock(by)) : a->body->why(facts);
}

// One try of an action, by the test's own session.
Expected<void> ActorWorld::act(Run& by, Try t)
{
    One* a = find(t.actor);
    if (!a) return {};
    const auto kind = a->bench->kind;
    const int k = kind->action(t.what.action);
    if (k < 0) return fail("XX000", std::format("there is no action `{}`", t.what.action));
    ActionRun action{t.actor, t.what.key};
    clock(by);
    auto r = [&] {
        Run run(by.ctx(), &by);
        run.testing = true;
        return run.attempt(kind->program, kind->actions[size_t(k)].fn, std::move(t.what.args), action);
    }();
    if (wrong_) return Unexpected(std::move(*std::exchange(wrong_, std::nullopt)));
    EndedMessage m;
    m.id = t.what.id;
    m.tries = t.what.tries;
    m.ok = bool(r);
    if (!r) {
        if (stops_all(r.error()) || error_kind(r.error()) == "assert") return Unexpected(std::move(r.error()));
        m.sure = action.nothing_done();
        m.why = sql_message(r.error());
    }
    return post(t.actor, std::move(m));
}

Expected<void> ActorWorld::pass(Run& by, int64_t until)
{
    clock(by);
    for (;;) {
        for (size_t n = 0; !mail_.empty() || !tries_.empty(); n++) {
            if (n == MostMessages) return fail("54000", std::format("{} actions, and the clock stands still", MostMessages), "does an action order itself again?");
            LOGOS_TRY_VOID(deliver(by));
            if (tries_.empty()) continue;
            Try t = std::move(tries_.front());
            tries_.pop_front();
            LOGOS_TRY_VOID(act(by, std::move(t)));
        }
        std::optional<int64_t> next;
        for (const auto& [id, a]: actors_) {
            if (const auto w = a.body->wake(); w && (!next || *w < *next)) next = w;
        }
        if (!next || *next > until) break;
        clock_ = std::max(clock_, *next);
        std::vector<std::string> due;
        for (const auto& [id, a]: actors_) {
            if (const auto w = a.body->wake(); w && *w <= clock_) due.push_back(id);
        }
        for (const auto& id: due) { LOGOS_TRY_VOID(entry(by, id, actors_.at(id), {}, true)); }
    }
    clock_ = std::max(clock_, until);
    clock(by);
    return {};
}

Expected<Val> ActorWorld::service(Run& by, const std::string& service, const Val& of, const std::string& fn, std::vector<Val> args)
{
    const auto it = of.null() ? stubs_.find({service, fn}) : stubs_.end();
    if (!of.null()) {
        const auto& o = of.as<ObjectO>();
        const int k = o.stub.is(VT::doc) ? o.stub.as<DocO>().shape->find(fn) : -1;
        if (k >= 0) return stubbed(by, call_stub(by, {service, of}, fn, o.stub.as<DocO>().v[size_t(k)], std::move(args)));
        if (o.gone) return gone_object(o);
        auto e = fail("0A000", std::format("the program calls `{}.{}`, and the object that the stub gave has no such function", shown_object(service, o.interface), fn), std::format("`@{{{}: fn(..) {{ .. }}}}` has one", fn));
        if (by.action) wrong(e.error());
        return e;
    }
    if (it == stubs_.end()) {
        const bool other = std::ranges::any_of(stubs_, [&](const auto& s) { return s.first.first == service; });
        auto told = [&] { return fail("0A000", std::format("a call of `{}.{}` cannot be undone, and there is no stub of it here", service, fn),
                                       std::format("`stub {} {{ fn {}(..) {{ .. }} }}`{} takes its place", service, fn, other ? ", beside the others of this service," : "")); };
        if (by.action) wrong_ = std::move(told().error());
        return told();
    }
    const Val with = it->second;
    return stubbed(by, call_stub(by, {service, {}}, fn, with, std::move(args)));
}

Expected<Val> ActorWorld::stubbed(Run& by, Stubbed r)
{
    if (by.action) {
        const auto kind = r.value ? std::string() : error_kind(r.value.error());
        if (kind == "no_answer" || kind == "bad_answer") by.action->unsure = true;
        if (r.wrong) wrong(r.value.error());
    }
    return std::move(r.value);
}

void ActorWorld::wrong(const Error& e) { wrong_ = std::move(sql_error_detail_hint(sqlstate(e), sql_message(e), sql_detail(e), sql_hint(e)).error()); }

Expected<SqlRows> ActorWorld::rows(Ctx&, std::string_view module, std::string_view actor, std::string_view state, const std::optional<std::string>& only)
{
    struct Held {
        TextPool pool;
        std::vector<std::vector<Value>> rows;
    };
    auto held = std::make_shared<Held>();
    SqlRows r;
    r.types.push_back(SqlType{TypeId::uuid});
    const auto b = benches_.find({std::string(module), std::string(actor)});
    if (b != benches_.end()) {
        const auto& kind = *b->second->kind;
        const int k = kind.relation(state);
        if (k < 0) return fail("42P01", std::format("the actor `{}.{}` has no state `{}`", module, actor, state));
        for (const auto& c: kind.relations[size_t(k)].columns) r.types.push_back(c.type);
        for (const auto& [id, a]: actors_) {
            if (a.bench != b->second || (only && id != *only)) continue;
            LOGOS_TRY(const auto self, parse_value(id, SqlType{TypeId::uuid}, held->pool));
            LOGOS_TRY_VOID(a.body->rows(size_t(k), [&](std::span<const Value> row) -> Expected<void> {
                auto& to = held->rows.emplace_back();
                to.push_back(self);
                for (const auto& v: row) to.push_back(own(v, held->pool));
                return {};
            }));
        }
    }
    r.rows = std::shared_ptr<const std::vector<std::vector<Value>>>(held, &held->rows);
    return r;
}

}
