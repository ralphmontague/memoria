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

#pragma once

// Reeve's machine (docs/reeve-design.md, 9): runs a module's functions on the fiber that calls
// it, as blocking code; its frames are on the heap. SQL is run by the session as nested
// statements, as PL/pgSQL's.

#include "actor_host.hpp"
#include "objects.hpp"
#include "path.hpp"
#include "program.hpp"
#include "streams.hpp"
#include "trace.hpp"

#include "../exec/exec.hpp"

#include <memoria/circuit/machine.hpp>
#include <memoria/core/stack/stack.hpp>

#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <unordered_map>

namespace memoria::sql::reeve {

// A run by `reeve_try` or DO, as the session keeps it (11.4).
struct Ran {
    int number{};
    std::string code, report;
    bool kept{}, ok{};
    int64_t us{};
    std::vector<Trace::Step> steps;
    size_t made{};
};

// A session's: its modules compiled and its statements bound. A statement is out of `idle`
// while a run uses it (a function that calls itself in a loop over a query makes another).
struct ServedAll;
struct RulesType;
struct SessionState {
    struct Module_ {
        std::weak_ptr<const Function> source;
        std::shared_ptr<const Function> library;             // its texts of Deem's library
        std::shared_ptr<const Program> program;
    };
    using Stmt_ = std::shared_ptr<NestedStmt>;
    std::map<std::string, Module_, std::less<>> modules;
    std::unordered_map<std::string, std::vector<Stmt_>> idle;   // by the text and the parameters' types
    size_t kept{};
    std::unordered_map<std::string, std::string> rules;         // rules_program's texts, by what they were made of
    std::unordered_map<std::string, std::shared_ptr<const RulesType>> called;    // those that run in a machine, by the same
    std::unordered_map<int64_t, SqlRows> held;                  // the arrays of documents in the statements that run
    int64_t last_held{};
    static constexpr size_t MostKept = 2000, MostRuns = 10;
    Trace* trace{};                   // the watched run's
    Actors* actors{};                 // where they run: a test's; null: at the database's host
    std::unique_ptr<Actors> own_actors;
    using Given = std::map<std::string, std::shared_ptr<const Program>, std::less<>>;
    std::shared_ptr<const Given> given;   // a bench's modules, which its catalog does not have
    std::deque<Ran> runs;             // the last ones
    int last_run{};
    std::shared_ptr<ServedAll> served;                         // the modules as services (served.hpp)
    Stmt_ take(const std::string& key);
    void put(std::string key, Stmt_ s);
};
// Rows given to a statement for the time it runs; it names them by their number,
// `reeve_rows(number)`.
struct HeldRows {
    HeldRows(SessionState& s, SqlRows rows);
    ~HeldRows();
    HeldRows(const HeldRows&) = delete;
    HeldRows& operator=(const HeldRows&) = delete;
    const int64_t number;

private:
    SessionState& state_;
};

SessionState& state_of(Session& s);
SessionState& state_of(std::unordered_map<const void*, std::shared_ptr<void>>& caches);
const SessionState* state_in(const std::unordered_map<const void*, std::shared_ptr<void>>& caches);   // null: none yet

// A module of the database compiled; an error if there is none.
Expected<std::shared_ptr<const Program>> module_named(Ctx& ctx, std::string_view name);
// SECURITY DEFINER, or SET: it runs within Session::with_settings. A task does not, as it commits.
inline bool has_settings(const Function& f) noexcept { return f.definer || !f.config.empty(); }
Expected<void> settings_fit(const Function& f);
Expected<std::shared_ptr<const Program>> module_in(const SessionCatalog& cat, SessionState& state, std::string_view name);

// "is `orders` meant?" of an error that says that a table or a column of `query` is not there.
std::string near_hint(const SessionCatalog& cat, const Error& e, std::string_view query);

class Run {
public:
    // `within`: the run that this one is a part of, whose variables it may give functions to (a test and its actors).
    explicit Run(Ctx& ctx, Run* within = nullptr);
    ~Run();
    Run(const Run&) = delete;
    Run& operator=(const Run&) = delete;

