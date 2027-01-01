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

// The row engine (sql-exec): functions, bound expressions, plans, a
// statement's run (Ctx, Session), partitions' routing, the JIT.

#pragma once

#include "../catalog/functions.hpp"
#include "../catalog/session_calls.hpp"
#include "../core/vocab.hpp"
#include "json_ops.hpp"

namespace memoria::sql {

struct BExpr;
struct Ctx;
struct Cursors;
struct FkDeferred;
struct GinRead;
struct JsonExprSpec;
struct KeyedRead;
struct RecursionSpec;
struct PartRead;
struct PartRoute;
struct Plan;
struct OrderRead;

}   // namespace memoria::sql

namespace memoria::sql {

// aclexplode(aclitem[]) (CL7): an array's rows (a privilege a row, the items in order, the
// privileges in their bits' order).
Expected<std::vector<std::vector<Value>>> aclexplode_rows(const Value& acl, Ctx& ctx);

// pg_options_to_table(text[]) (PB5): "name=value" items split at the first '=' (none: the
// value NULL), a NULL item skipped.
std::vector<std::vector<Value>> options_table_rows(const Value& opts, TextPool& pool);

using PlanP = std::shared_ptr<Plan>;

// PostgreSQL's largest value, MaxAllocSize (1 GB - 1): a string longer is
// 54000 before it is made (Q-R8: lpad of 2^31 ended in std::bad_alloc).
inline constexpr size_t MaxValueBytes = (size_t(1) << 30) - 1;

inline Unexpected too_long()
{
    return sql_error("54000", std::format("requested length too large: the largest value is {} bytes", MaxValueBytes));
}

struct BExpr {
    // The binder's interface (docs/sql-l4-design.md, "P4 and P5: the way", S1): lib/analyze
    // names no field of a scalar but goes through these, so that an L4 node can stand behind
    // the same names (S3). The row engine reads the fields.
    BK get_kind() const noexcept { return kind; }
    const SqlType& get_type() const noexcept { return type; }
    const Value& get_val() const noexcept { return val; }
    int get_index() const noexcept { return index; }
    Fn get_fn() const noexcept { return fn; }
    DlFn get_dl() const noexcept { return dl; }
    bool get_negated() const noexcept { return negated; }
    bool get_flag() const noexcept { return flag; }
    uint8_t get_coll_how() const noexcept { return coll_how; }
    bool get_coll_set() const noexcept { return coll_set; }
    uint16_t get_coll() const noexcept { return coll; }
    uint16_t get_coll_a() const noexcept { return coll_a; }
    uint16_t get_coll_b() const noexcept { return coll_b; }
    uint32_t get_coll_pos() const noexcept { return coll_pos; }
    uint32_t get_coll_pos2() const noexcept { return coll_pos2; }
    const std::vector<BExprP>& get_args() const noexcept { return args; }
    const BExprP& get_else() const noexcept { return else_; }
    const BExprP& get_lhs() const noexcept { return lhs; }
    const std::vector<BExprP>& get_items() const noexcept { return items; }
    const PlanP& get_sub() const noexcept { return sub; }
    uint64_t get_key() const noexcept { return key; }
    const std::string& get_name() const noexcept { return name; }
    const std::shared_ptr<const JsonExprSpec>& get_jspec() const noexcept { return jspec; }
    const FunctionP& get_ufn() const noexcept { return ufn; }

