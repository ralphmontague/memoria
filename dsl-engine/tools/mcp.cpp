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
#include "tell.hpp"

#include <memoria/deem/library.hpp>
#include <memoria/machine/stored_machine.hpp>
#include <memoria/mcp/server.hpp>
#include <memoria/sql/datalog.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <format>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <vector>

namespace memoria::deem {

namespace {

using circuit::Reason;
using circuit::Word;
using logos::writ::Object;
using mcp::JsonWriter;
using mcp::ToolError;

constexpr std::string_view instructions =
    "A Datalog machine that keeps what your rules derive, and works in steps. Put facts and rules in with add, make a step, and read the "
    "actions it hands out; a step costs by what changed, not by how many rules there are.\n"
    "The language is Souffle's, with these additions:\n"
    ".decl order(id: number, who: symbol) event     there for one step\n"
    ".decl open(id: number, who: symbol) state      stays until it is taken away\n"
    ".decl remind(at: number, id: number) timer     an event of the time in its first column\n"
    ".decl send(id: number, text: symbol) action    handed out by the step\n"
    ".decl late(id: number)                         derived by rules and kept\n"
    ".decl reach(a: symbol, b: symbol) demand       derived only for what is asked of it\n"
    ".decl weight(a: symbol, n: number) input       facts that you add and remove\n"
    ".decl paid(id: number) state open              may be unknown: paid(1). it is so, !paid(1). it is not so; rules wish +paid(1) and +!paid(1)\n"
    ".decl ship(id: number, day: symbol) key id     its rules may contradict each other: one row for an id, and labels say whose\n"
    ".decl win(p: symbol) circular                  its rules may close a circle through a negation: win(p) :- move(p, q), !win(q). What they leave\n"
    "    undecided is in gap win(p). .budget win 10 is ten rounds of finding out, 4 without one; sys_unfinished(_, \"win\", \"rounds\"): more would tell more\n"
    ".decl dist(p: symbol, d: number) least d       of the rows for a p the one with the least d alone, or greatest d. Its rules may read it:\n"
    "    dist(q, d + w) :- dist(p, d), road(p, q, w). A step that would make it better is left out, and sys_refused(f, why) says so\n"
    ".phase act                                     the rules after it are of that phase; phases run in the order they were first named\n"
    "+open(i, w) :- order(i, w).                    a wish: the row is there from the next phase on; -open(..) takes it away\n"
    "send(i, \"hello\") :- +open(i, _).               +r(..) and -r(..) in a body: a row that came or went\n"
    "late(i) :- open(i, _), !paid(i), n = count : { note(i, _) }, n > 2.\n"
    "may paid(i) :- order(i, _).                    where an open state can be so at all\n"
    "fast: ship(i, \"today\") :- paid(i).            a rule with a label; .over fast slow says that it wins over rules labeled slow\n"
    "ask(i) :- order(i, _), gap ship(i, _).         r(..) is what is certain, may r(..) what may be so, gap r(..) what may be and is not certain\n"
    "won(q, y) :- ask(q), _ = min n : { offer(q, y, w), n = lot(w, q, y) }.  a draw: y comes up as often as its weight w says, and for q always the same;\n"
    "won(q, y) :- ask(q), _ = pick w by q : { offer(q, y, w) }.  the same by one search, for a large group; another row may win when the group changes\n"
    "    bits(w, s) is log2(s / w) in 1/65536 bit, the length of a code for what was seen w times of s\n"
    "+doubt(fact ship(i, d)) :- ship(i, d), odd(i).  a row as a value, of the type fact; doubt(fact ship(i, _)) takes it apart\n"
    ".decl verdict(i: number, v: symbol) event said  rows from somebody who cannot say why, such as a model\n"
    "+sys_trace(fact ship(i, d), 200) :- ask(i, _), ship(i, d).  asks why, for so many facts at most; the next step has the events\n"
    "    sys_step(f, g, rule, h): in the trace of f the fact g rests on h, and sys_end(f, g, kind, place): it goes no further than g.\n"
    "    kind: given, said, absent, open (not known), moved, lost, cost (ask again with more); place: world, self (rules wrote it), unseen (past the rules)\n"
    "+sys_suppose(fact ask(i), fact paid(i), 5000) :- ask(i).  asks what if, by a name of yours, for so many rows that come or go. The machine\n"
    "    supposes the fact, makes the steps that follow and goes back; the next step has sys_would(name, g): the action g would be handed out,\n"
    "    and sys_supposed(name, how): done, cost, refused. To hear of other rows: +sys_would(i, fact ship(o, d)) :- sys_supposing(i), ship(o, d).\n"
    ".decl belief(x: symbol) state dated            dated belief(x, t, by) in a body: there since the step at t, by \"self\", a rule, or \"world\"\n"
    "+sys_program(\"late\", \"late(i) :- order(i, _), !paid(i).\") :- asked(\"late\").  a rule puts rules in: a state, a text of rules by a name, in\n"
    "    force from the next step on; -sys_program(n, t) takes them out. A new text for a name needs the old one taken away in the same step. What\n"
    "    cannot go in changes nothing, and that step has sys_refused(fact sys_program(n, t), why), or sys_noted(f, what) for what is odd in it\n"
    "+sys_budget(\"reach\", 100) :- hurry(_).  a rule sets the budget of a recursion, in levels a step, from the next step on; the least row holds,\n"
    "    and without one the program's own .budget reach n. sys_rule(r, phase, place, text, label, name) has the name of the text a rule is of\n"
    ".use time  .init h = time.Held<symbol>(hot)    a component of the library, given your relation hot: its own are h.came, h.held; library tells\n"
    "now(t) has the step's time. A rule for an action, an event or a timer must match something that is there for a moment. A circle "
    "of rules through a negation, if they are not circular, or through an aggregate is refused.\n"
    "A rule that is refused changes nothing, and the message says why. When something is not as you expect, ask why and why_not before "
    "reading rules. Relations that begin with sys_ say what the phases did, once a rule reads them.\n"
    "To try something, what_if makes steps with it and leaves all as it was; suppose, drop and keep do so over more calls than one. back goes "
    "over the last steps to ask what was so then, and forward makes them again.";

constexpr mcp::Tool tool_list[] = {
    {"add", "Add rules, facts, declarations",
     "Add a piece of program: declarations, phases, rules, facts. A rule is of the first phase unless .phase stands before it in this text. "
     "Facts of events, states, timers and inputs, and new rules, take effect with the next step. Each rule is taken or refused by itself. "
     "Returns {rules: [{number, place, text}], facts, notes, refused}: notes are what looks senseless in what was taken.",
     R"({"type":"object","properties":{"text":{"type":"string","description":"Datalog"},)"
     R"("source":{"type":"string","description":"A name for this text in the places of its rules; add1, add2, .. if not given"}},)"
     R"("required":["text"],"additionalProperties":false})",
     false},
    {"remove", "Remove rules and facts",
     "Take rules and facts away, by their text or, rules, by their numbers. Takes effect with the next step. Returns {removed, refused}.",
     R"({"type":"object","properties":{"text":{"type":"string","description":"Rules and facts as they were added, with their .phase"},)"
     R"("numbers":{"type":"array","items":{"type":"integer"},"description":"Rules by their numbers"}},"additionalProperties":false})",
     false},
    {"check", "Check rules",
     "What add would say of these rules, without adding them: {good, notes, refused}. Each is checked against the program as it is, not "
     "against the others in the text; it can't have declarations.",
     R"({"type":"object","properties":{"text":{"type":"string","description":"Rules"}},"required":["text"],"additionalProperties":false})",
     true},
    {"step", "Make a step",
     "Take what was given since the last step, run the phases, and return the actions; then go on with steps at the same time until nothing "
     "waits. Returns {steps: [{time, actions}], waits, wake}: wake is the nearest time a timer waits for. A step that goes past a limit "
     "is refused whole, says what went on and on, and what was given since the last step is taken back.",
     R"({"type":"object","properties":{"time":{"type":"integer","description":"Not before the last one's; without it the last one's plus 1"},)"
     R"("facts":{"type":"string","description":"Facts to add first; if one is refused no step is made"},)"
     R"("once":{"type":"boolean","default":false,"description":"One step alone, to ask about what it did"},)"
     R"("limit":{"type":"integer","minimum":1,"maximum":10000,"default":200,"description":"At most this many actions are returned"}},)"
     R"("additionalProperties":false})",
     false},
    {"query", "A relation's rows",
     "The rows of a relation after the last step, by a pattern: path(\"a\", _), or path for all. Of a relation on demand they are derived "
     "for a pattern; its name alone gives those that rules asked for. Returns {relation, columns, rows, row_count, truncated}; row_count "
     "counts all that fit. Of an open state and of what rests on one also possible, the rows that may be so, and possible_count.",
     R"json({"type":"object","properties":{"pattern":{"type":"string","description":"path(\"a\", _) or path"},)json"
     R"("limit":{"type":"integer","minimum":1,"maximum":10000,"default":200,"description":"At most this many rows are returned"}},)"
     R"("required":["pattern"],"additionalProperties":false})",
     true},
    {"why", "Why a row is there",
     "The rule and the rows that a row of the last step is there by, and theirs, down to what was given: a tree, a line a node. Of a relation "
     "with a key also the rows that exclude it, which it wins over or which are in its way, and how the labels of their rules stand. As rows, "
     "more says that an aggregate has more members than are told, or, of a rival, that it is in the way.",
     R"json({"type":"object","properties":{"row":{"type":"string","description":"path(\"a\", \"b\")"},)json"
     R"("depth":{"type":"integer","minimum":0,"maximum":1000,"default":100,"description":"How far down; what is deeper is told of a row of it"},)"
     R"("as":{"type":"string","enum":["text","rows"],"default":"text","description":"rows: {columns, rows}, a row a node"}},)"
     R"("required":["row"],"additionalProperties":false})",
     true},
    {"why_not", "Why a row is not there",
     "How far each rule that could give such a row gets, what it lacks or what is in the way, and rows that nearly fit. _ stands for any "
     "value. If there is such a row, why it is there. As rows, more says that a rule lacks more than one condition, or that there are more "
     "rules; other_heads counts the rules whose head is never such a row. A rule with alternatives, a(x) :- b(x); c(x)., is as many rules here.",
     R"json({"type":"object","properties":{"row":{"type":"string","description":"path(\"a\", _)"},)json"
     R"("depth":{"type":"integer","minimum":0,"maximum":1000,"default":100,"description":"How far down; what is deeper is told of a row of it"},)"
     R"("as":{"type":"string","enum":["text","rows"],"default":"text","description":"rows: {columns, rows}, a row a node"}},)"
     R"("required":["row"],"additionalProperties":false})",
     true},
    {"program", "The program as it is",
     "Returns {phases, relations: [{name, kind, columns, key, rules}], rules: [{number, phase, place, text}], more}. With relation: that one, and "
     "the rules that fill it or read it. rules in a relation counts these. more: there are rules after the last one here; go on with after.",
     R"({"type":"object","properties":{"relation":{"type":"string","description":"Only this one"},)"
     R"("after":{"type":"integer","default":0,"description":"Rules with greater numbers only, and no relations"},)"
     R"("limit":{"type":"integer","minimum":1,"maximum":10000,"default":200,"description":"At most this many rules, and relations"}},)"
     R"("additionalProperties":false})",
     true},
    {"notes", "What looks senseless now",
     "Relations that rules read and nothing fills, those that nobody reads, rules whose parts nothing joins. Returns {notes, count}.",
     R"({"type":"object","properties":{"limit":{"type":"integer","minimum":1,"maximum":10000,"default":200}},"additionalProperties":false})",
     true},
    {"library", "Components that are ready to use",
     "Texts of components, brought in by .use NAME: how long something has been so, trees with defaults, decisions by precedent, what comes out in every case that an unknown may be, which act serves the needs best, what to ask and which answer to take, decisions that bind. Returns "
     "{texts: [{name, about}]}. With name: that text, {name, text}. A text begins with what its components take and give; .init makes an instance.",
     R"({"type":"object","properties":{"name":{"type":"string","description":"One of the texts"}},"additionalProperties":false})",
     true},
    {"take_back", "Take back what was given",
     "Undo what was added and removed since the last step, rules and facts; declarations stay.",
     R"({"type":"object","properties":{},"additionalProperties":false})",
     false},
    {"what_if", "What if",
     "Make steps with these facts and rules, tell what they hand out and how the relations then differ, and leave all as it was. What waits "
     "for the next step is taken in too. Returns {steps, waits, wake, differs, truncated}: steps as step has them, differs as differs has them.",
     R"({"type":"object","properties":{"text":{"type":"string","description":"Facts and rules, without declarations"},)"
     R"("time":{"type":"integer","description":"Not before the last one's; without it the last one's plus 1"},)"
     R"("limit":{"type":"integer","minimum":1,"maximum":10000,"default":200,"description":"At most this many actions are returned, and rows"}},)"
     R"("required":["text"],"additionalProperties":false})",
     true},
    {"suppose", "Begin a supposition",
     "From here on facts, rules and steps are a supposition, until drop or keep. One may be made in another. While there is one, answers "
     "have supposed: how many there are.",
     R"({"type":"object","properties":{},"additionalProperties":false})",
     false},
    {"drop", "Drop the supposition",
     "All as it was at the last suppose: rows, rules, time, what waited for the next step. Declarations stay.",
     R"({"type":"object","properties":{},"additionalProperties":false})",
     false},
    {"keep", "Keep what was supposed",
     "The last supposition was none: its facts, rules and steps stay.",
     R"({"type":"object","properties":{},"additionalProperties":false})",
     false},
    {"differs", "What the supposition changed",
     "The rows that are there now and were not at the last suppose, and the reverse. Returns {differs: [{relation, came, went}], row_count, "
     "truncated}. Events, actions and relations on demand are not compared: step tells the actions, query asks the others.",
     R"({"type":"object","properties":{"relation":{"type":"string","description":"Only this one"},)"
     R"("limit":{"type":"integer","minimum":1,"maximum":10000,"default":200,"description":"At most this many rows are returned"}},)"
     R"("additionalProperties":false})",
     true},
    {"history", "The steps that are kept",
     "The steps that back can go over, the last ones if there are more than limit: {steps: [{time, given}], kept, keep, ahead}. given "
     "counts the facts and rules that were given for the step; ahead: steps that forward can make again.",
     R"({"type":"object","properties":{"keep":{"type":"integer","minimum":0,"description":"Keep this many steps from here on; 1000 at first"},)"
     R"("limit":{"type":"integer","minimum":1,"maximum":10000,"default":200,"description":"At most this many steps are returned"}},)"
     R"("additionalProperties":false})",
     false},
    {"back", "Go back over steps",
     "To before the last step, or the last so many; all of them or none. What was given for it waits again: make another step, or take_back. why, why_not and query "
     "speak of the step before it then. The step tool makes more steps than one when something still waits after the first: its answer, and "
     "history, list them. Returns {time, waits, kept, ahead}.",
     R"({"type":"object","properties":{"steps":{"type":"integer","minimum":1,"default":1}},"additionalProperties":false})",
     false},
    {"forward", "Make steps again",
     "The steps that back went over, once more, with what was given for each, if nothing else was given in between. Returns {steps, waits, "
     "wake, ahead}.",
     R"({"type":"object","properties":{"steps":{"type":"integer","minimum":1,"default":1},)"
     R"("limit":{"type":"integer","minimum":1,"maximum":10000,"default":200,"description":"At most this many actions are returned"}},)"
     R"("additionalProperties":false})",
     false},
    {"limits", "Limits of a step",
     "What a step or a question may do from here on: levels of a recursion, rows put out by rules. Returns those that hold.",
     R"({"type":"object","properties":{"levels":{"type":"integer","minimum":1},"work":{"type":"integer","minimum":1}},"additionalProperties":false})",
     false},
};

