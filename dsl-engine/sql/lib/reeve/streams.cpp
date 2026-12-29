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

// The machine and streams: where one is read, its end, what an action knows by it.

#include "streams.hpp"

#include "vm_impl.hpp"

#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <format>

namespace memoria::sql::reeve {

namespace {

// As much as one answer can have.
constexpr size_t MostRead = 64 << 20;
constexpr size_t MostMemory = size_t(1) << 30;

class Made final: public StreamSource {
public:
    Made(Val messages, Val result): messages_(std::move(messages)), result_(std::move(result)) {}

    Expected<std::optional<Val>> next(Run& by) override
    {
        const auto& all = messages_.as<ArrayO>().v;
        if (at_ < all.size()) return std::optional(all[at_++]);
        if (result_.is(VT::fn)) { LOGOS_TRY(result_, by.apply(result_, {})); }
        if (result_.is(VT::relation)) { LOGOS_TRY(result_, by.rows(result_)); }
        return std::optional<Val>();
    }
    Val result() override { return std::move(result_); }
    bool unsure() const override { return true; }
    void let_go(Gone& to) noexcept override
    {
        to.take(result_);
        to.take(messages_);
    }

private:
    Val messages_, result_;
    size_t at_{};
};

Error once_more(const Error& e) { return std::move(sql_error_detail_hint(sqlstate(e), sql_message(e), sql_detail(e), sql_hint(e)).error()); }

}

std::unique_ptr<StreamSource> made_stream(Val messages, Val result) { return std::make_unique<Made>(std::move(messages), std::move(result)); }

void StreamO::leave()
{
    if (run) run->ended(*this);
    if (at != At::fresh && at != At::read) return;
    at = At::left;
    from.reset();
}

bool Run::may_wait() const noexcept
{
    return !undoes_ && std::ranges::none_of(handlers_, [](const Handler& h) { return h.pc == 0 && !h.task; })
        && std::ranges::all_of(frames_, [](const Frame& f) { return f.code->fn && f.code->fn->kind != FnKind::fn && f.code->fn->kind != FnKind::on; });
}

Unexpected Run::cannot_wait(std::string_view what) const
{
    const bool block = undoes_ || std::ranges::any_of(handlers_, [](const Handler& h) { return h.pc == 0 && !h.task; });
    return fail("25001", std::format("{} here: a transaction goes on, and it would end", what),
                block ? "do it before or after `transaction { .. }`" : "a function runs in the transaction of its caller: do it in a `task` or an action");
}

Val Run::stream(std::string name, std::unique_ptr<StreamSource> from)
{
    auto* s = new StreamO;
    Val r = Val::of(VT::stream, s);
    s->name = std::move(name);
    s->from = std::move(from);
    s->run = this;
    streams_.insert(s);
    return r;
}

void Run::ended(StreamO& s) noexcept
{
    streams_.erase(&s);
    s.run = nullptr;
}

Run::~Run()
{
    while (!streams_.empty()) (*streams_.begin())->leave();      // those that a closure still holds, itself held by them
    while (!objects_.empty()) (*objects_.begin())->leave();
    std::vector<Val> held;
    while (cells_) {
        auto* c = cells_;
        c->unlink();
        if (within_) c->link(within_->cells_);
        else held.push_back(std::move(c->v));
    }
}

Expected<void> Run::read(StreamO& s)
{
    using At = StreamO::At;
    if (s.at == At::fresh) {
        s.at = At::read;
        return {};
    }
    return fail("55000", std::format("the stream of `{}` {}: it is read once", s.name, s.at == At::read ? "is being read already" : s.at == At::left ? "was left before its end" : "has been read"),
                "`let all = rows(s);` keeps what comes");
}

// The next message, for whoever read() has let in. Between two of them a task's transaction ends, as it does between
// its statements, whether the next one is there or not.
Expected<std::optional<Val>> Run::next_of(StreamO& s)
{
    if (!may_wait()) return cannot_wait(std::format("the stream of `{}` cannot be read", s.name));
    if (ran_) { LOGOS_TRY_VOID(transaction_end(false)); }
    auto x = s.from->next(*this);
    if (x && *x) {
        s.messages++;
        return x;
    }
    if (x) {
        s.at = StreamO::At::ended;
        s.result = s.from->result();
    }
    else {
        s.at = StreamO::At::failed;
        s.error = once_more(x.error());
    }
    if (s.acts && action) {
        action->open--;
        if (x) action->answered = true;
        else if (s.from->unsure()) action->unsure = true;
        if (!x && s.from->wrong() && state_.actors) state_.actors->wrong(x.error());
    }
    s.from.reset();
    ended(s);
    if (trace_ && trace_->writes_steps && !frames_.empty()) {
        const Frame& f = frames_.back();
        step(f, f.pc ? f.code->code[f.pc - 1].pos : 0, "service", s.name,
             x ? std::format("{{\"messages\": {}, \"result\": {}}}", s.messages, brief(s.result)) : std::format("{{\"messages\": {}, \"error\": {}}}", s.messages, json_text(sql_message(x.error()))),
             int64_t(s.messages), microseconds() - s.began);
    }
    return x;
}

Expected<Val> Run::gathered(StreamO& s)
{
    LOGOS_TRY_VOID(read(s));
    auto* a = new ArrayO;
    Val r = Val::of(VT::array, a);
    for (;;) {
        auto x = next_of(s);
        if (!x) {
            s.leave();
            return Unexpected(std::move(x.error()));
        }
        if (!*x) return r;
        a->v.push_back(std::move(**x));
        if (const bool much = s.from->memory > MostMemory; much || s.from->bytes > MostRead) {
            s.leave();
            return fail("54000", std::format("`rows` of the stream of `{}`: more than {} MiB{}", s.name, (much ? MostMemory : MostRead) >> 20, much ? " in memory" : ""), "`for x in s { .. }` takes one at a time");
        }
        LOGOS_TRY_VOID(poll());
    }
}

Expected<Val> Run::result_of(StreamO& s, const std::string& what, size_t args)
{
    using At = StreamO::At;
    if (what != "result") return fail("42883", std::format("a stream has no function `{}`", what), "`s.result()` is what the method gave at the end; `for x in s { .. }` goes through the messages");
    if (args) return fail("42883", std::format("`result` takes no arguments, {} given", args));
    switch (s.at) {
        case At::ended: return s.result;
        case At::failed: return Unexpected(once_more(*s.error));
        case At::left: return fail("55000", std::format("the stream of `{}` was left before its end, and the call was given up: it has no result", s.name));
        default: return fail("55000", std::format("the stream of `{}` has not been read to its end", s.name), "the result comes after the last message: `for x in s { .. }`, then `s.result()`");
    }
}

}