    void set_kind(BK x) noexcept { kind = x; }
    void set_type(const SqlType& x) noexcept { type = x; }
    void set_type_coll(uint16_t x) noexcept { type.coll = x; }
    void set_val(const Value& x) noexcept { val = x; }
    void set_index(int x) noexcept { index = x; }
    void set_fn(Fn x) noexcept { fn = x; }
    void set_negated(bool x) noexcept { negated = x; }
    void set_flag(bool x) noexcept { flag = x; }
    void set_coll_how(uint8_t x) noexcept { coll_how = x; }
    void set_coll_set(bool x) noexcept { coll_set = x; }
    void set_coll(uint16_t x) noexcept { coll = x; }
    void set_coll_ab(uint16_t a, uint16_t b) noexcept { coll_a = a; coll_b = b; }
    void set_coll_pos(uint32_t x) noexcept { coll_pos = x; }
    void set_coll_pos2(uint32_t x) noexcept { coll_pos2 = x; }
    // The arguments, all of them: a node's do not grow (an L4 sequence is written once).
    void set_args(std::vector<BExprP> x) noexcept { args = std::move(x); }
    void set_arg(size_t i, BExprP x) noexcept { args[i] = std::move(x); }
    void set_else(BExprP x) noexcept { else_ = std::move(x); }
    void set_lhs(BExprP x) noexcept { lhs = std::move(x); }
    void set_items(std::vector<BExprP> x) noexcept { items = std::move(x); }
    void set_sub(PlanP x) noexcept { sub = std::move(x); }
    void set_key(uint64_t x) noexcept { key = x; }
    void set_name(std::string x) noexcept { name = std::move(x); }
    void set_jspec(std::shared_ptr<const JsonExprSpec> x) noexcept { jspec = std::move(x); }
    void set_ufn(FunctionP x) noexcept { ufn = std::move(x); }

    BK kind{};
    SqlType type{};
    Value val;
    int index{};
    Fn fn{};
    DlFn dl{};
    bool negated{};
    bool flag{};
    // G15 (docs/sql-pg-gaps-design.md): the collation its function compares
    // or maps by (PostgreSQL's inputcollid; CollIndeterminate: two implicit
    // ones met); its own (type.coll) strength; a conflict's two collations
    // (CollConflict, CollClash); coll_set: COLLATE's, not derived again.
    uint8_t coll_how{};
    bool coll_set{};
    uint16_t coll{};
    uint16_t coll_a{}, coll_b{};
    // Where its collation comes from (a COLLATE's, the expression's own) and,
    // in a conflict, where the second one does: the errors' positions.
    uint32_t coll_pos{}, coll_pos2{};
    std::vector<BExprP> args;
    BExprP else_;
    BExprP lhs;
    std::vector<BExprP> items;   // in_sub of a row value: its items (lhs empty)
    PlanP sub;
    uint64_t key{};      // equal expressions, equal keys (same_node; analyze/scalar_ops.hpp)
    std::string name;    // a column's qualified name, for messages
    std::shared_ptr<const JsonExprSpec> jspec;   // BK::json_expr's
    FunctionP ufn;       // Fn::user's function
};

// A node of its own, equal to `e` (to be changed).
// A scalar of `like`'s representation.
inline BExprP new_scalar_like(const BExprP&, BK k, const SqlType& t)
{
    auto e = std::make_shared<BExpr>();
    e->set_kind(k);
    e->set_type(t);
    return e;
}
// Its first `n` arguments replaced by `f` of them (the scalar one's own: a clone).
template <class F> void map_args(BExprP& e, size_t n, F f)
{
    for (size_t i = 0; i < n; i++) e->set_arg(i, f(e->get_args()[i]));
}
inline const void* node_id(const PlanP& p) noexcept { return p.get(); }
inline BExprP clone(const BExprP& e) { return std::make_shared<BExpr>(*e); }

using AggSpec = AggSpecT<BExprP>;

// The plan's tree, a line a node (EXPLAIN).
std::vector<std::string> explain(const struct Plan& p);

// A call of a C++ function (Function::native).
Expected<Value> native_call(const Function& f, std::span<const Value> args, Ctx& ctx);

Expected<std::vector<std::vector<Value>>> native_call_rows(const Function& f, std::span<const Value> args, Ctx& ctx);

Expected<bool> run_external(const Plan& p, std::span<const Value> row, Ctx& ctx,
                            const std::function<Expected<bool> (std::span<const Value>)>& sink);

using WinBound = WinBoundT<BExprP>;

using WinSpec = WinSpecT<BExprP>;

enum class LookupMode: uint8_t { join, semi, anti };

// What a read of a recursion's relation sees: all rows that were there when the round began, those of the last round, those before them.
enum class Round: uint8_t { all, fresh, before };

// A set-returning function of a select list (docs/sql-pg-compat-design.md, P3).
using JsonTableSpec = JsonTableSpecT<BExprP>;

// The rows of JSON_TABLE (eval.cpp): `args` its context item (jsonb) and PASSING's values.
Expected<std::vector<std::vector<Value>>> json_table_rows(const JsonTableSpec& spec, std::span<const Value> args, Ctx& ctx);

using SrfCall = SrfCallT<BExprP>;

struct Plan {
    // The binder's interface (docs/sql-l4-design.md, S2), as BExpr's: it makes a node by
    // lib/analyze/relation.hpp's makers and changes only what these set.
    PK get_kind() const noexcept { return kind; }
    const std::vector<SqlType>& get_types() const noexcept { return types; }
    const std::vector<std::string>& get_names() const noexcept { return names; }
    const std::vector<ColumnOrigin>& get_origins() const noexcept { return origins; }
    const std::vector<bool>& get_coll_explicit() const noexcept { return coll_explicit; }
    const PlanP& get_in() const noexcept { return in; }
    const PlanP& get_in2() const noexcept { return in2; }
    std::vector<PlanP> get_inputs() const
    {
        std::vector<PlanP> r;
        if (in) r.push_back(in);
        if (in2) r.push_back(in2);
        r.insert(r.end(), inputs.begin(), inputs.end());
        return r;
    }
    const std::shared_ptr<std::vector<uint8_t>>& get_cols_used() const noexcept { return cols_used; }
    const std::vector<std::vector<BExprP>>& get_rows() const noexcept { return rows; }
    const BExprP& get_pred() const noexcept { return pred; }
    const std::vector<BExprP>& get_exprs() const noexcept { return exprs; }
    const std::vector<BExprP>& get_exprs2() const noexcept { return exprs2; }
    JoinKind get_join() const noexcept { return join; }
    int get_cte() const noexcept { return cte; }