constexpr mcp::About about_deem{"deem", "Memoria Deem", "0.1.0", instructions};

using Answer = std::expected<std::string, ToolError>;

std::unexpected<ToolError> wrong(std::string message) { return std::unexpected(ToolError{std::move(message)}); }
std::unexpected<ToolError> wrong(const Error& e) { return wrong(std::string(e.message())); }

// An argument that may be left out; another type than it should have is an error.
std::expected<std::optional<std::string>, ToolError> text_of(const Object& args, std::string_view key)
{
    const auto v = args.is_map() ? args.get(key) : logos::writ::MaybeObject{};
    if (!v || v->is_null()) return std::nullopt;
    if (const auto s = v->as_str()) return std::string(*s);
    return wrong(std::string(key) + " must be a string");
}

std::expected<std::optional<int64_t>, ToolError> number_of(const Object& args, std::string_view key, int64_t least = INT64_MIN)
{
    const auto v = args.is_map() ? args.get(key) : logos::writ::MaybeObject{};
    if (!v || v->is_null()) return std::nullopt;
    const auto n = v->as_i64();
    if (!n) return wrong(std::string(key) + " must be an integer");
    if (*n < least) return wrong(std::string(key) + " must be at least " + std::to_string(least));
    return *n;
}

std::expected<size_t, ToolError> limit_of(const Object& args)
{
    const auto n = number_of(args, "limit", 1);
    if (!n) return std::unexpected(n.error());
    return size_t(std::min<int64_t>(n->value_or(200), 10000));
}

