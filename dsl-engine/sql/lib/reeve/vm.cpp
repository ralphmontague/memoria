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

// Reeve's machine (vm.hpp): the instructions, function calls, errors and `try`, the language's
// own functions. The types are in vm_types.cpp, SQL and the relations in vm_sql.cpp.

#include "vm_impl.hpp"

#include "../analyze/analyze.hpp"

#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <cmath>
#include <format>

namespace memoria::sql::reeve {

Run::Run(Ctx& ctx, Run* within): ctx_(ctx), session_(*ctx.session), state_(state_of(*ctx.session)), within_(within), trace_(state_.trace), depth_(trace_ ? trace_->depth : 0) {}

const Program& Run::hold(std::shared_ptr<const Program> p)
{
    const Program& r = *p;
    if (std::ranges::find(held_, p) == held_.end()) held_.push_back(std::move(p));
    return r;
}

std::vector<Val> Run::take(size_t n)
{
    std::vector<Val> r(std::make_move_iterator(stack_.end() - ptrdiff_t(n)), std::make_move_iterator(stack_.end()));
    stack_.resize(stack_.size() - n);
    return r;
}

Expected<Val> Run::call(std::shared_ptr<const Program> p, int code, std::vector<Val> args)
{
    return nested(hold(std::move(p)), code, std::move(args));
}

// A call from the machine's own code: a loop of its own.
Expected<Val> Run::nested(const Program& p, int code, std::vector<Val> args, std::vector<Val> cells)
{
    if (stack_too_deep()) return stack_depth_error();
    const size_t base = frames_.size(), low = stack_.size(), n = args.size();
    for (auto& a: args) push(std::move(a));
    auto r = enter(p, code, n, std::move(cells));
    if (r) r = trace_ ? loop<true>(base) : loop<false>(base);
    if (!r) {
        stack_.resize(low);
        return Unexpected(std::move(r.error()));
    }
    return take();
}

Expected<void> Run::enter(const Program& p, int code, size_t args, std::vector<Val> cells, size_t below)
{
    const Code& c = p.codes[size_t(code)];
    if (c.fn && c.fn->kind == FnKind::task && !frames_.empty() && !may_wait()) [[unlikely]] return cannot_wait(std::format("the task `{}` cannot be called", c.name));
    if (frames_.size() >= MaxFrames) return fail("54001", std::format("more than {} calls inside one another", MaxFrames), "does a function call itself without an end?");
    LOGOS_TRY_VOID(poll());
    if (args != size_t(c.params)) {
        return fail("42883", std::format("`{}` takes {} argument{}, {} given", c.name, c.params, c.params == 1 ? "" : "s", args),
                    args && args < size_t(c.params) && stack_.back().is(VT::relation) ? std::string(CommaHint) : std::string());
    }
    const size_t base = stack_.size() - args;
    for (size_t i = 0; i < args; i++) {
        if (i < c.quick.size() && c.quick[i] != VT::null) {
            Val& v = stack_[base + i];
            if (c.quick[i] != v.type() || (v.is(VT::integer) && v.int_type() != TypeId::int4)) {
                const Param& a = c.fn->params[i];
                LOGOS_TRY(auto x, as_type(p, std::move(v), a.type, How::call, a.name));
                stack_[base + i] = std::move(x);
            }
        }
        if (c.boxed_param[i]) {
            auto* cell = this->cell();
            cell->v = std::move(stack_[base + i]);
            stack_[base + i] = Val::of(VT::bound, cell);
        }
    }
    stack_.resize(base + size_t(std::max(c.slots, c.params)));
    frames_.push_back({&p, &c, 0, base, base - below, std::move(cells)});
    if (trace_) [[unlikely]] called();
    return {};
}

Expected<void> Run::poll()
{
    if ((++ticks_ & 255) == 0) [[unlikely]] return ctx_.poll_interrupt();
    return {};
}

Expected<Val> Run::apply(const Val& fn, std::vector<Val> args)
{
    const Val held = fn;
    const auto& o = held.as<FnO>();
    return nested(hold(o.program), o.code, std::move(args), o.cells);
}

Expected<Val> Run::attempt(std::shared_ptr<const Program> p, int code, std::vector<Val> args, ActionRun& a)
{
    action = &a;
    Handler h{frames_.size() + 1, stack_.size(), 0};
    h.task = true;
    h.sub = testing ? Handler::wanted : Handler::none;
    h.sent = mark();
    const size_t n = handlers_.size();
    handlers_.push_back(h);
    auto r = call(std::move(p), code, std::move(args));
    if (handlers_.size() > n) handlers_.resize(n);   // it was not entered
    return r;
}

// ---- Errors

namespace {

bool is_state(std::string_view k) noexcept
{
    return k.size() == 5 && k != "57014" && !k.starts_with("00") && std::ranges::all_of(k, [](char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z'); });
}
Val doc_of(std::initializer_list<std::pair<const char*, Val>> fs)
{
    auto* d = new DocO;
    Val r = Val::of(VT::doc, d);
    auto s = std::make_shared<Shape>();
    for (const auto& [n, v]: fs) {
        s->names.emplace_back(n);
        d->v.push_back(v);
    }
    d->shape = std::move(s);
    return r;
}
Val text_or_null(std::string s) { return s.empty() ? Val() : Val::of_text(std::move(s)); }

}

std::string error_kind(const Error& e)
{
    const auto v = error_value(e);
    if (!v) return {};
    const auto& d = v->as<DocO>();
    const int k = d.shape->find("kind");
    return k >= 0 && d.v[size_t(k)].is(VT::text) ? d.v[size_t(k)].text() : std::string();
}

Unexpected raised(std::string_view kind, std::string message, const Val& data, std::string_view hint)
{
    std::string detail;
    if (is_state(kind)) {
        if (!data.null()) {
            if (auto s = show(data)) detail = std::move(*s);
        }
        return sql_error_detail_hint(kind, std::move(message), detail, hint);
    }
    if (auto r = to_json(doc_of({{"kind", Val::of_text(std::string(kind))}, {"data", data}}), detail); !r) return Unexpected(std::move(r.error()));
    return sql_error_detail_hint("P0001", std::move(message), detail, hint);
}

Unexpected raised_there(std::string_view kind, std::string message, const Val& data, std::string detail, std::string_view hint)
{
    std::string json;
    const Val k = Val::of_text(std::string(kind));
    const Val all = detail.empty() ? doc_of({{"kind", k}, {"data", data}}) : doc_of({{"kind", k}, {"data", data}, {"detail", Val::of_text(std::move(detail))}});
    if (auto r = to_json(all, json); !r) return Unexpected(std::move(r.error()));
    return sql_error_detail_hint("P0001", std::move(message), json, hint);
}

Expected<Val> error_value(const Error& e)
{
    std::string kind = sqlstate(e), detail = sql_detail(e);
    Val data;
    if (kind == "P0001" && detail.starts_with("{")) {
        if (auto d = from_json(detail); d && d->is(VT::doc)) {
            const auto& o = d->as<DocO>();
            const int k = o.shape->find("kind"), x = o.shape->find("data");
            if (k >= 0 && x >= 0 && o.v[size_t(k)].is(VT::text)) {
                kind = o.v[size_t(k)].text();
                data = o.v[size_t(x)];
                const int m = o.shape->find("detail");
                std::string there = m >= 0 && o.v[size_t(m)].is(VT::text) ? o.v[size_t(m)].text() : std::string();
                detail = std::move(there);
            }
        }
    }
    return doc_of({{"kind", Val::of_text(std::move(kind))}, {"message", Val::of_text(sql_message(e))}, {"data", std::move(data)},
                   {"detail", text_or_null(std::move(detail))}, {"hint", text_or_null(sql_hint(e))}, {"where", text_or_null(sql_context(e))}});
}

// A handler left, by its end or by an error (`rollback`).
Expected<void> Run::leave(Handler h, bool rollback)
{
    if (h.sub == Handler::begun) return session_.sub_end(h.number, rollback);
    if (testing || (h.pc != 0 && !h.task)) return {};
    if (h.pc == 0 || rollback) return transaction_end(rollback);
    return {};
}

// An error on its way: the functions it leaves get their lines in its CONTEXT, the handlers
// their ends. True: a `try` above `down_to` frames has it.
Expected<bool> Run::caught(Error& e, size_t down_to)
{
    const bool can = has_sqlstate(e) && sqlstate(e) != "57014";
    // One line a function; a recursion's are told once with their number.
    std::vector<std::pair<std::string, size_t>> lines;
    if (trace_) failed(e, can && std::ranges::any_of(handlers_, [&](const Handler& h) { return h.frames > down_to && h.pc != 0; }));
    auto line = [&] {
        const Frame& f = frames_.back();
        if (trace_) place(f);
        const Pos at = f.pc ? f.code->code[f.pc - 1].pos : 0;
        const int n = f.program->line(at);
        if (last_.code == f.code && last_.line == n && !lines.empty()) {
            lines.back().second++;
            return;
        }
        last_ = {f.code, n};
        if (lines.size() < MostLines) lines.emplace_back(std::format("Reeve function {} line {}", name_of(*f.program, *f.code), n), 1);
    };
    auto told = [&] {
        std::string all;
        for (const auto& [l, n]: lines) all += (all.empty() ? "" : "\n") + l + (n > 1 ? std::format(" ({} times)", n) : "");
        if (!all.empty()) e = with_context(std::move(e), all);
        last_ = {};
    };
    while (!handlers_.empty() && handlers_.back().frames > down_to) {
        const Handler h = handlers_.back();
        handlers_.pop_back();
        while (frames_.size() > h.frames) {
            line();
            frames_.pop_back();
        }
        LOGOS_TRY_VOID(leave(h, true));
        back(h.sent);
        if (h.pc == 0 || !can) continue;
        line();
        told();
        if (trace_) trace_->caught();
        stack_.resize(h.stack);
        frames_.back().pc = h.pc;
        LOGOS_TRY(auto v, error_value(e));
        push(std::move(v));
        return true;
    }
    while (frames_.size() > down_to) {
        line();
        frames_.pop_back();
    }
    told();
    return false;
}

// A subtransaction for every open `try` that has none: what is written after it can be undone.
Expected<void> Run::before_write(bool write, std::string_view text)
{
    LOGOS_TRY_VOID(transaction_begin(write, text));
    ran_ = true;
    for (auto& h: handlers_) {
        if (h.sub != Handler::wanted) continue;
        LOGOS_TRY(h.number, session_.sub_begin());
        h.sub = Handler::begun;
    }
    return {};
}

// Before a statement. What a task runs by itself is a transaction of its own; in `transaction { }` and in a function the
// writer is taken by the first statement, so that what is read stays so until it is written.
Expected<void> Run::transaction_begin(bool write, std::string_view text)
{
    if (testing || step_host) return {};
    return session_.pl_begin(write || !between_transactions(), text);
}

// A task's transaction ended, another begun. A test's: its `try`s let go what is "committed".
Expected<void> Run::transaction_end(bool rollback)
{
    if (std::exchange(wrote_, false) && !rollback && action) action->wrote = true;
    if (testing) {
        for (size_t i = handlers_.size(); i-- > 0 && handlers_[i].task;) {
            auto& h = handlers_[i];
            h.sent = mark();
            if (h.sub != Handler::begun) continue;
            LOGOS_TRY_VOID(session_.sub_end(h.number, false));
            h.sub = Handler::wanted;
        }
        return {};
    }
    if (!ran_) return {};
    ran_ = false;
    if (ctx_.stmt_now == INT64_MIN) ctx_.stmt_now = ctx_.now;
    auto r = session_.pl_transaction(rollback, false);
    ctx_.now = INT64_MIN;
    if (!r && sqlstate(r.error()) == "2D000") {
        return fail("2D000", "a task is run where a transaction goes on already", "a task commits its statements: CALL it outside BEGIN .. COMMIT, and not from a function");
    }
    return r;
}

// ---- The loop

template <bool Watched>
Expected<void> Run::loop(size_t down_to)
{
    while (frames_.size() > down_to) {
        Frame& f = frames_.back();
        const Ins& i = f.code->code[f.pc++];
        if constexpr (Watched) {
            if (i.op == Op::store || i.op == Op::store_box || i.op == Op::new_box || i.op == Op::store_cell) set(f, i);
        }
        switch (i.op) {
            case Op::load: push(stack_[f.base + size_t(i.a)]); continue;
            case Op::store:
                stack_[f.base + size_t(i.a)] = std::move(stack_.back());
                stack_.pop_back();
                continue;
            case Op::constant: push(f.program->consts[size_t(i.a)]); continue;
            case Op::null_: stack_.emplace_back(); continue;
            case Op::pop: stack_.pop_back(); continue;
            case Op::jump:
                if (size_t(i.a) >= f.pc || (++ticks_ & 255) != 0) {
                    f.pc = size_t(i.a);
                    continue;
                }
                break;
            case Op::jump_false: {
                const Val& v = stack_.back();
                if (!v.is(VT::boolean) && !v.null()) break;
                const bool yes = v.is(VT::boolean) && v.b();
                stack_.pop_back();
                if (!yes) f.pc = size_t(i.a);
                continue;
            }
            case Op::bin: {
                Val& a = stack_[stack_.size() - 2];
                const Val& b = stack_.back();
                if (!a.is(VT::integer) || !b.is(VT::integer)) break;
                const int64_t x = a.i(), y = b.i();
                const TypeId t = a.int_type() > b.int_type() ? a.int_type() : b.int_type();
                Val r;
                int64_t z = 0;
                switch (BinOp(i.a)) {
                    case BinOp::add: if (__builtin_add_overflow(x, y, &z)) break; r = Val::of_int(z, t); break;
                    case BinOp::sub: if (__builtin_sub_overflow(x, y, &z)) break; r = Val::of_int(z, t); break;
                    case BinOp::mul: if (__builtin_mul_overflow(x, y, &z)) break; r = Val::of_int(z, t); break;
                    case BinOp::div: if (y == 0 || y == -1) break; r = Val::of_int(x / y, t); break;
                    case BinOp::mod: if (y == 0 || y == -1) break; r = Val::of_int(x % y, t); break;
                    case BinOp::eq: r = Val::of(x == y); break;
                    case BinOp::ne: r = Val::of(x != y); break;
                    case BinOp::lt: r = Val::of(x < y); break;
                    case BinOp::le: r = Val::of(x <= y); break;
                    case BinOp::gt: r = Val::of(x > y); break;
                    case BinOp::ge: r = Val::of(x >= y); break;
                    case BinOp::cat: break;
                }
                if (r.null() || (r.is(VT::integer) && t != TypeId::int8 && r.i() != int64_t(t == TypeId::int2 ? int16_t(r.i()) : int32_t(r.i())))) break;
                a = std::move(r);
                stack_.pop_back();
                continue;
            }
            default: break;
        }
        auto r = step(f, i);
        if (r) [[likely]] continue;
        Error e = std::move(r.error());
        LOGOS_TRY(const bool goes_on, caught(e, down_to));
        if (!goes_on) return Unexpected(std::move(e));
    }
    return {};
}

Expected<bool> Run::truth(const Val& v)
{
    if (v.null()) return false;
    if (v.is(VT::boolean)) return v.b();
    return fail("42804", std::format("a condition is a bool, and here is {}", kind_of(v)),
                v.is(VT::relation) ? "`exists(q)` tells whether a query has rows" : v.is(VT::array) || v.is(VT::text) ? "compare its length: `len(x) > 0`" : "compare it with something: `x != 0`, `x != null`");
}

// What does not fit in the loop's fast ways. The frame is not to be used after a call.
Expected<void> Run::step(Frame& f, const Ins& i)
{
    const Program& p = *f.program;
    auto cell = [&](int slot) -> Val& { return stack_[f.base + size_t(slot)].as<Cell>().v; };
    auto boxed = [this](Val v) {
        auto* c = this->cell();
        c->v = std::move(v);
        return Val::of(VT::bound, c);
    };
    switch (i.op) {
        case Op::null_: push({}); return {};
        case Op::constant: push(p.consts[size_t(i.a)]); return {};
        case Op::load: push(stack_[f.base + size_t(i.a)]); return {};
        case Op::store: stack_[f.base + size_t(i.a)] = take(); return {};
        case Op::load_box: push(cell(i.a)); return {};
        case Op::store_box: {
            Val v = take();
            cell(i.a) = std::move(v);
            return {};
        }
        case Op::new_box: {
            Val v = take();
            stack_[f.base + size_t(i.a)] = boxed(std::move(v));
            return {};
        }
        case Op::load_cell: push(f.cells[size_t(i.a)].as<Cell>().v); return {};
        case Op::store_cell: f.cells[size_t(i.a)].as<Cell>().v = take(); return {};
        case Op::pop: stack_.pop_back(); return {};
        case Op::dup: push(stack_.back()); return {};
        case Op::jump:
            f.pc = size_t(i.a);
            return ctx_.poll_interrupt();
        case Op::jump_false: {
            LOGOS_TRY(const bool yes, truth(stack_.back()));
            stack_.pop_back();
            if (!yes) f.pc = size_t(i.a);
            return {};
        }
        case Op::and_jump: case Op::or_jump: {
            const Val& v = stack_.back();
            if (!v.null()) { LOGOS_TRY_VOID(truth(v)); }
            if (v.is(VT::boolean) && v.b() == (i.op == Op::or_jump)) f.pc = size_t(i.a);
            return {};
        }
        case Op::and_: case Op::or_: {
            const Val b = take(), a = take();
            if (!b.null()) { LOGOS_TRY_VOID(truth(b)); }
            const bool decides = i.op == Op::or_;
            if (b.is(VT::boolean) && b.b() == decides) push(b);
            else push(a.null() ? a : b);
            return {};
        }
        case Op::not_: {
            const Val v = take();
            if (v.null()) {
                push({});
                return {};
            }
            LOGOS_TRY(const bool b, truth(v));
            push(Val::of(!b));
            return {};
        }
        case Op::neg: {
            const Val v = take();
            LOGOS_TRY(auto r, negated(v));
            push(std::move(r));
            return {};
        }
        case Op::bin: {
            const Val b = take(), a = take();
            LOGOS_TRY(auto r, binary(BinOp(i.a), a, b));
            push(std::move(r));
            return {};
        }
        case Op::field: {
            const Val v = take();
            LOGOS_TRY(auto r, field(v, p.strings[size_t(i.a)], i.b != 0));
            push(std::move(r));
            return {};
        }
        case Op::index: {
            const Val k = take(), a = take();
            LOGOS_TRY(auto r, index(a, k));
            push(std::move(r));
            return {};
        }
        case Op::slice: {
            Val hi = i.b & 2 ? take() : Val(), lo = i.b & 1 ? take() : Val();
            const Val a = take();
            LOGOS_TRY(auto r, slice(a, i.b & 1 ? &lo : nullptr, i.b & 2 ? &hi : nullptr));
            push(std::move(r));
            return {};
        }
        case Op::doc: case Op::array: {
            LOGOS_TRY(auto r, make(p.makes[size_t(i.a)], i.op == Op::doc));
            push(std::move(r));
            return {};
        }
        case Op::text: {
            const auto vs = take(size_t(i.b));
            const auto& parts = p.texts[size_t(i.a)];
            std::string s = parts[0];
            for (size_t k = 0; k < vs.size(); k++) {
                LOGOS_TRY(auto t, show(vs[k]));
                s += t;
                s += parts[k + 1];
            }
            push(Val::of_text(std::move(s)));
            return {};
        }
        case Op::call: {
            const Val fn = stack_[stack_.size() - size_t(i.a) - 1];
            if (!fn.is(VT::fn)) return fail("42809", std::format("{} is no function", kind_of(fn)));
            const auto& o = fn.as<FnO>();
            return enter(hold(o.program), o.code, size_t(i.a), o.cells, 1);
        }
        case Op::call_fn: return enter(p, i.a, size_t(i.b));
        case Op::call_sql: {
            const auto args = take(size_t(i.b));
            std::string text = "select " + p.strings[size_t(i.a)] + "(";
            for (size_t k = 0; k < args.size(); k++) text += std::format("{}${}", k ? ", " : "", k + 1);
            const bool own = !pg_builtin_function_named(p.strings[size_t(i.a)]);   // nobody knows what it does
            const bool reads = step_host && step_host->reading;
            if (own) wrote_ = true;
            LOGOS_TRY_VOID(before_write(own, text));
            LOGOS_TRY(auto r, scalar_sql(text + ")", args, reads));
            push(std::move(r));
            return {};
        }
        case Op::call_module: {
            const Ins& n = f.code->code[f.pc++];
            const FnKind k = f.code->fn ? f.code->fn->kind : FnKind::fn;
            return call_module(p.strings[size_t(i.a)], p.strings[size_t(n.a)], size_t(i.b), k == FnKind::task || k == FnKind::action || k == FnKind::test);
        }
        case Op::builtin: {
            LOGOS_TRY(auto r, builtin(BI(i.a), take(size_t(i.b))));
            push(std::move(r));
            return {};
        }
        case Op::method: {   // a function in a document's field
            const Val of = stack_[stack_.size() - size_t(i.b) - 1];
            const auto& name = p.strings[size_t(i.a)];
            if (of.is(VT::stream)) {
                LOGOS_TRY(auto r, result_of(of.as<StreamO>(), name, size_t(i.b)));
                stack_.pop_back();
                push(std::move(r));
                return {};
            }
            if (of.is(VT::object)) {
                auto args = take(size_t(i.b));
                stack_.pop_back();
                return service_step(i, of.as<ObjectO>().service, of, name, std::move(args));
            }
            Val fn;
            if (of.is(VT::doc) || of.is(VT::draft)) { LOGOS_TRY(fn, field(of, name, true)); }
            if (!fn.is(VT::fn)) {
                return fail("42883", std::format("{} has no function `{}`", kind_of(of), name), std::format("a function is called with its value inside: `{}(x)`", name));
            }
            const auto& o = fn.as<FnO>();
            return enter(hold(o.program), o.code, size_t(i.b), o.cells, 1);
        }
        case Op::closure: {
            auto* o = new FnO;
            Val r = Val::of(VT::fn, o);
            o->program = p.shared_from_this();
            o->code = i.a;
            for (int c: p.codes[size_t(i.a)].cells) o->cells.push_back(c >= 0 ? stack_[f.base + size_t(c)] : f.cells[size_t(~c)]);
            push(std::move(r));
            return {};
        }
        case Op::ret: {
            Val v = take();
            if (f.code->fn && f.code->fn->ret.given()) {
                if (f.code->fn->ret.elem && v.is(VT::relation)) { LOGOS_TRY(v, rows(v)); }
                LOGOS_TRY(v, as_type(p, std::move(v), f.code->fn->ret, How::call, "the result"));
            }
            while (!handlers_.empty() && handlers_.back().frames == frames_.size()) {
                const Handler h = handlers_.back();
                handlers_.pop_back();
                LOGOS_TRY_VOID(leave(h, false));
            }
            if (trace_) step(f, i.pos, "return", {}, brief(v), -1, microseconds() - f.began);
            stack_.resize(f.below);
            frames_.pop_back();
            push(std::move(v));
            return {};
        }
        case Op::iter: {
            LOGOS_TRY(auto it, iterator(take()));
            push(std::move(it));
            return {};
        }
        case Op::range: {
            // `lo..` has one bound: the compiler gave no other.
            auto* it = new Iter(state_);
            Val r = Val::of(VT::bound, it);
            it->k = Iter::range;
            it->hi = INT64_MAX;
            auto whole = [&](const Val& v, int64_t& to) -> Expected<void> {
                if (!v.is(VT::integer)) return fail("42804", std::format("a range goes from an int to an int, and here is {}", kind_of(v)));
                to = v.i();
                if (v.int_type() == TypeId::int8) it->t = TypeId::int8;
                return {};
            };
            if (i.a) { LOGOS_TRY_VOID(whole(take(), it->hi)); }
            LOGOS_TRY_VOID(whole(take(), it->i));
            it->lo = it->i;
            push(std::move(r));
            return {};
        }
        case Op::next: {
            const Val it = stack_.back();
            LOGOS_TRY(const bool more, next(it.as<Iter>(), i.b != 0));
            if (!more) {
                stack_.pop_back();
                frames_.back().pc = size_t(i.a);      // `f` may have moved: a stub's stream ran
            }
            return {};
        }
        case Op::append: {
            Val v = take();
            stack_[stack_.size() - 2].as<ArrayO>().v.push_back(std::move(v));
            return {};
        }
        case Op::try_: {
            Handler h{frames_.size(), stack_.size(), size_t(i.a)};
            h.task = i.b != 0;
            if (!h.task || testing) h.sub = Handler::wanted;
            h.sent = mark();
            handlers_.push_back(h);
            return {};
        }
        case Op::begin: {
            LOGOS_TRY_VOID(transaction_end(false));
            Handler h{frames_.size(), stack_.size(), 0};
            h.sent = mark();
            handlers_.push_back(h);
            return {};
        }
        case Op::end_try: case Op::end: {
            const Handler h = handlers_.back();
            handlers_.pop_back();
            return leave(h, false);
        }
        case Op::commit: return transaction_end(false);
        case Op::sql: {
            LOGOS_TRY(auto r, sql(f, *p.pieces[size_t(i.a)]));
            push(std::move(r));
            return {};
        }
        case Op::rules: {
            LOGOS_TRY(auto r, ruleset(p, i.a, take(size_t(i.b))));
            push(std::move(r));
            return {};
        }
        case Op::as_: {
            LOGOS_TRY(auto r, as_type(p, take(), *p.types[size_t(i.a)], How::cast, {}));
            push(std::move(r));
            return {};
        }
        case Op::match: {
            const Val v = stack_.back();
            LOGOS_TRY(const bool fits, matches(*p.patterns[size_t(i.a)], v, f));
            if (!fits) f.pc = size_t(i.b);
            return {};
        }
        case Op::no_match: {
            const Val v = take();
            return raised("no_match", "no arm of `match` fits", v, "an arm `other => { .. }` takes everything");
        }
        case Op::push: {
            Val to = take(), x = take();
            if (!to.is(VT::array)) return fail("42809", std::format("`push` lengthens an array, and here is {}", kind_of(to)));
            if (to.obj()->refs > 1) {   // somebody else has it: arrays do not change
                auto* o = new ArrayO;
                o->v = to.as<ArrayO>().v;
                to = Val::of(VT::array, o);
            }
            to.as<ArrayO>().rows = nullptr;
            to.as<ArrayO>().v.push_back(std::move(x));
            push(std::move(to));
            return {};
        }
        case Op::set_field: {
            Val d = take(), x = take();
            const auto& name = p.strings[size_t(i.a)];
            if (!d.is(VT::draft)) {
                return fail("42809", std::format("{} does not change", kind_of(d)), std::format("`@{{..$x, {}: ..}}` makes another document; `draft(x)` gives one that changes", name));
            }
            auto& o = d.as<DocO>();
            if (const int k = o.shape->find(name); k >= 0) o.v[size_t(k)] = std::move(x);
            else {
                if (o.shape.use_count() > 1) o.shape = std::make_shared<Shape>(Shape{o.shape->names, {}});
                const_cast<Shape&>(*o.shape).names.push_back(name);
                o.v.push_back(std::move(x));
            }
            return {};
        }
        case Op::module_const: {
            LOGOS_TRY(auto v, constant(p, i.a));
            push(std::move(v));
            return {};
        }
        case Op::foreign_const: {
            const auto &m = p.strings[size_t(i.a)], &n = p.strings[size_t(i.b)];
            LOGOS_TRY(auto q, module_named(ctx_, m));
            const Program& o = hold(std::move(q));
            LOGOS_TRY_VOID(session_.open_function(m, {}));      // the module's right alone
            for (size_t k = 0; k < o.module->consts.size(); k++) {
                const Fn& c = *o.module->consts[k];
                if (c.name != n) continue;
                if (!c.pub) return fail("42501", std::format("`{}` is closed in the module `{}`", n, m), std::format("`pub const {} = ..;` opens it", n));
                LOGOS_TRY(auto v, constant(o, int(k)));
                push(std::move(v));
                return {};
            }
            return fail("42704", std::format("the module `{}` has no constant `{}`", m, n));
        }
        default: return actor_step(f, i);
    }
}

Expected<Val> Run::constant(const Program& p, int no)
{
    if (auto it = consts_.find({&p, no}); it != consts_.end()) return it->second;
    LOGOS_TRY(auto v, nested(p, p.const_codes[size_t(no)], {}));
    consts_.emplace(std::pair(&p, no), v);
    return v;
}

// `m.f(..)`: a function, a task or a set of rules of another module.
Expected<void> Run::call_module(const std::string& module, const std::string& name, size_t args, bool task)
{
    LOGOS_TRY(auto q, module_named(ctx_, module));
    const Program& p = hold(std::move(q));
    std::vector<std::string> open;
    auto closed = [&]() { return fail("42501", std::format("`{}` is closed in the module `{}`", name, module), "`pub` before it opens it"); };
    for (size_t i = 0; i < p.module->fns.size(); i++) {
        const Fn& f = *p.module->fns[i];
        if (f.actor >= 0) continue;
        if (f.pub) open.push_back(f.name);
        if (f.name != name) continue;
        if (!f.pub) return closed();
        if (f.kind == FnKind::task && !task) return fail("2D000", std::format("`{}.{}` is a task, and a function does not start one", module, name), "a task is started by a client (CALL), an action or a task");
        LOGOS_TRY(const auto is, session_.open_function(module, name));
        if (!is || !has_settings(*is)) return enter(p, int(i), args);
        LOGOS_TRY_VOID(settings_fit(*is));
        auto given = take(args);
        Val v;
        LOGOS_TRY_VOID(session_.with_settings(*is, [&]() -> Expected<void> {
            LOGOS_TRY(v, nested(p, int(i), std::move(given)));
            if (v.is(VT::relation)) { LOGOS_TRY(v, rows(v)); }      // read with the function's rights, not later with the caller's
            return {};
        }));
        push(std::move(v));
        return {};
    }
    for (size_t i = 0; i < p.module->rules.size(); i++) {
        const Rules& r = p.module->rules[i];
        if (r.pub) open.push_back(r.name);
        if (r.name != name) continue;
        if (!r.pub) return closed();
        LOGOS_TRY_VOID(session_.open_function(module, name));
        LOGOS_TRY(auto v, ruleset(p, int(i), take(args)));
        push(std::move(v));
        return {};
    }
    const auto near = nearest(name, open);
    return fail("42883", std::format("the module `{}` has no function `{}`", module, name), near.empty() ? std::string() : std::format("is `{}` meant?", near));
}

// ---- Patterns

void Run::bind(const Var& v, Val x, Frame& f)
{
    if (v.boxed) {
        auto* c = this->cell();
        c->v = std::move(x);
        x = Val::of(VT::bound, c);
    }
    if (trace_ && !v.name.empty()) step(f, v.pos, "set", v.name, brief(v.boxed ? x.as<Cell>().v : x));
    stack_[f.base + size_t(v.slot)] = std::move(x);
}

Expected<bool> Run::matches(const Pattern& p, const Val& v, Frame& f)
{
    switch (p.k) {
        case PK::any: return true;
        case PK::bind: bind(*p.var, v, f); return true;
        case PK::literal: {
            const Expr& e = p.literal->k == EK::neg ? *p.literal->a : *p.literal;
            const bool minus = p.literal->k == EK::neg;
            switch (e.k) {
                case EK::null_: return v.null();
                case EK::bool_: return v.is(VT::boolean) && v.b() == e.b;
                case EK::int_: {
                    const int64_t i = minus ? -e.i : e.i;
                    if (v.is(VT::integer)) return v.i() == i;
                    return equal(v, Val::of_int(i, TypeId::int8));
                }
                case EK::str: return v.is(VT::text) ? Expected<bool>(v.text() == e.parts[0]) : equal(v, Val::of_text(e.parts[0]));
                case EK::num: {
                    TextPool pool;
                    LOGOS_TRY(auto x, parse_value((minus ? "-" : "") + e.text, SqlType{TypeId::numeric}, pool));
                    return equal(v, scalar(x, SqlType{TypeId::numeric}));
                }
                default: return fail("XX000", "a pattern's literal is none");
            }
        }
        case PK::doc: {
            if (!v.is(VT::doc) && !v.is(VT::draft)) return false;
            const auto& d = v.as<DocO>();
            if (!p.rest && d.v.size() != p.fields.size()) return false;
            for (const auto& [name, q]: p.fields) {
                const int k = d.shape->find(name);
                if (k < 0) return false;
                LOGOS_TRY(const bool fits, matches(*q, d.v[size_t(k)], f));
                if (!fits) return false;
            }
            if (p.var) {
                auto* o = new DocO;
                Val rest = Val::of(VT::doc, o);
                auto s = std::make_shared<Shape>();
                for (size_t k = 0; k < d.v.size(); k++) {
                    if (std::ranges::any_of(p.fields, [&](const auto& x) { return x.first == d.shape->names[k]; })) continue;
                    s->names.push_back(d.shape->names[k]);
                    o->v.push_back(d.v[k]);
                }
                o->shape = std::move(s);
                bind(*p.var, std::move(rest), f);
            }
            return true;
        }
        case PK::array: {
            if (!v.is(VT::array)) return false;
            const auto& a = v.as<ArrayO>();
            if (p.rest ? a.v.size() < p.fields.size() : a.v.size() != p.fields.size()) return false;
            for (size_t k = 0; k < p.fields.size(); k++) {
                LOGOS_TRY(const bool fits, matches(*p.fields[k].second, a.v[k], f));
                if (!fits) return false;
            }
            if (p.var) {
                auto* o = new ArrayO;
                Val rest = Val::of(VT::array, o);
                o->v.assign(a.v.begin() + ptrdiff_t(p.fields.size()), a.v.end());
                bind(*p.var, std::move(rest), f);
            }
            return true;
        }
    }
    return false;
}

// ---- Documents and arrays

Expected<Val> Run::field(const Val& v, const std::string& name, bool optional)
{
    switch (v.type()) {
        case VT::doc: case VT::draft: {
            const auto& d = v.as<DocO>();
            const int k = d.shape->find(name);
            if (k >= 0) return d.v[size_t(k)];
            if (optional) return Val();
            const auto near = nearest(name, d.shape->names);
            std::string has;
            for (size_t i = 0; i < d.shape->names.size() && i < 12; i++) has += (i ? ", " : "") + d.shape->names[i];
            return fail("42703", std::format("the document has no field `{}`", name),
                        near.empty() ? std::format("it has {}; `.{}?` gives null instead", has.empty() ? "none" : has, name) : std::format("is `{}` meant?", near));
        }
        case VT::null:
            if (optional) return Val();
            return fail("22004", std::format("null has no field `{}`", name), std::format("look first whether it is null, or write `.{}?`", name));
        case VT::ruleset: {
            const auto& r = v.as<RulesetO>();
            const auto& read = r.program->rules[size_t(r.rules)];
            const int k = read.find(name);
            if (k < 0) {
                std::vector<std::string> all;
                std::string has;
                for (const auto& d: read.derived) {
                    all.push_back(d.name);
                    has += (has.empty() ? "" : ", ") + d.name;
                }
                const auto near = nearest(name, all);
                return fail("42P01", std::format("the rules derive no `{}`", name), near.empty() ? "they derive " + has : std::format("is `{}` meant?", near));
            }
            auto* o = new RelationO;
            o->program = r.program;
            o->rules = v;
            o->derived = k;
            return Val::of(VT::relation, o);
        }
        case VT::relation: return fail("42809", std::format("a relation has no field `{}`", name), "`row(q)` is its one row, `value(q)` its one value, `for r in q` goes through them");
        case VT::array: return fail("42809", std::format("an array has no field `{}`", name), std::format("take an element, `list[0].{}`, or `@[x.{} for x in list]`", name, name));
        default: return fail("42809", std::format("{} has no field `{}`", kind_of(v), name));
    }
}

Expected<Val> Run::index(const Val& a, const Val& i)
{
    if (a.is(VT::doc) || a.is(VT::draft)) {
        if (i.is(VT::text)) return field(a, i.text(), false);
        return fail("42804", std::format("a document's field is named by a text, not by {}", kind_of(i)));
    }
    if (a.is(VT::array)) {
        const auto& v = a.as<ArrayO>().v;
        if (!i.is(VT::integer)) return fail("42804", std::format("an array's element is told by an int, and here is {}", kind_of(i)));
        if (i.i() < 0 || i.i() >= int64_t(v.size())) {
            return fail("2202E", std::format("there is no element {} in an array of {}", i.i(), v.size()), i.i() < 0 ? "the last one is `list[len(list) - 1]`" : "the first one is 0");
        }
        return v[size_t(i.i())];
    }
    if (a.null()) return fail("22004", "null has no elements");
    return fail("42809", std::format("{} has no elements", kind_of(a)), a.is(VT::text) ? "a part of a text is `substr(t, from, count)`, from 1" : a.is(VT::relation) ? "`rows(q)[0]`, or `row(q)`" : "");
}

Expected<Val> Run::slice(const Val& a, const Val* lo, const Val* hi)
{
    if (!a.is(VT::array)) return fail("42809", std::format("a part is taken of an array, and here is {}", kind_of(a)), a.is(VT::text) ? "a part of a text is `substr(t, from, count)`, from 1" : "");
    const auto& v = a.as<ArrayO>();
    int64_t from = 0, to = int64_t(v.v.size());
    for (auto [x, at]: {std::pair{lo, &from}, std::pair{hi, &to}}) {
        if (!x) continue;
        if (!x->is(VT::integer)) return fail("42804", std::format("a part's bounds are ints, and here is {}", kind_of(*x)));
        *at = std::clamp<int64_t>(x->i(), 0, int64_t(v.v.size()));
    }
    auto* o = new ArrayO;
    Val r = Val::of(VT::array, o);
    o->rows = v.rows;
    o->elem = v.elem;
    if (from < to) o->v.assign(v.v.begin() + from, v.v.begin() + to);
    return r;
}

Expected<Val> Run::make(const Make& m, bool doc)
{
    auto vs = take(m.one.size());
    if (!doc) {
        auto* o = new ArrayO;
        Val r = Val::of(VT::array, o);
        for (size_t i = 0; i < vs.size(); i++) {
            if (m.one[i]) {
                o->v.push_back(std::move(vs[i]));
                continue;
            }
            if (vs[i].is(VT::relation)) { LOGOS_TRY(vs[i], rows(vs[i])); }
            if (!vs[i].is(VT::array)) return fail("42804", std::format("`..` in an array takes the elements of another one, and here is {}", kind_of(vs[i])));
            const auto& x = vs[i].as<ArrayO>().v;
            o->v.insert(o->v.end(), x.begin(), x.end());
        }
        return r;
    }
    auto* o = new DocO;
    Val r = Val::of(VT::doc, o);
    if (m.shape) {
        o->shape = m.shape;
        o->v = std::move(vs);
        return r;
    }
    auto s = std::make_shared<Shape>();
    auto put = [&](const std::string& n, Val v) {
        if (const int k = s->find(n); k >= 0) o->v[size_t(k)] = std::move(v);
        else {
            s->names.push_back(n);
            o->v.push_back(std::move(v));
        }
    };
    for (size_t i = 0; i < vs.size(); i++) {
        if (m.one[i]) put(m.keys[i], std::move(vs[i]));
        else if (vs[i].is(VT::doc) || vs[i].is(VT::draft)) {
            const auto& d = vs[i].as<DocO>();
            for (size_t k = 0; k < d.v.size(); k++) put(d.shape->names[k], d.v[k]);
        }
        else if (!vs[i].null()) return fail("42804", std::format("`..` in a document takes the fields of another one, and here is {}", kind_of(vs[i])));
    }
    o->shape = std::move(s);
    return r;
}

// ---- Sequences

Expected<Val> Run::iterator(Val of)
{
    if (of.is(VT::relation)) return open(of, 0);
    if (of.is(VT::stream)) { LOGOS_TRY_VOID(read(of.as<StreamO>())); }
    auto* it = new Iter(state_);
    Val r = Val::of(VT::bound, it);
    if (of.is(VT::array)) it->k = Iter::list;
    else if (of.is(VT::stream)) it->k = Iter::stream;
    else if (of.is(VT::doc) || of.is(VT::draft)) it->k = Iter::doc;
    else {
        return fail("42809", std::format("`for` goes through an array, a query or a document, and here is {}", kind_of(of)),
                    of.is(VT::integer) ? "`for i in 0..n` counts" : of.is(VT::ruleset) ? "take one of its relations: `routes(q).reach`" : "");
    }
    it->of = std::move(of);
    return r;
}

Expected<bool> Run::next(Iter& it, bool two)
{
    LOGOS_TRY_VOID(poll());
    const int64_t i = it.i;
    switch (it.k) {
        case Iter::range:
            if (i >= it.hi) return false;
            if (two) push(Val::of_int(i - it.lo));
            push(i > INT32_MAX || i < INT32_MIN ? Val::of_int(i, TypeId::int8) : Val::of_int(i, it.t));
            break;
        case Iter::list: {
            const auto& v = it.of.as<ArrayO>().v;
            if (i >= int64_t(v.size())) return false;
            if (two) push(Val::of_int(i));
            push(v[size_t(i)]);
            break;
        }
        case Iter::doc: {
            const auto& d = it.of.as<DocO>();
            if (i >= int64_t(d.v.size())) return false;
            push(Val::of_text(d.shape->names[size_t(i)]));
            if (two) push(d.v[size_t(i)]);
            break;
        }
        case Iter::rows: {
            if (i >= int64_t(it.r.rows.size())) return false;
            LOGOS_TRY(auto row, it.row(size_t(i)));
            if (two) push(Val::of_int(i));
            push(std::move(row));
            break;
        }
        case Iter::stream: {
            LOGOS_TRY(auto x, next_of(it.of.as<StreamO>()));
            if (!x) return false;
            if (two) push(Val::of_int(i));
            push(std::move(*x));
            break;
        }
    }
    it.i++;
    return true;
}

Expected<Val> Run::Iter::row(size_t i) const
{
    auto* d = new DocO;
    Val v = Val::of(VT::doc, d);
    d->shape = shape;
    d->v.reserve(shape->names.size());
    for (size_t c = 0; c < shape->names.size(); c++) {
        LOGOS_TRY(auto x, from_sql(r.rows.cell(i, c), shape->types[c]));
        d->v.push_back(std::move(x));
    }
    return v;
}

// ---- Operators

Expected<Val> Run::negated(const Val& v)
{
    if (v.null()) return Val();
    if (v.is(VT::integer) && v.i() != INT64_MIN) return Val::of_literal(-v.i());
    if (v.is(VT::real)) return Val::of(-v.d());
    return scalar_sql("select - $1", {&v, 1});
}

namespace {

bool is_numeric(const Val& v) noexcept { return v.is(VT::scalar) && v.as<ScalarO>().type.id == TypeId::numeric; }

}

Expected<Val> Run::binary(BinOp op, const Val& a, const Val& b)
{
    if (op == BinOp::eq || op == BinOp::ne) {
        LOGOS_TRY(const bool same, equal(a, b, [this] { return ctx_.poll_interrupt(); }));
        return Val::of(same == (op == BinOp::eq));
    }
    if (a.null() || b.null()) return Val();
    if (op == BinOp::cat) {
        if (a.is(VT::array) && b.is(VT::array)) {
            auto* o = new ArrayO;
            Val r = Val::of(VT::array, o);
            const auto& y = b.as<ArrayO>().v;
            if ((a.as<ArrayO>().v.size() + y.size()) * sizeof(Val) > MaxValueBytes) return too_long();
            o->v = a.as<ArrayO>().v;
            o->v.insert(o->v.end(), y.begin(), y.end());
            return r;
        }
        if (a.is(VT::text) || b.is(VT::text)) {
            LOGOS_TRY(auto x, show(a));
            LOGOS_TRY(auto y, show(b));
            if (x.size() + y.size() > MaxValueBytes) return too_long();
            return Val::of_text(x + y);
        }
        return fail("42883", std::format("`||` joins texts or arrays, and here are {} and {}", kind_of(a), kind_of(b)), a.is(VT::doc) ? "documents are joined by `@{..$a, ..$b}`" : "");
    }
    auto told = [&](int c) {
        switch (op) {
            case BinOp::lt: return Val::of(c < 0);
            case BinOp::le: return Val::of(c <= 0);
            case BinOp::gt: return Val::of(c > 0);
            default: return Val::of(c >= 0);
        }
    };
    const bool orders = op == BinOp::lt || op == BinOp::le || op == BinOp::gt || op == BinOp::ge;
    if (a.is(VT::text) && b.is(VT::text) && orders) return told(a.text().compare(b.text()));
    const bool na = a.is(VT::integer) || is_numeric(a), nb = b.is(VT::integer) || is_numeric(b);
    if (na && nb && (is_numeric(a) || is_numeric(b))) {
        TextPool pool;
        auto num = [&](const Val& v) -> Expected<Numeric> {
            if (is_numeric(v)) return v.as<ScalarO>().v.n;
            LOGOS_TRY(auto x, cast(Value::of_int(TypeId::int8, v.i()), SqlType{TypeId::numeric}, pool));
            return x.n;
        };
        LOGOS_TRY(const Numeric x, num(a));
        LOGOS_TRY(const Numeric y, num(b));
        if (orders) return told(sql::compare(x, y));
        LOGOS_TRY(const Numeric z, op == BinOp::add ? sql::add(x, y, pool) : op == BinOp::sub ? sql::sub(x, y, pool) : op == BinOp::mul ? sql::mul(x, y, pool)
                                   : op == BinOp::div ? sql::div(x, y, pool) : sql::mod(x, y, pool));
        return reeve::scalar(Value::of_numeric(z), SqlType{TypeId::numeric});
    }
    if (a.is(VT::real) && b.is(VT::real) && orders && !std::isnan(a.d()) && !std::isnan(b.d())) return told(a.d() < b.d() ? -1 : a.d() > b.d());
    if (a.is(VT::doc) || a.is(VT::array) || a.is(VT::draft) || a.is(VT::relation) || b.is(VT::doc) || b.is(VT::array) || b.is(VT::draft) || b.is(VT::relation)) {
        return fail("42883", std::format("`{}` is not between {} and {}", op_text(op), kind_of(a), kind_of(b)), a.is(VT::relation) || b.is(VT::relation) ? "a query's one value is `value(q)`" : "");
    }
    if (op == BinOp::add && a.is(VT::text) && b.is(VT::text)) return fail("42883", "`+` adds numbers", "texts are joined by `||`, or \"${a}${b}\"");
    const Val two[] = {a, b};
    auto r = scalar_sql(std::format("select $1 {} $2", op_text(op)), two);
    if (!r && sqlstate(r.error()) == "42883") {
        return fail("42883", std::format("`{}` is not between {} and {}", op_text(op), kind_of(a), kind_of(b)), a.is(VT::text) || b.is(VT::text) ? "make a value of the text: `t as int`" : "");
    }
    return r;
}

Expected<Val> Run::aggregate(BI b, const std::vector<Val>& of)
{
    if (b == BI::sum) {
        Val s = Val::of_int(0);
        for (const auto& x: of) {
            if (x.null()) continue;
            if (s.is(VT::integer) && x.is(VT::integer)) {
                int64_t z = 0;
                if (!__builtin_add_overflow(s.i(), x.i(), &z)) {
                    s = Val::of_literal(z);
                    continue;
                }
            }
            LOGOS_TRY(s, binary(BinOp::add, s.is(VT::integer) && s.i() == 0 && !x.is(VT::integer) ? Val() : s, x));
            if (s.null()) s = x;   // the first one that is no int
        }
        return s;
    }
    Val best;
    for (const auto& x: of) {
        if (x.null()) continue;
        if (best.null()) {
            best = x;
            continue;
        }
        LOGOS_TRY(auto less, binary(b == BI::min ? BinOp::lt : BinOp::gt, x, best));
        if (less.is(VT::boolean) && less.b()) best = x;
    }
    return best;
}

// ---- The language's own functions

Expected<Val> Run::builtin(BI b, std::vector<Val> a)
{
    auto wrong = [&](std::string_view name, std::string_view takes, std::string_view hint = {}) {
        return fail("42804", std::format("`{}` takes {}, and here is {}", name, takes, kind_of(a[0])), hint);
    };
    switch (b) {
        case BI::now: return scalar_sql("select now()", {});
        case BI::random:
            if (step_host) return fail("0A000", "`random()` is not known in a step: a replay would go another way", "use `next_id()`, or an action");
            return scalar_sql("select random()", {});
        case BI::interval: return scalar_sql("select cast($1 as interval)", a);
        case BI::len:
            if (a[0].is(VT::array)) return Val::of_int(int64_t(a[0].as<ArrayO>().v.size()));
            if (a[0].is(VT::doc) || a[0].is(VT::draft)) return Val::of_int(int64_t(a[0].as<DocO>().v.size()));
            if (a[0].is(VT::text)) return Val::of_int(std::ranges::count_if(a[0].text(), [](char c) { return (c & 0xC0) != 0x80; }));
            return wrong("len", "an array, a text or a document", a[0].is(VT::relation) ? "a query's rows are counted by `count(q)`" : a[0].is(VT::stream) ? StreamHint : "");
        case BI::coalesce:
            for (auto& x: a) if (!x.null()) return std::move(x);
            return Val();
        case BI::rows: case BI::keep: return rows(a[0]);
        case BI::row: case BI::value: {
            const char* name = b == BI::row ? "row" : "value";
            Val it;
            size_t n = 0;
            Val one;
            if (a[0].is(VT::array)) {
                n = a[0].as<ArrayO>().v.size();
                if (n) one = a[0].as<ArrayO>().v[0];
            }
            else if (a[0].is(VT::relation)) {
                LOGOS_TRY(it, open(a[0], 2));
                auto& i = it.as<Iter>();
                n = i.r.rows.size();
                if (b == BI::value && i.shape->names.size() != 1) {
                    return fail("42601", std::format("`value` wants one column, and the query has {}", i.shape->names.size()), "`row(q)` is the row as a document");
                }
                if (n) { LOGOS_TRY(one, i.row(0)); }
            }
            else return wrong(name, "a query");
            if (n > 1) return fail("21000", std::format("`{}` wants one row, and there are more", name), "`rows(q)` is all of them; `limit 1` in the query takes one");
            if (!n || b == BI::row) return one;
            if (!one.is(VT::doc) || one.as<DocO>().v.size() != 1) return fail("42601", "`value` wants rows of one column", "`row(q)` is the row as a document");
            return one.as<DocO>().v[0];
        }
        case BI::exists: case BI::count: {
            if (a[0].is(VT::array)) {
                const int64_t n = int64_t(a[0].as<ArrayO>().v.size());
                return b == BI::count ? Val::of_literal(n) : Val::of(n > 0);
            }
            if (!a[0].is(VT::relation)) return wrong(b == BI::count ? "count" : "exists", "a query", a[0].is(VT::integer) ? "a statement that writes gives the number of rows already" : a[0].is(VT::stream) ? StreamHint : "");
            if (b == BI::exists) {
                LOGOS_TRY(auto it, open(a[0], 1));
                return Val::of(!it.as<Iter>().r.rows.empty());
            }
            Text t;
            t.text = "select count(*) from ";
            LOGOS_TRY_VOID(relation_text(a[0], t, false));
            t.text += " x";
            LOGOS_TRY(auto it, run(t, 0, true));
            LOGOS_TRY(auto row, it.as<Iter>().row(0));
            return Val::of_literal(row.as<DocO>().v[0].i());
        }
        case BI::table: {
            if (!a[0].is(VT::text)) return wrong("table", "a table's name, a text");
            // "crm.roads": the parts apart, each a name as it is.
            const std::string& n = a[0].text();
            std::string q;
            for (size_t i = 0; i <= n.size();) {
                const size_t e = std::min(n.size(), n.find('.', i));
                if (e == i) return fail("42602", std::format("\"{}\" is no table's name", n));
                q += (q.empty() ? "" : ".") + quote_ident_text(std::string_view(n).substr(i, e - i));
                i = e + 1;
            }
            auto* o = new RelationO;
            o->table = std::move(q);
            return Val::of(VT::relation, o);
        }
        case BI::sql_text: {
            if (!a[0].is(VT::text)) return wrong("sql_text", "a text");
            std::vector<Val> args;
            if (a.size() > 1) {
                if (!a[1].is(VT::array)) return fail("42804", std::format("the arguments of `sql_text` are an array, and here is {}", kind_of(a[1])), "`sql_text(\"select $1\", @[$x])`");
                args = a[1].as<ArrayO>().v;
            }
            auto* o = new RelationO;
            Val r = Val::of(VT::relation, o);
            o->raw = a[0].text();
            o->captured = std::move(args);
            // Prepared to learn what it is, and left for the run that follows.
            Text t;
            LOGOS_TRY_VOID(query_text(*o, t));
            std::string key = key_of(t);
            auto s = state_.take(key);
            if (!s) { LOGOS_TRY(s, session_.nested_prepare(t.text)); }
            const bool writes = !s->writes.empty();
            state_.put(std::move(key), std::move(s));
            std::string_view w = o->raw;
            while (!w.empty() && std::isspace(uint8_t(w[0]))) w.remove_prefix(1);
            std::string first(w.substr(0, 6));
            for (char& c: first) c = char(std::tolower(uint8_t(c)));
            const bool query = !writes && (first == "select" || first.starts_with("with") || first == "values" || first.starts_with("table") || first.starts_with("("));
            if (query) return r;
            LOGOS_TRY_VOID(may_write());
            wrote_ = true;
            LOGOS_TRY_VOID(before_write());
            LOGOS_TRY(auto it, run(t, 0, false));
            LOGOS_TRY_VOID(wrote());
            return outcome(it.as<Iter>());
        }
        case BI::fail: {
            if (a.size() == 1 && a[0].is(VT::doc)) {   // an error caught, again
                const auto& d = a[0].as<DocO>();
                auto part = [&](std::string_view n) {
                    const int k = d.shape->find(n);
                    return k < 0 ? Val() : d.v[size_t(k)];
                };
                const Val kind = part("kind"), message = part("message"), hint = part("hint");
                if (kind.is(VT::text)) {
                    LOGOS_TRY(auto m, show(message));
                    Val data = part("data");
                    if (data.null()) data = part("detail");
                    return raised(kind.text(), m, data, hint.is(VT::text) ? hint.text() : std::string());
                }
            }
            if (a.size() == 1 || !a[1].is(VT::text)) {
                LOGOS_TRY(auto m, show(a[0]));
                return raised("failed", m, a.size() > 1 ? a[1] : Val());
            }
            LOGOS_TRY(auto kind, show(a[0]));
            return raised(kind, a[1].text(), a.size() > 2 ? a[2] : Val());
        }
        case BI::assert_: {
            LOGOS_TRY(const bool yes, truth(a[0]));
            if (yes) return Val();
            std::string m = "an assertion does not hold";
            if (a.size() > 1) { LOGOS_TRY(m, show(a[1])); }
            return raised("assert", m, {});
        }
        case BI::error_of: {
            if (!a[0].is(VT::fn)) return wrong("error_of", "a function", "`error_of(fn() { .. })`");
            LOGOS_TRY_VOID(before_write());
            const uint64_t sent = mark();
            LOGOS_TRY(const uint64_t sub, session_.sub_begin());
            if (!testing) undoes_++;
            auto r = apply(a[0], {});
            if (!testing) undoes_--;
            LOGOS_TRY_VOID(session_.sub_end(sub, true));
            back(sent);
            if (r) return Val();
            if (!has_sqlstate(r.error()) || sqlstate(r.error()) == "57014") return Unexpected(std::move(r.error()));
            if (trace_) trace_->caught();
            return error_value(r.error());
        }
        case BI::draft: {
            auto* o = new DocO;
            Val r = Val::of(VT::draft, o);
            if (a.empty()) {
                o->shape = std::make_shared<Shape>();
                return r;
            }
            if (!a[0].is(VT::doc) && !a[0].is(VT::draft)) return wrong("draft", "a document");
            const auto& d = a[0].as<DocO>();
            o->shape = std::make_shared<Shape>(Shape{d.shape->names, {}});
            o->v = d.v;
            return r;
        }
        case BI::sum: case BI::min: case BI::max: {
            if (a.size() > 1) return aggregate(b, a);
            if (!a[0].is(VT::array)) {
                return wrong(b == BI::sum ? "sum" : b == BI::min ? "min" : "max", "an array", a[0].is(VT::relation) ? "a query sums by itself: `value(sql select sum(a) from $q)`" : "");
            }
            return aggregate(b, a[0].as<ArrayO>().v);
        }
        case BI::log: {
            LOGOS_TRY(auto m, show(a[0]));
            if (trace_) {
                trace_->log.push_back(m.substr(0, 2000));
                step(frames_.back(), frames_.back().code->code[frames_.back().pc - 1].pos, "log", {}, json_text(m.substr(0, 400)));
            }
            if (ctx_.notices) ctx_.notices->push_back(Notice{"NOTICE", "00000", std::move(m), {}, {}, {}, 0});
            return Val();
        }
        case BI::keys: {
            if (!a[0].is(VT::doc) && !a[0].is(VT::draft)) return wrong("keys", "a document");
            auto* o = new ArrayO;
            Val r = Val::of(VT::array, o);
            for (const auto& n: a[0].as<DocO>().shape->names) o->v.push_back(Val::of_text(n));
            return r;
        }
        case BI::has:
            if (!a[1].is(VT::text)) return fail("42804", "`has(d, \"name\")` tells whether a document has a field");
            if (!a[0].is(VT::doc) && !a[0].is(VT::draft)) return wrong("has", "a document");
            return Val::of(a[0].as<DocO>().shape->find(a[1].text()) >= 0);
        case BI::get: {
            Val v;
            if (a[1].is(VT::text)) { LOGOS_TRY(v, field(a[0], a[1].text(), true)); }
            else if (a[0].is(VT::array) && a[1].is(VT::integer)) {
                const auto& x = a[0].as<ArrayO>().v;
                if (a[1].i() >= 0 && a[1].i() < int64_t(x.size())) v = x[size_t(a[1].i())];
            }
            else return fail("42804", "`get(d, \"name\", otherwise)` takes a document and a field's name, or an array and a number");
            return v.null() && a.size() > 2 ? a[2] : v;
        }
        case BI::stream: {
            if (a[0].is(VT::relation)) { LOGOS_TRY(a[0], rows(a[0])); }
            if (!a[0].is(VT::array)) return wrong("stream", "an array of its messages", "`stream(@[@{text: \"a\"}], @{tokens: 1})`");
            return stream("stream", made_stream(std::move(a[0]), a.size() > 1 ? std::move(a[1]) : Val()));
        }
        case BI::reject: case BI::reply: case BI::next_id: case BI::pass: return actor_builtin(b, std::move(a));
    }
    return Val();
}

}