    void set_name(size_t i, std::string x) noexcept { names[i] = std::move(x); }
    void set_origins(std::vector<ColumnOrigin> x) noexcept { origins = std::move(x); }
    void set_cols_used(std::shared_ptr<std::vector<uint8_t>> x) noexcept { cols_used = std::move(x); }
    void set_pred(BExprP x) noexcept { pred = std::move(x); }   // a LATERAL join's ON

    PK kind{};
    std::vector<SqlType> types;
    std::vector<std::string> names;
    std::vector<ColumnOrigin> origins;   // a SELECT's: its columns' (empty: none)
    std::vector<bool> coll_explicit;     // G15: a set operation's columns whose collation is explicit
    PlanP in, in2;
    std::vector<PlanP> inputs;   // program: a plan a .table (V-a)
    std::string program;         // program: its text; kept: the relation's name
    // program: asked for its rows whose columns `bind_cols` have the values `exprs` (V-f). Null: it gives all.
    std::shared_ptr<const class ProgramQuestion> question;
    std::shared_ptr<Table> table;
    // A table scan's columns the query reads (the binder marks them as it
    // resolves names); the others are not decoded. Null: all.
    std::shared_ptr<std::vector<uint8_t>> cols_used;
    bool series{};   // range: generate_series (to included, step 1, a zero step an error)
    bool unnest{};    // PK::range: unnest(exprs[0]), the array's elements (docs/sql-pg-compat-design.md, P1)
    std::vector<SrfCall> srfs;   // project_set's
    std::vector<std::vector<BExprP>> rows;
    BExprP pred;
    // filter: `pred` reads nothing of the input's rows; it is computed once, before the input is run, which is not
    // when it is not true (docs/sql-plan-conditions-design.md, P2).
    bool once{};
    std::vector<BExprP> exprs, exprs2;
    std::vector<AggSpec> aggs;
    std::vector<bool> desc;
    std::vector<bool> nulls_first;
    JoinKind join{};
    SetOp setop{};
    bool all{};
    BExprP limit, offset;
    // sort: under a LIMIT its rows are read in this index's order (docs/sql-top-n.md, "An index's order").
    std::shared_ptr<const OrderRead> order;
    bool with_ties{};   // limit: the rows tied with the last given on `exprs` too (X-R4)
    int ndistinct{};
    int cte{};
    // lookup
    Relation* rel{};
    Round round{};
    // relation, lookup, recursion: the recursion, the same one in all nodes of a plan that are of it.
    std::shared_ptr<const RecursionSpec> recursion;
    int asked{-1};                  // relation: the relation of its questions, into which the values `exprs` go before it is read
    LookupMode mode{};
    std::vector<uint32_t> key_cols;
    std::vector<uint32_t> take;
    std::vector<std::pair<uint32_t, uint32_t>> equal;
    std::vector<WinSpec> wins;
    std::shared_ptr<const External> ext;
    int32_t pattern{-1};
    std::vector<uint32_t> bind_cols;
    uint64_t index{};                 // scan: the index container (C5), 0 none
    std::shared_ptr<const GinRead> gin;   // scan: by a GIN index (`index` its container)
    BExprP lo, hi;                    // scan by an index: the range of the column after bind_cols
    bool lo_strict{}, hi_strict{};
    std::vector<BExprP> in_items;     // scan by an index: or that column's values (IN)
    // scan of a table, or PK::kept: by an index that the statement makes for itself (docs/sql-plan-conditions-design.md, P3).
    std::shared_ptr<const KeyedRead> keyed;
    // join, bind_join, lateral, lookup: one match of a left row is enough (as_a_set).
    bool first{};
    bool found{};                     // scan by an index: whether there is a row is all that is asked; it is given with no values, unread
    bool keep_build{};                // join: its right side gives the same rows in each run; the hash table is kept from the second on (P5)
    int64_t reads{-1};                // kept: the rows of the tables below it, estimated
    int64_t est{-1};                  // a scan by an index, a filter: its rows as the planner has them; -1: it does not say
    // scan of a partitioned table (P1e E2): its leaves pruned, each by its
    // index or its scan; none: every leaf's scan.
    std::shared_ptr<const PartRead> part;
    // Set by jit_compile: this node is the top of a compiled fragment.
    std::shared_ptr<JitFragment> jit;
    mutable int64_t index_slot{-1};   // lookup: the relation's index of key_cols
    // aggregate: count(*)s only, of `in`, a table's whole scan: the table's
    // row count, its containers' sizes (Storage::row_count).
    bool count_rows{};
};

// An index's leading columns bound by equalities: the index, the columns, their
// values, and the rows estimated. ctr 0: none.
// A scan by a GIN index (docs/sql-gin-design.md, G3): `col op query`, the rows of the
// query's entries; the conjunct stays as the filter above (the recheck).
struct GinRead {
    uint64_t ctr{};
    uint8_t opclass{};    // GinOpclass
    uint8_t strategy{};   // GinStrategy
    uint32_t col{};       // UINT32_MAX: an expression's index (FTS4)
    BExprP query;         // over no slots of the table
    std::string index;    // the index's name (EXPLAIN's)
};

// Of the table's row the keys, of the frame their values, each pair of types equal by hash_values. The rows with them are
// asked for; the equalities stay conditions of the reader's.
struct KeyedRead {
    std::vector<BExprP> keys, vals;
};

// A sort's keys are the order of an index of the one table that its rows are of: that index, and its columns; the values
// for the first of them are the scan's equalities, and the bounds of the next one the scan's.
struct OrderRead {
    uint64_t ctr{};
    std::vector<uint32_t> eq;     // the scan's `exprs` in the order of the index's columns
    bool backward{};
    std::string cols;             // the columns that order (EXPLAIN's)
};

struct IndexRead {
    uint64_t ctr{};
    std::vector<uint32_t> cols;   // bound by equalities; then the range's column, when lo or hi
    std::vector<BExprP> vals;
    BExprP lo, hi;                // the range of the column after the equalities
    bool lo_strict{}, hi_strict{};
    std::vector<BExprP> in_items; // or its values (IN): a lookup each
    int64_t est{};
};

// A conjunct `column op value` (op: eq, lt, le, gt, ge; the column on the
// left), or `column IN (items)` (op eq, items).
struct ColumnBound {
    uint32_t col{};
    Fn op{};
    BExprP val;
    std::vector<BExprP> items;
};

// The row ids an index read finds (C5): the leading columns equal to `eq`'s
// values, then the next column within [lo, hi] or one of `in_items`; over
// `outer`; sorted, without repeats.
Expected<std::vector<int64_t>> index_row_ids(StoreAccess& st, uint64_t ctr, const std::vector<BExprP>& eq,
                                             const BExprP& lo, bool lo_strict, const BExprP& hi, bool hi_strict,
                                             const std::vector<BExprP>& in_items, RowRef outer, Ctx& ctx);

struct SubResult {
    bool done{};
    Value scalar;               // its string in the statement's pool
    bool exists{};
    RowSet set;                 // IN's values (rows of a row value's IN without NULLs)
    bool has_null{};
    std::vector<Row> partial;   // a row value's IN: the rows with NULLs, their strings in the cache's pool
    // SS4e (docs/session-store-design.md 5.3): IN's values past work_mem, `set` then empty.
    std::shared_ptr<HashedSpill> big;
};

// A subquery's results by its correlation values (6.3): the keys in a RowSet,
// a result per key. SS4e: past work_mem emptied and filled again.
struct SubCache {
    RowSet keys;
    std::vector<std::unique_ptr<SubResult>> results;
    TextPool pool;              // the results' strings
    size_t bytes{};             // the results' (about)
    uint32_t running{};         // results being made (a nested evaluation of the same subquery)
};

// A keyed scan's index: the pairs (hash of the key, row id), sorted. Made when its runs have read as many rows as the
// table has.
struct KeyedIndex {
    int64_t rows{-1};                     // the table's
    int64_t read{};
    std::shared_ptr<class Places> at;     // lib/exec/places.hpp; null: not yet
};

// A scan while the sort above it asks for its rows in an index's order. They come so until too many were read in vain; the
// rest then comes as from any scan, and the sort sorts it: all of it is after what was given.
struct OrderedScan {
    const OrderRead* by{};
    bool in_order{};              // the scan says so when it begins
    size_t wanted{};              // the rows that came to the sort so
};

// A join's right side, its rows (with the keys that are not its columns after them) and their index.
struct JoinBuild {
    Rows rows;
    RowIndex index;
};

struct KeptBuild {
    uint32_t runs{};
    std::shared_ptr<const JoinBuild> build;
    // Past work_mem: the rows kept apart with an index by the keys, when the rows of the last run's other side were few beside them.
    bool large{};
    uint64_t left{}, right{};
    std::shared_ptr<struct KeptRead> apart;
};

struct Ctx {
    StoreAccess* st;                      // none for Datalog (5.5)
    TextPool& pool;
    const std::vector<Value>& params;
    std::vector<const Value*> corr;   // the correlation frames' values
    std::unordered_map<const BExpr*, SubCache> subs;
    // A recursive CTE's work table: rows [from, to) of its log.
    struct WorkTable {
        const Rows* rows{};
        size_t from{}, to{};
        // SS6d: an iteration's rows past work_mem, all of the spill's.
        SpillFile* spill{};
        const RowCodec* codec{};
    };
    std::unordered_map<int, WorkTable> worktables;
    DlState* dl{};                    // of a Datalog program's run
    std::shared_ptr<DlState> dl_own;  // of a query that has Datalog's functors: made when one asks for it
    DlState& dl_state();
    std::unordered_map<const Plan*, KeyedIndex> keyed;
    std::unordered_map<const Plan*, KeptBuild> builds;
    std::unordered_map<const RecursionSpec*, std::shared_ptr<struct Recursion>> recursions;      // lib/exec/recursion.hpp
    std::unordered_map<const Plan*, std::shared_ptr<struct KeptRead>> kept;       // PK::kept (lib/exec/kept.hpp)
    std::unordered_map<const Plan*, OrderedScan> ordered;
    bool release_rows{};              // W1: rows given in loops release their consumers' strings (a SELECT's)
    int64_t work_mem{};               // W2: the bytes an operator keeps before it spills (docs/sql-work-mem.md); 0: no bound
    int64_t now{INT64_MIN};           // now(): the statement's first call's clock (a timestamptz)
    // statement_timestamp(): now()'s until a procedure's COMMIT starts another
    // transaction (F6: now() then that one's).
    int64_t stmt_now{INT64_MIN};
    Session* session{};               // none for Datalog
    std::vector<Notice>* notices{};   // the statement's warnings (S2); none: dropped
    // R2: pg_trgm's three thresholds as the session had them at their first
    // use in the statement (set_config and set_limit forget them; pg_trgm.cpp).
    std::array<double, 3> trgm_limits{};
    bool trgm_limits_read{};
    // transaction_read_only, read at the statement's first nextval/setval (S-R8:
    // read at each, 60% of a nextval's cost).
    std::optional<bool> read_only;
    // The session's TimeZone (UTC without a session), parsed when first asked for.
    const TimeZone& zone();
    std::optional<TimeZone> zone_;