    // A function of a program, by its number in `codes`.
    Expected<Val> call(std::shared_ptr<const Program> p, int code, std::vector<Val> args);
    // A relation's rows, an array of documents.
    Expected<Val> rows(const Val& relation, size_t most = 0);   // 0: all
    Expected<Val> with_rows(const Val& v, std::unordered_map<const Obj*, Val>& read);
    // A value of a type of the program's, as at a call.
    Expected<Val> typed(const Program& p, Val v, const Type& t, const std::string& what) { return as_type(p, v, t, How::call, what); }

    // Why a relation of a set of rules has a row, or has none (why.cpp).
    Expected<std::string> why(const Val& relation, const Val& row);

    // A function that a value is.
    Expected<Val> apply(const Val& fn, std::vector<Val> args);
    // A try of an action: what it has not committed goes with its error.
    Expected<Val> attempt(std::shared_ptr<const Program> p, int code, std::vector<Val> args, ActionRun& a);
    Expected<std::shared_ptr<const Program>> module(std::string_view name) { return module_named(ctx_, name); }
    Expected<SqlType> type_of_column(const Program& p, const Type& t) { return column_type(p, t); }
    Expected<Val> from_sql_to(const Program& p, int actor, const std::string& what, std::vector<Val> args);
    Expected<Val> ask_actor(const Program& p, int actor, const std::string& what, const std::string& id, std::vector<Val> args, bool event);
    // A value of a service's command: what SQL's types without one of the wire's came as, their texts, read (served.cpp).
    Expected<Val> of_text(const Program& p, Val v, const Type& t, const std::string& what);
    // In a task or an action, and in none of its transactions.
    bool between_transactions() const noexcept;
    // Something may be waited for that is not to be held a transaction for: there, in a test, and in the functions without a name that they
    // call. A test's own transaction does not count.
    bool may_wait() const noexcept;
    Unexpected cannot_wait(std::string_view what) const;      // 25001; `what`: "`x` cannot be called"
    // What was done and sent so far, as at the end of a task's statement; an error where a transaction goes on.
    Expected<void> end_transaction();
    // SV2: what a service said of itself kept in the catalog, in a transaction of its own; if it cannot be, it is asked again.
    Expected<void> keep_description(const ForeignServer& of, std::shared_ptr<const ServiceDescription> d);
    // A stream that ends with this run at the latest.
    Val stream(std::string name, std::unique_ptr<StreamSource> from);
    void ended(StreamO& s) noexcept;
    // An object of a service, likewise. It is released if this fails.
    Expected<Val> object(const std::string& service, const std::string& interface, const ServiceObjectId& id, std::shared_ptr<ServiceHold> by, Val stub = {});
    void ended(ObjectO& o) noexcept;
    Expected<void> poll();
    Ctx& ctx() noexcept { return ctx_; }
    Session& session() noexcept { return session_; }

    bool testing{};                   // a test's run: no transaction of its own ends
    StepHost* step_host{};            // of a handler, and of what it calls
    ActionRun* action{};              // of an action, likewise

private:
    static constexpr size_t MaxFrames = 10000;
    struct Frame {
        const Program* program;
        const Code* code;
        size_t pc{};
        size_t base{};                // its variables on the stack
        size_t below{};               // the stack's size when it is left
        std::vector<Val> cells;       // a closure's
        int64_t began{};              // a watched one's
    };
    struct Handler {
        size_t frames;                // the frames when it was made
        size_t stack;
        size_t pc;                    // 0: `transaction { .. }`
        enum Sub : uint8_t { none, wanted, begun } sub{};
        bool task{};                  // of a task's own statements
        uint64_t number{};
        uint64_t sent{};              // messages before it
    };
    struct Iter;
    struct Text {                     // a statement composed
        std::string text;
        std::vector<Value> params;
        std::vector<SqlType> types;
        TextPool pool;
        std::vector<std::unique_ptr<HeldRows>> held;         // of the arrays of documents in it
        std::vector<std::pair<uint32_t, uint32_t>> closed;   // where the captured relations stand in it
    };
    enum class How : uint8_t { call, cast, inside };