void strings(JsonWriter& w, std::string_view key, const std::vector<std::string>& of)
{
    w.key(key).begin_array();
    for (const auto& s: of) w.value(s);
    w.end_array();
}

const char* word_for(Reason::Kind k)
{
    switch (k) {
        case Reason::given: return "given";
        case Reason::derived: return "derived";
        case Reason::again: return "again";
        case Reason::absent: return "absent";
        case Reason::aggregate: return "aggregate";
        case Reason::member: return "member";
        case Reason::deeper: return "deeper";
        case Reason::left: return "left";
        case Reason::missing: return "missing";
        case Reason::nearly: return "nearly";
        case Reason::holds: return "holds";
        case Reason::lacks: return "lacks";
        case Reason::against: return "against";
        case Reason::fails: return "fails";
        case Reason::near: return "near";
        case Reason::cut: return "cut";
        case Reason::candidate: return "candidate";
        case Reason::rival: return "rival";
    }
    return "?";
}

const char* word_for(const ee::RelDecl& r)
{
    switch (r.is) {
        case ee::RelKind::event: return "event";
        case ee::RelKind::state: return "state";
        case ee::RelKind::timer: return "timer";
        case ee::RelKind::action: return "action";
        case ee::RelKind::plain: break;
    }
    return r.input ? "input" : r.demand ? "demand" : "derived";
}