    // The statement's interrupt (docs/sql-interrupt.md): polled every
    // TICKS rows a source gives. None: never interrupted.
    Interrupt* interrupt{};
    std::chrono::steady_clock::time_point deadline{std::chrono::steady_clock::time_point::max()};
    // P6: when the statement next lets the thread's other fibers run (at a
    // poll); the epoch: not yet started.
    std::chrono::steady_clock::time_point next_yield{};
    uint32_t ticks{};
    static constexpr uint32_t TICKS = 1024;

    // A row given: true every TICKS rows, when the interrupt is to be polled
    // (`if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }`).
    bool due() noexcept { return (++ticks & (TICKS - 1)) == 0; }
    // A row written (P-R4): a write costs some microseconds a row, a read
    // some nanoseconds; polled every WRITE_TICKS so a slice of a few hundred
    // microseconds is seen (at TICKS a long UPDATE kept its thread 13 ms).
    static constexpr uint32_t WRITE_TICKS = 32;
    bool due_write() noexcept { return (++ticks & (WRITE_TICKS - 1)) == 0; }
    Expected<void> poll_interrupt();
    // P1e: where check_row puts a partitioned target's route (the writer's,
    // for the row it checks next); none: not kept.
    PartRoute* route_out{};
    // P1c3: the leaf check_row's route reaches, known (the row routed before
    // its BEFORE triggers, its keys unchanged by them); 0: routed by check_row.
    uint64_t route_leaf{};
    // E2: enable_partition_pruning, read at the statement's first pruning.
    std::optional<bool> part_pruning;
    // V-a: the rows of the Datalog programs the statement has run (PK::program): once each.
    std::unordered_map<const Plan*, std::shared_ptr<const Rows>> programs;
    // V-f: those that are asked, with what they have derived so far.
    std::unordered_map<const Plan*, std::shared_ptr<class ProgramAnswers>> answers;
};

// A value to a reg type (CAST, a reg type's input): an OID gets its name, a
// name is looked up in the statement's catalog.
Expected<Value> reg_in(const Value& v, TypeId t, Ctx& ctx);

// H-R5: whether the search path finds the function by its name and types (format_procedure's test).
bool function_on_path(StoreAccess& st, const Function& f);