    Ctx& ctx_;
    Session& session_;
    SessionState& state_;
    std::vector<Val> stack_;
    std::vector<Frame> frames_;
    std::vector<Handler> handlers_;
    std::map<std::pair<const Program*, int>, Val> consts_;
    std::vector<std::shared_ptr<const Program>> held_;   // the programs of this run
    std::map<const Schema*, ShapeP> shapes_;
    struct Line { const Code* code{}; int line{}; } last_;   // of an error's CONTEXT
    static constexpr size_t MostLines = 40;
    bool ran_{};                      // the task's transaction has something in it
    bool wrote_{};                    // it may have changed something
    uint32_t ticks_{};
    size_t made_{};                   // by as_type: bytes, about; a part that stands in many places is made for each
    Expected<void> make(size_t values);
    int undoes_{};                    // `error_of`s around, whose work is undone
    std::set<StreamO*> streams_;      // that have not ended
    std::set<ObjectO*> objects_;      // that have not been given back
    Cell* cells_{};                   // that are there
    Run* const within_;
    Cell* cell() { auto* c = new Cell; c->link(cells_); return c; }
    Trace* const trace_;
    const int depth_;                 // of its first call in the watched run

    // Watched: each variable set is written down.
    template <bool Watched> Expected<void> loop(size_t down_to);
    Expected<void> step(Frame& f, const Ins& i);
    Expected<bool> caught(Error& e, size_t down_to);
    Expected<void> leave(Handler h, bool rollback);

    Val take()
    {
        Val v = std::move(stack_.back());
        stack_.pop_back();
        return v;
    }
    void push(Val v) { stack_.push_back(std::move(v)); }
    std::vector<Val> take(size_t n);
    // The arguments are on the stack; `below`: how much more of it the call takes away.
    Expected<void> enter(const Program& p, int code, size_t args, std::vector<Val> cells = {}, size_t below = 0);
    Expected<Val> nested(const Program& p, int code, std::vector<Val> args, std::vector<Val> cells = {});
    const Program& hold(std::shared_ptr<const Program> p);

    // ---- What a watched run writes down (vm_trace.cpp)
    void step(const Frame& f, Pos at, const char* kind, std::string name, std::string value, int64_t rows = -1, int64_t us = -1);
    void called();
    void set(const Frame& f, const Ins& i);
    void failed(const Error& e, bool taken);
    void place(const Frame& f);       // of an error that goes out of it

    Expected<bool> truth(const Val& v);
    Expected<Val> binary(BinOp op, const Val& a, const Val& b);
    Expected<Val> negated(const Val& v);
    Expected<Val> field(const Val& v, const std::string& name, bool optional);
    Expected<Val> index(const Val& a, const Val& i);
    Expected<Val> slice(const Val& a, const Val* lo, const Val* hi);
    Expected<Val> make(const Make& m, bool doc);
    Expected<Val> iterator(Val of);
    Expected<bool> next(Iter& it, bool two);   // pushes the key (two) and the value
    // ---- streams (streams.cpp)
    Expected<void> read(StreamO& s);           // it is read from here on; an error if it was
    Expected<std::optional<Val>> next_of(StreamO& s);
    Expected<Val> gathered(StreamO& s);
    Expected<Val> result_of(StreamO& s, const std::string& what, size_t args);
    Expected<bool> matches(const Pattern& p, const Val& v, Frame& f);
    void bind(const Var& v, Val x, Frame& f);
    Expected<Val> builtin(BI b, std::vector<Val> a);
    Expected<Val> constant(const Program& p, int no);
    Expected<Val> aggregate(BI b, const std::vector<Val>& of);
    Expected<void> call_module(const std::string& module, const std::string& name, size_t args, bool task);
    Expected<Val> ruleset(const Program& p, int rules, std::vector<Val> args);

    // ---- actors (vm_actor.cpp)
    Expected<void> actor_step(Frame& f, const Ins& i);
    // A method of a service, or of its object `of`, with the arguments on the stack.
    Expected<void> service_step(const Ins& i, const std::string& service, Val of, const std::string& method, std::vector<Val> args);
    Expected<Actors*> actors();
    Expected<EventMessage> to_actor(const Program& p, const std::string& event, size_t args);
    Expected<Val> actor_builtin(BI b, std::vector<Val> a);
    uint64_t mark() const;
    void back(uint64_t mark);
    Expected<void> wrote();           // a statement that may write has run

