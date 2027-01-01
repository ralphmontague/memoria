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

// What an actor answers to whoever looks at it between its steps (docs/deem-reeve-design.md, 5): why a fact is so, and what others would come to.

#include "actor_body.hpp"
#include "rules.hpp"
#include "trace.hpp"
#include "vm.hpp"

#include <memoria/circuit/tell.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <format>
#include <map>

namespace memoria::sql::reeve {

using flow::Word;

namespace {

constexpr size_t MostText = size_t(1) << 20, MostDepth = 100;

// The machine's words, as SQL's.
Unexpected of_machine(Error&& e)
{
    if (has_sqlstate(e)) return Unexpected(std::move(e));
    const DatalogError d = datalog_error(e);
    return fail(d.code.empty() ? "42601" : d.code, d.what, d.hint);
}

std::string list(std::span<const std::string> of)
{
    std::string r = "[";
    for (const auto& x: of) r += (r.size() > 1 ? ", " : "") + x;
    return r + "]";
}
Expected<std::string> list(std::span<const Val> of)
{
    std::vector<std::string> r;
    for (const auto& v: of) { LOGOS_TRY_VOID(to_json(v, r.emplace_back())); }
    return list(std::span<const std::string>(r));
}

}

// A rule of a text that the rules brought in: `"house", line 1: warm(r) :- hot(r).`. The place is `{house}:1:5`, or `{house}/library/time.dl:3:1`.
std::string ActorBody::in_text(const std::string& place) const
{
    const size_t column = place.rfind(':'), line = place.rfind(':', column - 1);
    const std::string_view file = std::string_view(place).substr(0, line);
    std::string r = place;
    machine_.rows(size_t(machine_.declared().find_rel("sys_program")), [&](std::span<const Word> row) {
        const std::string name(machine_.circuit().symbols().text(row[0]));
        std::string_view of = file;
        if (!of.starts_with("{" + name + "}")) return;
        of.remove_prefix(name.size() + 2);
        if (!of.empty() && !of.starts_with('/')) return;
        if (!of.empty()) of.remove_prefix(1);
        const std::string text(machine_.circuit().symbols().text(row[1]));
        const ee::Loc at{uint32_t(std::stoul(place.substr(line + 1))), uint32_t(std::stoul(place.substr(column + 1)))};
        const Found f = found(RulesText{text, {{0, 0, false}}}, of, at, 0);
        r = std::format("{}, {}{}", json_text(name), line_told(text, f.at), f.in);
    });
    return r;
}

Expected<std::string> ActorBody::why(const std::string& fact)
{
    LOGOS_TRY(const auto facts, facts_of(machine_, fact));
    if (facts.size() != 1) return fail("42601", std::format("{}: one fact is asked about", fact), "`_` stands for any value: `hot(_)`");
    auto of = machine_.cells_of(facts[0], "fact");
    if (!of) return of_machine(std::move(of.error()));
    auto e = machine_.why_not(of->first, of->second);
    if (!e) return of_machine(std::move(e.error()));
    const circuit::Telling t{
        .declared = machine_.declared(),
        .value = [&](std::optional<size_t> relation, size_t column, ee::Kind is, Word w) { return cell_text(*kind_, machine_, relation, column, is, w); },
        .rule = [&](uint64_t number) -> std::string {
            const auto place = machine_.place_of(number);
            if (!place) return "a rule that is gone";
            if (place->starts_with('{')) return in_text(*place);
            const auto d = datalog_error(make_error(ErrorCode::INVALID_ARGUMENT, "{}: ", *place).error());
            const Found at = found(kind_->text, d.file, d.loc, kind_->actor().pos);
            return line_told(kind_->program->text, at.at) + at.in;
        },
        .name = [&](size_t relation) { return name_in_fact(machine_.declared().rels[relation]); },
    };
    bool cut = false;
    auto r = t.tree(*e, 0, MostDepth, &cut, MostText);
    return cut ? r + "...\n" : r;
}

// The facts as if they came with one message.
Expected<std::vector<ActorBody::Event>> ActorBody::suppose(const std::vector<ee::Rule>& facts)
{
    std::vector<Event> given;
    for (const auto& f: facts) {
        const bool goes = f.head.change == '-';
        auto of = machine_.cells_of(f, "fact");
        if (!of) return of_machine(std::move(of.error()));
        const std::string& name = f.head.rel;
        const auto r = std::ranges::find_if(kind_->relations, [&](const auto& x) { return x.at == of->first; });
        if (r == kind_->relations.end()) return fail("42809", std::format("`{}` is no event, state or timer of the actor's, and only these can be supposed", name));
        Words words;
        for (const auto& c: of->second) {
            if (!c) return fail("42601", std::format("a value of `{}` is left open: what is supposed is said in full", name));
            words.push_back(*c);
        }
        const auto relation = size_t(r - kind_->relations.begin());
        if (r->is == Rel::event) {
            if (goes) return fail("42809", std::format("`{}` is an event, and an event does not go", name));
            Event e;
            e.at = r->at;
            e.handler = r->handler;
            e.name = r->name();
            LOGOS_TRY(e.args, values_of(r->columns, r->rel->cols, words));
            e.words = std::move(words);
            given.push_back(std::move(e));
            continue;
        }
        if (r->other >= 0 && !goes) { LOGOS_TRY_VOID(put(size_t(r->other), words, false)); }
        LOGOS_TRY_VOID(put(relation, words, !goes));
    }
    LOGOS_TRY_VOID(give());                       // before the timers that are due, which the machine knows
    return given;
}

Expected<std::string> ActorBody::came_to(const std::vector<actors::Message>& out) const
{
    std::vector<std::string> does, sends, cancels, came, went, problems;
    for (const auto& m: out) {
        LOGOS_TRY(const auto x, read_from_body(m.bytes));
        if (const auto* t = std::get_if<TryMessage>(&x)) {
            LOGOS_TRY(const auto args, list(t->args));
            does.push_back(std::format(R"({{"action": {}, "args": {}}})", json_text(t->action), args));
        }
        else if (const auto* s = std::get_if<SendMessage>(&x)) {
            LOGOS_TRY(const auto args, list(s->what.args));
            sends.push_back(std::format(R"({{"to": {}, "event": {}, "args": {}}})", json_text(s->what.to), json_text(s->what.event), args));
        }
        else if (const auto* l = std::get_if<LostMessage>(&x)) problems.push_back(json_text(l->why));
        else if (const auto* c = std::get_if<CancelMessage>(&x)) {
            const auto was = ledger_was_.find(c->id);
            if (was == ledger_was_.end() || !was->second) continue;
            const auto& o = *was->second;
            LOGOS_TRY(const auto args, list(o.args));
            cancels.push_back(std::format(R"({{"action": {}, "args": {}}})", json_text(o.former.empty() ? kind_->actions[o.action].def->name : o.former), args));
        }
    }
    LOGOS_TRY_VOID(machine_.differs({}, [&](size_t relation, std::span<const Word> row, bool there) {
        (there ? came : went).push_back(json_text(row_text(*kind_, machine_, relation, row)));
    }));
    std::ranges::sort(came);
    std::ranges::sort(went);
    return std::format(R"({{"does": {}, "sends": {}, "cancels": {}, "came": {}, "went": {}, "problems": {}}})", list(std::span<const std::string>(does)), list(std::span<const std::string>(sends)),
                       list(std::span<const std::string>(cancels)), list(std::span<const std::string>(came)), list(std::span<const std::string>(went)), list(std::span<const std::string>(problems)));
}

Expected<std::string> ActorBody::would(const std::string& facts, int64_t now)
{
    LOGOS_TRY(const auto given, facts_of(machine_, facts));
    std::vector<actors::Message> out;
    std::string r;
    auto done = attempt(now, out, [&](Ctx& ctx) -> Expected<void> {
        limit(false);
        Run run(ctx);
        run.step_host = this;
        LOGOS_TRY(auto events, suppose(given));
        if (auto went = rest(run, std::move(events)); went) { LOGOS_TRY(r, came_to(out)); }
        // A step that is refused is an answer too. One that was stopped is none.
        else if (has_sqlstate(went.error()) && sqlstate(went.error()) != "57014") {
            r = std::format(R"({{"refused": {}}})", json_text(sql_message(went.error())));
        }
        else return went;
        return make_error(ErrorCode::REFUSED, "a supposition ends");          // the bench goes back too
    });
    if (r.empty()) return Unexpected(std::move(done.error()));
    return r;
}

}