   // eval.cpp
using Sink = std::function<Expected<bool> (RowRef)>;

// V-f (docs/sql-datalog-views-design.md, 16): a Datalog program made for a question, its output's
// rows by the values of some of its columns.
class ProgramAnswers {
public:
    virtual ~ProgramAnswers() = default;
    // The output's rows with these values, in the order of `p.bind_cols`.
    virtual Expected<bool> give(RowRef values, Ctx& ctx, const Sink& sink) = 0;
};

class ProgramQuestion {
public:
    virtual ~ProgramQuestion() = default;
    // A table's rows by the values of some of its columns, its plan's frame.
    struct Read {
        size_t table{};
        std::vector<uint32_t> cols;
        PlanP plan;
    };
    std::vector<Read> reads;
    std::vector<bool> whole;            // a table: whether it is read whole at the start
    // `p`, the plan that has the question, outlives what is started.
    virtual Expected<std::shared_ptr<ProgramAnswers>> start(const Plan& p, Ctx& ctx) const = 0;
};

// A table's rows by the values of its columns, the plan's frame; null: not for less than all.
using ProgramRead = std::function<Expected<PlanP>(size_t table, const std::vector<uint32_t>& cols)>;

// The engine of Datalog stands above this module: who makes sessions sets it.
struct ProgramEngine {
    // V-a: runs a program (PK::program) over its inputs: its output's rows.
    Expected<std::shared_ptr<const Rows>> (*run)(const Plan& p, Ctx& ctx);
    // The program made for the question of `p.bind_cols`; null: to be run whole.
    Expected<std::shared_ptr<const ProgramQuestion>> (*question)(const Plan& p, const ProgramRead& read);
};
void set_program_engine(const ProgramEngine* engine) noexcept;
const ProgramEngine* program_engine() noexcept;

// A row given in a loop (docs/sql-work-mem.md, W1): when the statement
// releases (a SELECT's), the strings its consumers made for it are dropped
// after its sink returns; a consumer that keeps a value copies it.
inline Expected<bool> give(const Sink& sink, RowRef r, Ctx& ctx)
{
    if (!ctx.release_rows) return sink(r);
    const size_t m = ctx.pool.mark();
    auto res = sink(r);
    ctx.pool.release(m);
    return res;
}

// Pushes the plan's rows into the sink; false when the sink stopped it.
Expected<bool> run(const Plan& p, Ctx& ctx, const Sink& sink);
// It is changes_of.
bool listens(const Plan& p) noexcept;

Expected<Value> eval(const BExpr& e, RowRef row, Ctx& ctx);

// A predicate's value: true only for a true (NULL is false).
Expected<bool> eval_pred(const BExpr& e, RowRef row, Ctx& ctx);

enum class JitMode: uint8_t { off, on, auto_ };

// MEMORIA_SQL_JIT: off, on or auto (the default; also when the build has no JIT: off).
JitMode jit_mode_from_env() noexcept;

bool jit_available() noexcept;

// Compiles the fragments of a plan's tree (the nodes' `jit`); false when
// nothing was compiled (no JIT in the build, or no fragment worth it).
bool jit_compile(Plan& root);

// The same for several plans, in one module (cheaper per plan).
bool jit_compile(std::span<Plan* const> roots);

// Runs a node whose `jit` is set.
Expected<bool> jit_run(const Plan& p, Ctx& ctx, const Sink& sink);

// A Datalog functor (BK::dl).
Expected<Value> eval_dl(const BExpr& e, RowRef row, Ctx& ctx);

// P1e E2 (docs/sql-fts-extensions-design.md): a read of a partitioned table,
// its leaves pruned by the conjuncts of its keys' columns, each leaf by its
// index or its scan.
struct PartLeafRead {
    uint32_t tag{};
    std::shared_ptr<Table> table;
    IndexRead ix;                     // ctr 0: the leaf's scan
};

struct PartRead {
    std::shared_ptr<const PartTree> tree;
    const PartNode* node{};           // the scanned relation's
    uint32_t first{};                 // its leaves: tree->leaves[first, first + leaves.size())
    std::vector<PartLeafRead> leaves;
    // The conjuncts of the keys' plain columns (the root's columns).
    std::vector<std::pair<uint32_t, BExprP>> eqs;
    std::vector<ColumnBound> ranges;
    int64_t est{};                    // its rows, estimated
    bool joined{};                    // every leaf's index or the pruning reads eqs[need_from..] or the ranges
    bool ix_joined{};                 // every leaf's index reads them
    bool indexed{};                   // a leaf read by an index
};

// The leaves (indexes of r.leaves, in order) the conjuncts admit, their values
// over `outer`.
Expected<void> part_read_leaves(const PartRead& r, RowRef outer, Ctx& ctx, std::vector<uint32_t>& out);

// The child of `node` a row's key values `keys` (the node's keys') go to;
// -1: none.
Expected<int> partition_child(const PartNode& node, std::span<const Value> keys);

// N-R5: a HASH node's row hash of its key values (NULLs skipped;
// PostgreSQL's compute_partition_hash_value): a row's remainder of modulus m
// is it % m.
Expected<uint64_t> partition_row_hash(std::span<const Value> keys);

// The node's key values of the root table's row.
Expected<void> partition_keys(const PartNode& node, const Row& row, Ctx& ctx, std::vector<Value>& keys);

// The leaf a root table's row goes to (its object); 0: none, `failed` the
// node where none was found.
Expected<uint64_t> partition_route(const PartTree& tree, const Row& row, Ctx& ctx, const PartNode** failed = nullptr);

// pg_partition_ancestors' (`which` 0) and pg_partition_tree's rows (partition_rows.cpp).
Expected<std::vector<std::vector<Value>>> partition_srf_rows(int which, uint32_t rel, Ctx& ctx);

// The root table's row goes to the partition `oid` or one under it.
Expected<bool> partition_row_in(const PartTree& tree, const Row& row, Ctx& ctx, uint64_t oid);

uint64_t pg_hash_any_extended(std::string_view s, uint64_t seed) noexcept;

uint64_t pg_hash_uint32_extended(uint32_t k, uint64_t seed) noexcept;

}   // namespace memoria::sql