    // ---- types
    // `what` the value is, for an error: "the result", an argument's name.
    Expected<Val> as_type(const Program& p, const Val& v, const Type& t, How how, std::string_view what);
    std::optional<Expected<Val>> as_one(const Program& p, const Val& v, const Type& t, How how, const Path& path);
    Deep<Expected<Val>> as_parts(HeapStack& stack, const Program& p, const Val& v, const Type& t, How how, const Path& path);
    Deep<Expected<Val>> as_schema(HeapStack& stack, const Program& p, const Val& v, const Schema& s, const Path& path);
    Expected<Val> as_scalar(Val v, SqlType t, How how, const Path& path, const std::string& name);
    Expected<bool> one_of_text(const Program& p, Val& v, const Type& t, const Path& path);
    Deep<Expected<void>> parts_of_text(HeapStack& stack, const Program& p, Val& v, const Type& t, const Path& path);
    Deep<Expected<Val>> with_rows_in(HeapStack& stack, const Val& v, std::unordered_map<const Obj*, Val>& read);
    Expected<ShapeP> shape_of(const Program& p, const Schema& s);
    Expected<std::pair<const Program*, const Schema*>> schema_of(const Program& p, std::string_view name);
    Expected<SqlType> column_type(const Program& p, const Type& t);

    // ---- SQL
    Expected<Val> sql(Frame& f, const SqlPiece& p);
    Expected<void> value_text(const Val& v, Text& out);
    Expected<void> relation_text(const Val& v, Text& out, bool target);
    Expected<void> query_text(const RelationO& r, Text& out);
    struct RulesIn {                  // what a set of rules was given
        std::vector<RulesTable> tables;
        std::vector<SqlArg> args;     // the captured values
        std::vector<SqlType> types;   // theirs
    };
    Expected<RulesIn> rules_input(const RulesetO& r, TextPool& pool);
    static std::string rules_key(const RulesetO& r, int derived, const RulesIn& in);
    Expected<void> rules_query(const RulesetO& r, int derived, Text& out);
    // The same in a machine (rules_call.cpp): what it is made of, one with what the rules are given, the rows of one relation.
    Expected<std::shared_ptr<const RulesType>> rules_type(const RulesetO& r, int derived, const RulesIn& in);
    Expected<std::unique_ptr<circuit::Machine>> rules_machine(const RulesetO& r, const RulesType& t, const RulesIn& in, TextPool& pool);
    Expected<void> rules_rows(const RulesetO& r, int derived, Text& out);
    Expected<ShapeP> columns(const Val& relation);
    // Runs it: its rows are the iterator's.
    static std::string key_of(const Text& t);
    Expected<void> type_empties(Text& t);
    Expected<Val> run(Text& t, size_t max_rows, bool reads);
    Expected<Val> open(const Val& relation, size_t max_rows);
    Expected<Val> gathered(Iter& it);
    Expected<Val> outcome(Iter& it);
    Expected<Val> scalar_sql(std::string_view text, std::span<const Val> args, bool reads = true);
    Expected<void> before_write(bool write = true, std::string_view text = {});
    Expected<void> may_write() const;
    Expected<void> transaction_end(bool rollback);
    Expected<void> transaction_begin(bool write, std::string_view text);
};

// A function's name with its module's; a piece of code's own.
std::string name_of(const Program& p, const Code& c);

// A program's error as SQL's: its kind (an SQLSTATE as it is, else P0001 with the kind in the
// DETAIL, a JSON document), and back: @{kind, message, data, hint, where}.
Unexpected raised(std::string_view kind, std::string message, const Val& data, std::string_view hint = {});
// One of another database's program: for SQL a P0001 whatever its kind, as nothing went wrong here.
Unexpected raised_there(std::string_view kind, std::string message, const Val& data, std::string detail, std::string_view hint);
Expected<Val> error_value(const Error& e);
std::string error_kind(const Error& e);            // empty: not a program's

// Whether a service gets a value of the type as SQL's text of it; whether a schema is one of its interface's, or a document of any form.
std::optional<SqlType> scalar_type(std::string_view name) noexcept;      // a type of SQL's by its name here
bool sent_as_text(TypeId t) noexcept;
bool sent_as_schema(const std::string& module, const Schema& s) noexcept;

}