class MachineService: public mcp::Service {
public:
    // `stored`: where the machine is kept, or nothing.
    MachineService(std::unique_ptr<machine::StoredMachine> stored, sql::DatalogLibrary library):
        stored_(std::move(stored)), m_(stored_ ? stored_->machine() : own_), library_(std::move(library))
    {
        m_.set_reader(deem::reader(library_));
        m_.set_limits(limits_);
        m_.set_history(history_, HISTORY_BYTES);
        if (stored_) {
            told_ = std::string(instructions) + "\nThis machine is kept in a file: all that a call changed is there before the call is answered, but for what is supposed, until keep. "
                                                "The history and the limits are of this session.";
            if (!stored_->is_new()) {
                told_ += std::format(" It is there from before, with {} rules{}: program shows it.", m_.rules(),
                                     m_.time() ? std::format(", its last step at {}", *m_.time()) : "");
            }
            about_.instructions = told_;
            // Texts that the machine had before keep their names to themselves.
            const auto had = [&](const std::string& place) {
                if (!place.starts_with("add")) return;
                size_t number = 0;
                const auto [end, ec] = std::from_chars(place.data() + 3, place.data() + place.size(), number);
                if (ec == std::errc() && *end == ':') sources_ = std::max(sources_, number);
            };
            for (const uint64_t n: m_.numbers()) had(m_.place_of(n).value_or(""));
            for (const auto& [name, c]: m_.declared().components) had(c.file + ":");
        }
    }

    const mcp::About& about() const noexcept override { return about_; }
    std::span<const mcp::Tool> tools() const noexcept override { return tool_list; }

    Answer call(std::string_view tool, const Object& args) override
    {
        auto a = run(tool, args);
        if (const auto st = kept(); !st) {
            return wrong("What was done is there, but not in the machine's file; the next call tries again: " + std::string(st.error().message()) +
                         (a ? "\nThe answer: " + *a : ""));
        }
        if (a && m_.suppositions() && a->starts_with("{\"")) a->insert(1, "\"supposed\":" + std::to_string(m_.suppositions()) + ",");
        return a;
    }

    Answer run(std::string_view tool, const Object& args)
    {
        if (tool == "add") return add(args);
        if (tool == "remove") return remove(args);
        if (tool == "check") return check(args);
        if (tool == "step") return step(args);
        if (tool == "query") return query(args);
        if (tool == "why") return why(args, false);
        if (tool == "why_not") return why(args, true);
        if (tool == "program") return program(args);
        if (tool == "notes") return notes(args);
        if (tool == "library") return library(args);
        if (tool == "take_back") return take_back();
        if (tool == "what_if") return what_if(args);
        if (tool == "suppose") return done(m_.suppose());
        if (tool == "drop") return done(m_.drop());
        if (tool == "keep") return done(m_.keep());
        if (tool == "differs") return differs(args);
        if (tool == "history") return history(args);
        if (tool == "back") return back(args);
        if (tool == "forward") return forward(args);
        if (tool == "limits") return limits(args);
        return wrong(std::string(tool) + ": not implemented");
    }

    // All that was done, in the file, if there is one.
    Expected<void> kept() { return stored_ ? stored_->commit() : Expected<void>{}; }

    struct Added {
        std::vector<uint64_t> rules;
        size_t facts{};
        std::vector<std::string> notes, refused;
    };
    Added put(const std::string& text, const std::string& source)
    {
        Added a;
        const auto p = sql::parse_datalog(text, source, &m_.declared(), &library_);
        if (!p) {
            a.refused.emplace_back(p.error().message());
            return a;
        }
        if (const auto st = m_.declare(*p); !st) {
            a.refused.push_back("nothing of this text is taken: " + std::string(st.error().message()));
            return a;
        }
        std::vector<circuit::Note> said;
        for (const auto& r: p->rules) {
            const uint64_t newest = m_.newest();
            const auto notes = m_.add(r, p->file_of(r.loc));
            if (!notes) {
                a.refused.emplace_back(notes.error().message());
                continue;
            }
            said.insert(said.end(), notes->begin(), notes->end());
            if (r.body.empty()) a.facts++;
            else if (m_.newest() != newest) a.rules.push_back(m_.newest());
        }
        std::set<std::string_view> told;                    // of the alternatives of a rule the same is said
        for (const auto& n: said) {
            if (m_.holds(n) && told.insert(n.text).second) a.notes.push_back(n.text);     // the rules after may have made it untrue
        }
        return a;
    }

private:
    std::unique_ptr<machine::StoredMachine> stored_;
    circuit::Machine own_;
    circuit::Machine& m_;
    sql::DatalogLibrary library_;
    std::string told_;
    mcp::About about_{about_deem};
    Teller teller_{m_};
    circuit::Limits limits_{.levels = 100'000, .work = 100'000'000};
    static constexpr size_t HISTORY_BYTES = 256 << 20;
    size_t history_{1000};
    uint64_t sources_{};

    void rule(JsonWriter& w, uint64_t number, bool phase)
    {
        const auto told = m_.rule(number);
        w.begin_object().key("number").value(number);
        if (!told) {
            w.key("place").value(m_.place_of(number).value_or("")).key("error").value(told.error().message()).end_object();
            return;
        }
        if (phase) w.key("phase").value(m_.phases()[told->phase]);
        w.key("place").value(told->place).key("text").value(told->text);
        if (told->times > 1) w.key("times").value(told->times);
        w.end_object();
    }

    Answer add(const Object& args)
    {
        const auto text = text_of(args, "text"), source = text_of(args, "source");
        if (!text || !source) return std::unexpected((text ? source : text).error());
        if (!*text) return wrong("text is required");
        sources_++;
        const Added a = put(**text, source->value_or("add" + std::to_string(sources_)));
        JsonWriter w;
        w.begin_object().key("rules").begin_array();
        for (const uint64_t n: a.rules) rule(w, n, false);
        w.end_array();
        w.key("facts").value(uint64_t(a.facts));
        strings(w, "notes", a.notes);
        strings(w, "refused", a.refused);
        w.end_object();
        return w.take();
    }

    // A text that the machine uses is told as the machine has it.
    Answer library(const Object& args)
    {
        const auto name = text_of(args, "name");
        if (!name) return std::unexpected(name.error());
        const auto text = [&](const std::string& of) {
            const auto* const used = m_.declared().uses.get(of);
            return used ? std::optional(*used) : library_.text(of);
        };
        JsonWriter w;
        w.begin_object();
        if (*name) {
            const auto t = text(**name);
            if (!t) return wrong(library_.lacks(**name));
            w.key("name").value(**name).key("text").value(*t);
        }
        else {
            w.key("texts").begin_array();
            for (const auto& n: library_.names) w.begin_object().key("name").value(n).key("about").value(deem::about(text(n).value_or(""))).end_object();
            w.end_array();
        }
        w.end_object();
        return w.take();
    }

    Answer remove(const Object& args)
    {
        const auto text = text_of(args, "text");
        if (!text) return std::unexpected(text.error());
        std::vector<uint64_t> numbers;
        if (const auto v = args.is_map() ? args.get("numbers") : logos::writ::MaybeObject{}; v && !v->is_null()) {
            if (!v->is_array()) return wrong("numbers must be an array of integers");
            for (uint64_t i = 0; i < v->size(); i++) {
                const auto n = v->at(i)->as_i64();
                if (!n || *n < 1) return wrong("numbers must be an array of integers from 1 on");
                numbers.push_back(uint64_t(*n));
            }
        }
        if (!*text && numbers.empty()) return wrong("text or numbers is required");
        uint64_t removed = 0;
        std::vector<std::string> refused;
        const auto took = [&](const Expected<void>& st) {
            if (st) removed++;
            else refused.emplace_back(st.error().message());
        };
        for (const uint64_t n: numbers) took(m_.remove(n));
        if (*text) {
            const auto p = sql::parse_datalog(**text, "remove", &m_.declared(), &library_);
            if (!p) refused.emplace_back(p.error().message());
            else for (const auto& r: p->rules) took(m_.remove(r, "remove"));
        }
        JsonWriter w;
        w.begin_object().key("removed").value(removed);
        strings(w, "refused", refused);
        w.end_object();
        return w.take();
    }

    Answer check(const Object& args)
    {
        const auto text = text_of(args, "text");
        if (!text) return std::unexpected(text.error());
        if (!*text) return wrong("text is required");
        const auto p = sql::parse_datalog(**text, "check", &m_.declared(), &library_);
        if (!p) return wrong(p.error());
        if (!p->rels.empty()) return wrong("a declaration can't be checked: add it, and check the rules then");
        uint64_t good = 0;
        std::vector<std::string> notes, refused;
        for (const auto& r: p->rules) {
            const auto n = m_.check(r, "check");
            if (!n) {
                refused.emplace_back(n.error().message());
                continue;
            }
            good++;
            for (const auto& note: *n) notes.push_back(note.text);
        }
        JsonWriter w;
        w.begin_object().key("good").value(good);
        strings(w, "notes", notes);
        strings(w, "refused", refused);
        w.end_object();
        return w.take();
    }

    Answer step(const Object& args)
    {
        const auto time = number_of(args, "time");
        if (!time) return std::unexpected(time.error());
        const auto facts = text_of(args, "facts");
        if (!facts) return std::unexpected(facts.error());
        const auto limit = limit_of(args);
        if (!limit) return std::unexpected(limit.error());
        bool once = false;
        if (const auto v = args.is_map() ? args.get("once") : logos::writ::MaybeObject{}; v && !v->is_null()) {
            const auto b = v->as_bool();
            if (!b) return wrong("once must be a boolean");
            once = *b;
        }
        const auto at = time_of(*time);
        if (!at) return std::unexpected(at.error());
        if (*facts) {
            const Added a = put(**facts, "facts");
            if (!a.refused.empty()) {
                std::string s = "no step was made:";
                for (const auto& r: a.refused) s += "\n" + r;
                return wrong(s + "\nWhat of the facts was not refused waits for the next step.");
            }
        }
        JsonWriter w;
        w.begin_object();
        const std::string refused = steps(w, *limit, [&](size_t i) { return i == 0 || (!once && i < CHAIN && m_.waiting()); }, [&] { return m_.step(*at); });
        w.end_object();
        if (!refused.empty()) {
            const auto back = m_.take_back();
            return wrong("refused: " + refused + (back ? "What was given since the last step is taken back." : std::string(back.error().message())) +
                         "\nThe steps before it: " + w.str());
        }
        return w.take();
    }

    static constexpr size_t CHAIN = 1000;

    std::expected<int64_t, ToolError> time_of(std::optional<int64_t> given) const
    {
        if (!given && m_.time() == INT64_MAX) {
            return wrong("the last step was at " + std::to_string(INT64_MAX) + ", the last time there is: only a step at the same time can follow it");
        }
        const int64_t at = given.value_or(m_.time() ? *m_.time() + 1 : 0);
        if (m_.time() && at < *m_.time()) {
            return wrong("a step at " + std::to_string(at) + " after one at " + std::to_string(*m_.time()) + ": time does not go back.");
        }
        return at;
    }

    // Steps while there are `more`, and what they hand out; why one was refused, if it was.
    template<class More, class Make>
    std::string steps(JsonWriter& w, size_t limit, More more, Make make)
    {
        std::string refused;
        size_t told = 0;
        uint64_t all = 0;
        w.key("steps").begin_array();
        for (size_t i = 0; more(i); i++) {
            if (const Expected<void> st = make(); !st) {
                refused = std::string(st.error().message()) + "\n" + (m_.diagnosis() ? teller_.diagnosis(*m_.diagnosis()) : "");
                break;
            }
            std::vector<std::string> actions;
            m_.actions([&](size_t rel, auto row) { actions.push_back(teller_.row(rel, row)); });
            std::ranges::sort(actions);
            all += actions.size();
            actions.resize(std::min(actions.size(), limit - told));
            told += actions.size();
            w.begin_object().key("time").value(*m_.time());
            strings(w, "actions", actions);
            w.end_object();
        }
        w.end_array();
        w.key("waits").value(m_.waiting());
        w.key("wake");
        if (const auto t = m_.wake()) w.value(*t);
        else w.null();
        if (all > told) w.key("actions_in_all").value(all);
        return refused;
    }

    // `r(1, _)`, or `r`: a relation, and its cells if they are given.
    std::expected<std::pair<size_t, std::optional<std::vector<std::optional<Word>>>>, ToolError> pattern(const Object& args, std::string_view key)
    {
        auto text = text_of(args, key);
        if (!text) return std::unexpected(text.error());
        if (!*text) return wrong(std::string(key) + " is required");
        std::string s = **text;
        while (!s.empty() && (std::isspace(uint8_t(s.back())) || s.back() == '.')) s.pop_back();
        s.erase(0, std::min(s.size(), s.find_first_not_of(" \t\r\n")));
        if (!s.contains('(')) {
            const int rel = m_.declared().find_rel(s);
            if (rel < 0) return wrong("relation '" + s + "' is not declared");
            return std::pair{size_t(rel), std::optional<std::vector<std::optional<Word>>>{}};
        }
        const auto p = sql::parse_datalog(s + ".", std::string(key), &m_.declared(), &library_);
        if (!p) return wrong(p.error());
        if (p->rules.size() != 1 || !p->rules[0].body.empty() || !p->rels.empty()) return wrong(std::string(key) + " is one row: r(1, _)");
        const auto of = m_.cells_of(p->rules[0], std::string(key));
        if (!of) return wrong(of.error());
        return std::pair{of->first, std::optional(of->second)};
    }

    void value(JsonWriter& w, const ee::Attr& a, Word v)
    {
        const auto& p = m_.declared();
        if (!p.adts.contains(a.record) && !p.records.contains(a.record)) {
            switch (a.kind) {
                case ee::Kind::number: w.value(flow::int_of_word(v)); return;
                case ee::Kind::unsigned_: w.value(uint64_t(v)); return;
                case ee::Kind::float_:
                    if (!std::isfinite(flow::real_of_word(v))) break;       // JSON has no such number: a text
                    w.value(flow::real_of_word(v));
                    return;
                default: break;
            }
        }
        w.value(teller_.value(a, v, false));
    }

    std::string type(const ee::Attr& a) { return a.record.empty() ? std::string(ee::to_string(a.kind)) : a.record; }

    Answer query(const Object& args)
    {
        const auto of = pattern(args, "pattern");
        if (!of) return std::unexpected(of.error());
        const auto limit = limit_of(args);
        if (!limit) return std::unexpected(limit.error());
        const auto& d = m_.declared().rels[of->first];
        JsonWriter w;
        w.begin_object().key("relation").value(d.name).key("columns").begin_array();
        for (const auto& a: d.attrs) w.value(a.name);
        w.end_array().key("rows").begin_array();
        uint64_t all = 0;
        const auto row = [&](std::span<const Word> r) {
            if (all++ >= *limit) return;
            w.begin_array();
            for (size_t c = 0; c < r.size(); c++) value(w, d.attrs[c], r[c]);
            w.end_array();
        };
        const auto certain = [&](std::span<const Word> r) {
            if (!m_.both_ways(of->first, r)) row(r);
        };
        if (!of->second) m_.rows(of->first, certain);
        else if (const auto st = m_.ask(of->first, *of->second, certain); !st) {
            return wrong("refused: " + std::string(st.error().message()) + (m_.diagnosis() ? "\n" + teller_.diagnosis(*m_.diagnosis()) : ""));
        }
        w.end_array().key("row_count").value(all).key("truncated").value(all > *limit);
        if (m_.has_sides(of->first)) {
            all = 0;
            w.key("possible").begin_array();
            m_.gap(of->first, [&](std::span<const Word> r) {
                if (!of->second || std::ranges::equal(*of->second, r, [](const auto& c, Word v) { return !c || *c == v; })) row(r);
            });
            w.end_array().key("possible_count").value(all);
        }
        w.end_object();
        return w.take();
    }

    Answer why(const Object& args, bool is_not)
    {
        const auto of = pattern(args, "row");
        if (!of) return std::unexpected(of.error());
        const auto depth = number_of(args, "depth", 0);
        if (!depth) return std::unexpected(depth.error());
        if (depth->value_or(0) > 1000) return wrong("depth is at most 1000");
        const auto as = text_of(args, "as");
        if (!as) return std::unexpected(as.error());
        if (*as && **as != "text" && **as != "rows") return wrong("as is \"text\" or \"rows\"");
        if (!of->second) return wrong("row is a whole row: r(1, \"a\")");
        std::vector<Word> row;
        for (const auto& c: *of->second) {
            if (c) row.push_back(*c);
        }
        if (!is_not && row.size() != of->second->size()) return wrong("why asks for a whole row; _ may stand in why_not");
        const auto e = is_not ? m_.why_not(of->first, *of->second) : m_.why(of->first, row);
        if (!e) return wrong(e.error());
        const size_t down = size_t(depth->value_or(100));
        bool cut = false;
        if (!*as || **as == "text") {
            const std::string text = teller_.tree(*e, 0, down, &cut);
            return cut && !*depth ? text + "There is more, that is not told here: ask about a row of it, or with another depth.\n" : text;
        }
        std::vector<size_t> depths(e->nodes.size());
        JsonWriter w;
        w.begin_object();
        strings(w, "columns", {"node", "parent", "kind", "relation", "row", "rule", "change", "what", "more"});
        w.key("rows").begin_array();
        for (size_t i = 0; i < e->nodes.size(); i++) {
            const Reason& r = e->nodes[i];
            depths[i] = i ? depths[r.parent] + 1 : 0;
            if (depths[i] > down) {
                cut = true;
                continue;
            }
            w.begin_array().value(uint64_t(i));
            if (i) w.value(uint64_t(r.parent));
            else w.null();
            w.value(word_for(r.kind));
            const Reason& of_row = r.kind == Reason::again ? e->nodes[r.same] : r;
            if (of_row.relation) w.value(m_.declared().rels[*of_row.relation].name);
            else w.null();
            if (of_row.cells.empty()) w.null();
            else w.value("(" + teller_.cells(of_row, 0, of_row.cells.size()) + ")");
            if (r.kind == Reason::derived || r.kind == Reason::nearly || r.kind == Reason::candidate || r.kind == Reason::rival) w.value(r.rule);
            else w.null();
            if (r.change) w.value(r.change == 'm' ? "may" : ee::sign_text(r.change));
            else w.null();
            if (r.kind == Reason::again) w.value("node " + std::to_string(r.same));
            else if (!r.what.empty()) w.value(r.what);
            else w.null();
            if (r.more) w.value(true);
            else w.null();
            w.end_array();
        }
        w.end_array();
        if (e->unfit) w.key("other_heads").value(uint64_t(e->unfit));
        if (cut) w.key("deeper").value(true);
        w.end_object();
        return w.take();
    }

    Answer program(const Object& args)
    {
        const auto relation = text_of(args, "relation");
        if (!relation) return std::unexpected(relation.error());
        const auto after = number_of(args, "after", 0);
        if (!after) return std::unexpected(after.error());
        const auto limit = limit_of(args);
        if (!limit) return std::unexpected(limit.error());
        const auto& rels = m_.declared().rels;
        std::optional<size_t> only;
        if (*relation) {
            const int r = m_.declared().find_rel(**relation);
            if (r < 0) return wrong("relation '" + **relation + "' is not declared");
            only = size_t(r);
        }
        const uint64_t from = uint64_t(after->value_or(0));
        JsonWriter w;
        w.begin_object();
        if (!*after) {
            w.key("phases").begin_array();
            for (const auto& p: m_.phases()) {
                if (!p.empty()) w.value(p);
            }
            w.end_array();
            w.key("relations").begin_array();
            size_t told = 0;
            for (size_t r = only.value_or(0); r < (only ? *only + 1 : rels.size()) && told < *limit; r++) {
                const bool own = rels[r].name == "now" || rels[r].name.starts_with("sys_");
                if (rels[r].name.starts_with("by ")) continue;      // what stands beside a relation with a key
                if (own && !only) continue;             // the machine's: by their names
                told++;
                w.begin_object().key("name").value(rels[r].name).key("kind").value(own ? "the machine's" : word_for(rels[r]));
                w.key("columns").begin_array();
                for (const auto& a: rels[r].attrs) w.value(a.name + ": " + type(a));
                w.end_array();
                if (!rels[r].key.empty()) {
                    w.key("key").begin_array();
                    for (const int c: rels[r].key) w.value(rels[r].attrs[size_t(c)].name);
                    w.end_array();
                }
                w.key("rules").value(uint64_t(m_.rules_of(r).size())).end_object();
            }
            w.end_array();
        }
        w.key("rules").begin_array();
        size_t told = 0;
        bool more = false;
        const auto tell = [&](uint64_t n) {
            if (told == *limit) return more = true;
            rule(w, n, true);
            told++;
            return false;
        };
        if (only) {
            const auto rules = m_.rules_of(*only);
            for (auto it = rules.upper_bound(from); it != rules.end() && !tell(*it); ++it) {}
        }
        else {
            for (const uint64_t n: m_.numbers(from)) {
                if (tell(n)) break;
            }
        }
        w.end_array().key("more").value(more).end_object();
        return w.take();
    }

    Answer notes(const Object& args)
    {
        const auto limit = limit_of(args);
        if (!limit) return std::unexpected(limit.error());
        const auto all = m_.notes();
        std::vector<std::string> texts;
        for (const auto& n: all) {
            if (texts.size() == *limit) break;
            texts.push_back(n.text);
        }
        JsonWriter w;
        w.begin_object();
        strings(w, "notes", texts);
        w.key("count").value(uint64_t(all.size())).end_object();
        return w.take();
    }

    Answer take_back()
    {
        if (const auto st = m_.take_back(); !st) return wrong(st.error());
        return "taken back";
    }

    Answer done(const Expected<void>& st)
    {
        if (!st) return wrong(st.error());
        JsonWriter w;
        w.begin_object().key("time");
        if (m_.time()) w.value(*m_.time());
        else w.null();
        w.key("waits").value(m_.waiting()).key("kept").value(uint64_t(m_.history().size())).key("ahead").value(uint64_t(m_.ahead())).end_object();
        return w.take();
    }

    // What came and went since the last suppose().
    std::expected<void, ToolError> differences(JsonWriter& w, std::optional<size_t> only, size_t limit)
    {
        using Rows = std::vector<std::vector<Word>>;
        std::vector<std::pair<size_t, std::array<Rows, 2>>> of;         // came, went
        uint64_t all = 0;
        const auto st = m_.differs(only, [&](size_t rel, auto row, bool there) {
            if (all++ >= limit) return;
            if (of.empty() || of.back().first != rel) of.push_back({rel, {}});
            of.back().second[there ? 0 : 1].emplace_back(row.begin(), row.end());
        });
        if (!st) return wrong(st.error());
        w.key("differs").begin_array();
        for (const auto& [rel, rows]: of) {
            const auto& d = m_.declared().rels[rel];
            w.begin_object().key("relation").value(d.name);
            for (const size_t i: {0, 1}) {
                w.key(i ? "went" : "came").begin_array();
                for (const auto& r: rows[i]) {
                    w.begin_array();
                    for (size_t c = 0; c < r.size(); c++) value(w, d.attrs[c], r[c]);
                    w.end_array();
                }
                w.end_array();
            }
            w.end_object();
        }
        w.end_array().key("row_count").value(all).key("truncated").value(all > limit);
        return {};
    }

    Answer differs(const Object& args)
    {
        const auto relation = text_of(args, "relation");
        if (!relation) return std::unexpected(relation.error());
        const auto limit = limit_of(args);
        if (!limit) return std::unexpected(limit.error());
        std::optional<size_t> only;
        if (*relation) {
            const int r = m_.declared().find_rel(**relation);
            if (r < 0) return wrong("relation '" + **relation + "' is not declared");
            only = size_t(r);
        }
        JsonWriter w;
        w.begin_object();
        if (const auto st = differences(w, only, *limit); !st) return std::unexpected(st.error());
        w.end_object();
        return w.take();
    }

    Answer what_if(const Object& args)
    {
        const auto text = text_of(args, "text");
        if (!text) return std::unexpected(text.error());
        if (!*text) return wrong("text is required");
        const auto time = number_of(args, "time");
        if (!time) return std::unexpected(time.error());
        const auto limit = limit_of(args);
        if (!limit) return std::unexpected(limit.error());
        const auto at = time_of(*time);
        if (!at) return std::unexpected(at.error());
        const auto p = sql::parse_datalog(**text, "what if", &m_.declared(), &library_);
        if (!p) return wrong(p.error());
        if (!p->rels.empty()) return wrong("a declaration stays when what is supposed goes: add it first");
        if (const auto st = m_.suppose(); !st) return wrong(st.error());
        Answer a = supposed(**text, *at, *limit);
        if (const auto st = m_.drop(); !st) return wrong(st.error());
        return a;
    }
    Answer supposed(const std::string& text, int64_t at, size_t limit)
    {
        const Added added = put(text, "what if");
        if (!added.refused.empty()) {
            std::string s = "nothing was tried:";
            for (const auto& r: added.refused) s += "\n" + r;
            return wrong(s);
        }
        JsonWriter w;
        w.begin_object();
        const std::string refused = steps(w, limit, [&](size_t i) { return i == 0 || (i < CHAIN && m_.waiting()); }, [&] { return m_.step(at); });
        if (!refused.empty()) return wrong("refused: " + refused + "All is as it was before what_if.");
        if (const auto st = differences(w, {}, limit); !st) return std::unexpected(st.error());
        w.end_object();
        return w.take();
    }

    Answer history(const Object& args)
    {
        const auto keep = number_of(args, "keep", 0);
        if (!keep) return std::unexpected(keep.error());
        const auto limit = limit_of(args);
        if (!limit) return std::unexpected(limit.error());
        if (*keep) m_.set_history(history_ = size_t(**keep), HISTORY_BYTES);
        const auto kept = m_.history();
        JsonWriter w;
        w.begin_object().key("steps").begin_array();
        for (size_t i = kept.size() - std::min(kept.size(), *limit); i < kept.size(); i++) {
            w.begin_object().key("time").value(kept[i].time).key("given").value(uint64_t(kept[i].given)).end_object();
        }
        w.end_array().key("kept").value(uint64_t(kept.size())).key("keep").value(uint64_t(history_));
        w.key("ahead").value(uint64_t(m_.ahead())).end_object();
        return w.take();
    }

    Answer back(const Object& args)
    {
        const auto steps = number_of(args, "steps", 1);
        if (!steps) return std::unexpected(steps.error());
        const uint64_t n = uint64_t(steps->value_or(1));
        if (const size_t most = m_.behind(); most && n > most) {
            return wrong("there " + (most == 1 ? std::string("is 1 step") : "are " + std::to_string(most) + " steps") + " to go back over" +
                         (m_.suppositions() ? " in the supposition" : "") + ", not " + std::to_string(n) + ". Nothing was gone back over.");
        }
        for (uint64_t i = 0; i < n; i++) {
            if (const auto st = m_.back(); !st) {
                return wrong(std::string(st.error().message()) + (i ? "\nIt went back over " + std::to_string(i) + " of them, to " + done({}).value() : ""));
            }
        }
        return done({});
    }

    Answer forward(const Object& args)
    {
        const auto n = number_of(args, "steps", 1);
        if (!n) return std::unexpected(n.error());
        const auto limit = limit_of(args);
        if (!limit) return std::unexpected(limit.error());
        JsonWriter w;
        w.begin_object();
        if (!m_.ahead()) return wrong(m_.forward().error());
        const size_t many = size_t(n->value_or(1));
        const std::string refused = steps(w, *limit, [&](size_t i) { return i == 0 || (i < many && m_.ahead()); }, [&] { return m_.forward(); });
        w.key("ahead").value(uint64_t(m_.ahead())).end_object();
        if (!refused.empty()) return wrong("refused: " + refused + "The steps before it: " + w.str());
        return w.take();
    }

    Answer limits(const Object& args)
    {
        const auto levels = number_of(args, "levels", 1), work = number_of(args, "work", 1);
        if (!levels || !work) return std::unexpected((levels ? work : levels).error());
        if (*levels) limits_.levels = uint64_t(**levels);
        if (*work) limits_.work = uint64_t(**work);
        m_.set_limits(limits_);
        JsonWriter w;
        w.begin_object().key("levels").value(uint64_t(*limits_.levels)).key("work").value(uint64_t(*limits_.work)).end_object();
        return w.take();
    }
};

}

int run_mcp(const std::string& program, const std::string& file, const std::string& store, const sql::DatalogLibrary& library)
{
    std::unique_ptr<machine::StoredMachine> stored;
    if (!store.empty()) {
        auto s = machine::StoredMachine::open(store, {.reader = deem::reader(library)});
        if (!s) {
            std::cerr << "deem: " << s.error().message() << "\n";
            return 1;
        }
        stored = std::move(*s);
        tell_dropped_point(store, stored->dropped_point());
    }
    const bool is_new = !stored || stored->is_new();
    MachineService service(std::move(stored), library);
    if (!program.empty() && is_new) {
        const auto added = service.put(program, file);
        for (const auto& r: added.refused) std::cerr << "refused: " << r << "\n";
        if (!added.refused.empty()) return 1;
        if (const auto st = service.kept(); !st) {
            std::cerr << "deem: " << st.error().message() << "\n";
            return 1;
        }
    }
    else if (!program.empty()) {
        std::cerr << "deem: " << store << " has its machine, and " << file << " is not taken\n";
    }
    mcp::Server::install_last_gasp_handlers("deem");
    mcp::Server server(service);
    server.serve(std::cin, std::cout);
    return 0;
}

}
