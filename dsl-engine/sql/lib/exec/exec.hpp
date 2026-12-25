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

#include "../catalog/catalog.hpp"
#include "json_ops.hpp"

namespace memoria::sql {

struct BExpr;
struct Ctx;
struct Cursors;
struct FkDeferred;
struct GinRead;
struct JsonExprSpec;
struct JsonTablePlan;
struct JsonTableSpec;
struct NestedStmt;
struct ParamScope;
struct PartRead;
struct PartRoute;
struct Plan;
struct RelationRef;
class Session;
struct SessionEntry;

}   // namespace memoria::sql

namespace memoria::sql {

inline constexpr uint64_t PublicOid = 4;

// Column i's attnum.
inline int16_t attnum_of(const Table& t, size_t i) noexcept
{
    return t.cols[i].attnum ? t.cols[i].attnum : int16_t(i + 1);
}

// aclexplode(aclitem[]) (CL7): its columns; an array's rows (a privilege a
// row, the items in order, the privileges in their bits' order).
std::vector<RecordField> aclexplode_columns();

Expected<std::vector<std::vector<Value>>> aclexplode_rows(const Value& acl, Ctx& ctx);

// pg_options_to_table(text[]) (PB5): its columns; "name=value" items split at
// the first '=' (none: the value NULL), a NULL item skipped.
std::vector<RecordField> options_table_columns();

std::vector<std::vector<Value>> options_table_rows(const Value& opts, TextPool& pool);

enum class Fn: uint16_t {
    add, sub, mul, div, mod, pow, neg, concat,
    eq, ne, lt, le, gt, ge,
    and_, or_, not_,
    abs, length, lower, upper, substr, coalesce, nullif, round, trunc, sign, greatest, least,
    replace, position, ltrim, rtrim, btrim, char_length, regex, regex_i, ceil, floor, sqrt, power, exp, ln, mod_fn,
    // Q6 (6.5, R6)
    concat_fn, concat_ws, format_fn, quote_literal, quote_nullable, split_part, left, right, repeat, reverse, starts_with, lpad, rpad, initcap, casefold, convert_enc, normalize_fn,
    md5, hashtext, hashtextextended, sha256, sha224, sha384, sha512, translate, to_hex, div_int, log, log_base, pi, chr, ascii, cbrt, degrees, radians, gcd, lcm,
    // J0 (docs/sql-numeric-design.md): numeric's own
    scale, min_scale, trim_scale, factorial, width_bucket,
    // R5 (6.5): dates, times, intervals, bytes
    date_pli, date_mii, date_mi, ts_pl_iv, ts_mi_iv, ts_mi, date_pl_time, time_pl_iv, time_mi_iv, time_mi,
    iv_pl, iv_mi, iv_mul, iv_div, iv_neg, extract, date_part, date_trunc, now_fn, stmt_now, make_date, make_time,
    make_timestamp, to_timestamp, to_timestamp_fmt, to_date_fmt, to_char_fn, age, xid_age, justify_days, justify_hours, justify_interval, make_interval, date_bin,
    // G9: timezone(zone, x) (AT TIME ZONE): args[0] the zone (text or interval),
    // args[1] a timestamp (a timestamptz made) or a timestamptz (a timestamp);
    // one argument (AT LOCAL): the session's zone.
    timezone_fn,
    isfinite_fn,   // G9: a date, timestamp, timestamptz or interval finite
    description_fn,   // G10: obj_description, col_description, shobj_description (args[0]: which)
    bytea_concat, octet_length, encode, decode, get_byte, bytea_substr,
    name_byte,   // name[i]: the "char" of byte i (0-based) of NAMEDATALEN's 64, else NULL
    // T-d: a relation's bytes in the store (args: its name, the part: RelPart)
    relation_size,
    database_size,
    // docs/sql-pg-compat-design.md, P1: arrays
    array_ctor, subscript, array_slice, array_cat, array_append, array_prepend, array_contains, array_overlap,
    array_length, cardinality, array_lower, array_upper, array_ndims, array_position, array_to_string,
    string_to_array,
    // G12: by dimension
    array_dims, array_positions, array_remove, array_replace, array_fill, trim_array, array_reverse,
    array_sort, array_shuffle, array_sample, width_bucket_array,   // G12
    array_set, array_set_slice,   // an assignment's (args: base, value, indexes or (lo, hi) pairs)
    // P4: integers' bitwise operators
    bit_and, bit_or, bit_xor, bit_shl, bit_shr, bit_not,
    // P4: the session's facts (args: SessionFact, then the call's), settings
    session_fact, current_setting, set_config,
    pg_has_role,   // G7: (user | '' the current user's, role, privilege); names or OIDs
    has_privilege, // G7b: (what as int, user | NULL the current, object, [column,] privileges)
    acl_default_fn, makeaclitem, aclcontains,   // G7b
    // P4: a value to a reg type (the result's), its name or OID looked up
    reg_in, to_reg, quote_ident,
    record_set,   // G3c: args[0] a record (NULL: of NULLs), args[1] the field's index, args[2] its new value
    domain_check, // G3b: args[0] the value (the base type's), args[1..] the domain's checks over a row of it
                  // (items: their names' constants), flag: NOT NULL, name: the domain's
    enum_range,   // G3a: enum_range(a, b): the labels from a to b (NULL: open), the type's (args[0]'s mod)
    // P4: the catalog's functions
    format_type, pg_get_indexdef, table_is_visible, type_is_visible, relation_is_updatable, column_is_updatable, trig, partition_info, pg_get_constraintdef, pg_get_triggerdef, function_result,
    get_userbyid, get_viewdef, encoding_to_char, function_args, size_pretty, object_visible,
    // P2: ROW(args...) (its shape the type's mod); args[0]'s field args[1] (an int4 constant)
    record_ctor, record_field,
    // J2: json's and jsonb's operators and functions, args[0] the JsonFn (an int4 constant)
    json_fn,
    // FTS1: tsvector's and tsquery's functions and operators, args[0] the
    // signature's index (an int4 constant, lib/exec/pg_tsearch.hpp); strict
    ts_fn,
    // PostgreSQL's pg_input_is_valid, pg_input_error_info: args[1]'s type the type
    input_is_valid, input_error_info,
    // PB3: bit strings' functions (args[0] the varbit::Op; lib/exec/pg_varbit.hpp); strict
    bit_fn,
    // PB1: args[0] made without an error of its data (22xxx): jsonb_populate_record_valid's
    valid_or_false,
    // V6: GROUPING(args) as bound (regroup replaces it); grouping_bits(gid, i...):
    // the bits of gid's group indexes i, the first the highest
    grouping, grouping_bits,
    // pg_is_other_temp_schema(oid): another session's temporary schema
    is_other_temp_schema,
    // pg_notify(channel, payload); pg_listening_channels()'s array (unnested)
    notify, listening_channels,
    backend_pid,   // pg_backend_pid()
    export_snapshot,   // X2: pg_export_snapshot()
    trigger_depth, // pg_trigger_depth() (F5)
    sleep,         // pg_sleep(float8) (P-R10)
    cancel_backend, terminate_backend,   // pg_cancel_backend(pid), pg_terminate_backend(pid[, timeout]) (P-R10)
    reload_conf,   // pg_reload_conf() (CL6)
    // Sequences (docs/sql-sequences-design.md, SQ1): args[0] the sequence's
    // OID; setval's value and is_called after.
    nextval, currval, lastval, setval, seq_last_value, serial_sequence,
    set_domains,   // msql_set_domains(text) (P3.4)
    // Branches (docs/sql-branches-design.md, BR2): memoria_branch(name[, at]),
    // memoria_branch_delete(name), memoria_checkout(name), memoria_active_branch().
    branch_create, branch_delete, branch_checkout, active_branch,
    // BR3: memoria_branch_reset(name, at), memoria_snapshot().
    branch_reset, current_point,
    backend_thread,   // msql_backend_thread(): the server's thread running the statement (P5d)
    // PostgreSQL's regexp.c (docs/sql-regex-design.md, R2): evaluated by pg_regex.cpp
    regexp_match, regexp_replace, regexp_split, regexp_split_table, regexp_like, regexp_count, regexp_instr, regexp_substr,
    // R1 (docs/sql-fts-extensions-design.md): pg_trgm's functions and its operators' (pg_trgm.cpp).
    trgm_similarity, trgm_word_similarity, trgm_strict_word_similarity, trgm_similarity_dist, trgm_similarity_op,
    trgm_word_similarity_op, trgm_word_similarity_commutator_op, trgm_word_similarity_dist_op,
    trgm_word_similarity_dist_commutator_op, trgm_strict_word_similarity_op, trgm_strict_word_similarity_commutator_op,
    trgm_strict_word_similarity_dist_op, trgm_strict_word_similarity_dist_commutator_op, trgm_show_limit, trgm_set_limit,
    trgm_show,
    regex_substring,     // substring(text, text): textregexsubstr (R3)
    similar_to_escape,   // similar_to_escape(pattern[, escape]): SIMILAR TO's ARE
    similar_escape,      // similar_escape(pattern, escape): the old one, NULL escape the default
    user,                // a user-defined function (docs/sql-functions-design.md): BExpr::ufn
    functiondef,         // pg_get_functiondef(oid)
    function_sqlbody,    // pg_get_function_sqlbody(oid): an SQL-standard body's text, else NULL
    random,              // random(): [0, 1), volatile
    advisory,            // G13: pg_advisory_* (flags: AdvExcl, AdvXact, AdvTry, AdvUnlock, AdvAll; key), volatile
    uuid_random,         // gen_random_uuid(), uuidv4(): volatile (G5)
    uuidv7,              // uuidv7([shift interval]): volatile
    uuid_version,        // uuid_extract_version(uuid)
    uuid_time,           // uuid_extract_timestamp(uuid)
    // G14: args[0] the RangeFn (an int4 constant), then a range's or multirange's
    // arguments; range_ctor (lower, upper[, flags]) and multirange_ctor (ranges...)
    // of the result's type (its mod), not strict.
    range_fn, range_ctor, multirange_ctor,
};

// G14: Fn::range_fn's operations; range_pred + RangePred a predicate's.
enum class RangeFn: int32_t {
    lower, upper, isempty, lower_inc, upper_inc, lower_inf, upper_inf,
    merge,           // range_merge(r, r), range_merge(mr)
    union_, intersect, minus,
    to_multirange,   // multirange(r), the cast
    to_array,        // a multirange's ranges as an array (unnest(multirange)'s)
    minus_multi,     // range_minus_multi's ranges, multirange_minus_multi's multiranges, as an array
    cmp,             // range_cmp, multirange_cmp
    from_array,      // a multirange's constructor of VARIADIC ranges (an array)
    range_pred = 64,
};

// Fn::session_fact's first argument.
// G16: rls_applies(table RID, as) — the table's policies apply to the user
// (as: a view owner's RID, -1 none); rls_member(as, role RIDs...) — the user is
// a member of one (PUBLIC 0 is not asked).
enum class SessionFact: uint8_t { user, database, schema, schemas, version, session_user, rls_applies, rls_member, rls_active };

// BK::any_array's index: a match's operator, not a comparison's (fn).
constexpr int AnyMatchRegex = 1, AnyMatchLike = 2, AnyMatchFold = 4, AnyMatchNot = 8;

enum class BK: uint8_t {
    constant,
    column,      // index: the slot of the current row
    outer,       // index: the slot of the innermost correlation frame
    param,       // index: 0-based
    call,        // fn, args
    case_,       // args: [operand?] when/then pairs; else_; flag: has an operand
    cast,        // args[0] to type
    is_null,     // args[0]; negated
    is_bool,     // args[0]; flag: true or false; negated
    is_distinct, // args[0..1]; negated
    in_list,     // args[0] in args[1..]; negated
    like,        // args[0..2]; negated; flag: ilike
    exists,      // sub; args: correlation
    scalar_sub,  // sub; args: correlation
    in_sub,      // lhs in sub; args: correlation; negated
    agg,         // index: the aggregate of the query being bound (replaced by a slot)
    dl,          // a Datalog functor (5.5): dl, args; Soufflé's semantics, NULL a failure
    window,      // index: the window function of the query being bound (replaced by a slot)
    // docs/sql-pg-compat-design.md
    any_array,   // args[0] fn ANY (args[1], an array); negated: ALL; index: AnyMatch* (a match's)
    array_sub,   // ARRAY(sub): the subquery's values; args: correlation
    srf,         // index: the select list's set-returning function (replaced by a slot of
                 // the project_set node, P3)
    // JSON_EXISTS, JSON_VALUE, JSON_QUERY (J4.2): args[0] the context item (jsonb),
    // args[1] the path, args[2..] PASSING's values; lhs ON EMPTY's DEFAULT, else_ ON
    // ERROR's (evaluated when taken); jspec the rest
    json_expr,
};

// Datalog's functors (5.5), as Soufflé evaluates them.
enum class DlFn: uint8_t {
    eq, ne, lt, le, gt, ge,
    add, sub, mul, div, mod, pow, min, max, neg,
    band, bor, bxor, bshl, bshr, bshru, bnot,
    land, lor, lxor, lnot,
    cat, strlen, substr, ord, to_number, to_string, to_unsigned, to_float,
    match, contains, true_, false_, not_, autoinc,
    pack, rec_field,   // V7.2: a record's reference; a record's field (args: the reference, its index)
};

using PlanP = std::shared_ptr<Plan>;

// A SQL/JSON query function's clauses (BK::json_expr, J4.2), PostgreSQL's JsonExpr.
struct JsonExprSpec {
    enum class Op: uint8_t { exists, value, query };
    enum class B: uint8_t { null_, error, default_, empty_array, empty_object, true_, false_, unknown };
    Op op{};
    uint8_t wrapper{};      // 0 none, 1 unconditional, 2 conditional
    bool omit_quotes{};
    B on_empty{B::null_}, on_error{B::null_};
    // A DEFAULT of type jsonb: made the RETURNING type when taken, as an item is.
    bool empty_json{}, error_json{};
    std::vector<std::string> names;   // PASSING's
    std::string column;               // a JSON_TABLE column's name (its messages')
    std::string key;                  // the above as text (BExpr::key's)
};

// PB1 (docs/sql-pgboss-design.md): RETURNS [SETOF] record without OUT
// parameters (its columns a call's column definition list's).
bool anonymous_record(const Function& f) noexcept;

// A table's row type, as a function's argument or result type: the table
// named (schema: empty for the search path's) and its schema's name.
struct RowTypeRef {
    std::shared_ptr<const Table> table;
    std::string schema_name;
};

using RowTypeLookup = std::function<std::optional<RowTypeRef> (std::string_view schema, std::string_view name)>;

// functions.cpp: CREATE FUNCTION's definition checked (PostgreSQL's errors);
// its canonical CREATE (`schema_name` empty: unqualified); one made from it.
Expected<std::shared_ptr<Function>> function_of_def(const Stmt& create, const RowTypeLookup& rows,
                                                   const TypeScope* scope = nullptr);

// A PL/pgSQL body parsed into `f.pl` (its syntax errors placed in the body).
Expected<void> function_compile(Function& f);

// A LANGUAGE c function's declaration against its registration (F-L8): 42883
// none, 42P13 a mismatch.
Expected<void> native_check(const Function& f);

// A call of a C++ function (Function::native).
Expected<Value> native_call(const Function& f, std::span<const Value> args, Ctx& ctx);

Expected<std::vector<std::vector<Value>>> native_call_rows(const Function& f, std::span<const Value> args, Ctx& ctx);

std::string function_sql(const Function& f, std::string_view schema_name);

Expected<std::shared_ptr<Function>> function_of_sql(std::string_view sql, const RowTypeLookup& rows, const TypeScope* scope = nullptr);

// Its identity in its schema: name(input types).
std::string function_identity(const Function& f);

// F7 (docs/sql-functions-design.md 8.7): a pseudo-type's code (Function::Arg::poly);
// a polymorphic function specialized for a call's types.
char poly_code(std::string_view n);

std::shared_ptr<Function> specialize(const Function& f, SqlType elem, SqlType common, SqlType rng1 = {}, SqlType rng2 = {});

// pg_get_function_arguments's (names, defaults, OUT ones) and
// pg_get_function_identity_arguments's text; a message's "f(integer)".
std::string function_args_text(const Function& f, bool with_names, bool with_defaults, bool outs);

// pg_get_functiondef's text (`schema_name` its schema's).
// `sqlbody`: the SQL-standard body's text, printed from its tree (M3 Q7), else function_sqlbody's.
std::string function_definition(const Function& f, std::string_view schema_name, const std::string* sqlbody = nullptr);

// An SQL-standard body's text (RETURN expr, BEGIN ATOMIC ... END); empty for an AS body.
std::string function_sqlbody(const Function& f);

// An argument's type in DROP | ALTER FUNCTION's list: the type, a row type's table.
Expected<std::pair<SqlType, uint64_t>> function_arg_type(const TypeName& t, const RowTypeLookup& rows,
                                                         const TypeScope* scope = nullptr);

bool implicit_cast(SqlType from, SqlType to) noexcept;

bool preferred_type(TypeId t) noexcept;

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
    const std::string& get_key() const noexcept { return key; }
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
    void set_key(std::string x) noexcept { key = std::move(x); }
    void set_name(std::string x) noexcept { name = std::move(x); }
    void set_jspec(std::shared_ptr<const JsonExprSpec> x) noexcept { jspec = std::move(x); }
    void set_ufn(FunctionP x) noexcept { ufn = std::move(x); }

    // Given (scripts/sql-binder-fields.sh), a field named outside the row engine is an error.
#ifdef MEMORIA_SQL_PRIVATE_FIELDS
private:
#endif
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
    std::string key;     // a canonical text: equal keys, equal expressions
    std::string name;    // a column's qualified name, for messages
    std::shared_ptr<const JsonExprSpec> jspec;   // BK::json_expr's
    FunctionP ufn;       // Fn::user's function
};

// A node of its own, equal to `e` (to be changed).
inline BExprP clone(const BExprP& e) { return std::make_shared<BExpr>(*e); }

enum class AggFn: uint8_t {
    count_star, count, sum, avg, min, max,
    string_agg, bool_and, bool_or, var_samp, var_pop, stddev_samp, stddev_pop,   // Q6 (6.5, R6)
    array_agg,   // docs/sql-pg-compat-design.md, P1
    json_agg, json_object_agg,   // J2.3: json or jsonb by the result's type; arg a JSON text (arg the key, arg2 the value)
    range_agg, range_intersect_agg,   // G14: of ranges or multiranges
    bit_and, bit_or, bit_xor,         // PB3: of integers (isum) or bit strings (text)
    // G18 (docs/sql-pg-gaps-design.md): ordered-set aggregates, WITHIN GROUP's keys
    // `order`, their direct arguments `direct`; no `arg`.
    percentile_cont, percentile_disc, mode,
    hyp_rank, hyp_dense_rank, hyp_percent_rank, hyp_cume_dist,   // hypothetical-set
    dl_count, dl_sum, dl_min, dl_max, dl_mean,   // Datalog's: last (accumulate_dl from dl_count on)
};

inline constexpr uint8_t JsonAggStrict = 1, JsonAggUnique = 2;

// `E`: a scalar, the row engine's (BExprP) or the binder's (lib/analyze/bound.hpp's SExpr).
template <class E> struct AggSpecT {
    AggFn fn{};
    bool distinct{};
    E arg;
    E arg2;    // string_agg's delimiter
    std::vector<E> order;   // ORDER BY in the call: the rows accumulated in its order
    std::vector<bool> desc, nulls_first;
    E filter;  // FILTER (WHERE ...): rows it is not true for are not accumulated
    SqlType type;   // the result's
    uint8_t json_flags{};   // json_agg, json_object_agg: JsonAggStrict, JsonAggUnique
    // json_agg, json_object_agg with DISTINCT: the arguments before to_json,
    // compared and sorted as PostgreSQL's (Q-R23: not their JSON texts).
    E raw, raw2;
    // dl_min, dl_max: values of the extremum's row, output after the aggregate's.
    std::vector<E> witnesses;
    // G18: an ordered-set aggregate's direct arguments (a percentile's fraction, a
    // hypothetical row's keys), their values the group's first row's.
    std::vector<E> direct;
};
using AggSpec = AggSpecT<BExprP>;

inline bool ordered_set(AggFn f) noexcept { return f >= AggFn::percentile_cont && f <= AggFn::hyp_cume_dist; }
inline bool hypothetical_set(AggFn f) noexcept { return f >= AggFn::hyp_rank && f <= AggFn::hyp_cume_dist; }

// The plan's tree, a line a node (EXPLAIN).
std::vector<std::string> explain(const struct Plan& p);

Expected<std::shared_ptr<External>> make_external(std::string name, std::shared_ptr<const tables::Relation> rel);

Expected<bool> run_external(const Plan& p, std::span<const Value> row, Ctx& ctx,
                            const std::function<Expected<bool> (std::span<const Value>)>& sink);

// The access pattern with nothing bound, or -1.
int32_t scan_pattern_of(const External& e);

// Window functions (Q6): ranking, offsets, values of the frame, aggregates.
enum class WinFn: uint8_t {
    row_number, rank, dense_rank, percent_rank, cume_dist, ntile,
    lag, lead, first_value, last_value, nth_value, aggregate,
};

template <class E> struct WinBoundT {
    BoundKind kind{BoundKind::current};
    E n;   // preceding, following: an offset (rows)
};
using WinBound = WinBoundT<BExprP>;

template <class E> struct WinSpecT {
    WinFn fn{};
    std::vector<E> args;
    AggSpecT<E> agg;                    // fn == aggregate
    std::vector<E> partition;
    std::vector<E> order;
    std::vector<bool> desc, nulls_first;
    FrameMode mode{FrameMode::none};
    WinBoundT<E> start{BoundKind::unbounded_preceding, nullptr};
    WinBoundT<E> end{BoundKind::current, nullptr};
    char exclude{};   // G8: 0, 'c' CURRENT ROW, 'g' GROUP, 't' TIES (WindowDef's)
    SqlType type;
};
using WinSpec = WinSpecT<BExprP>;

enum class PK: uint8_t {
    one,        // one row of no columns
    scan,       // table; with `index`: the rows whose index's leading columns bind_cols
                // equal exprs (over no slots, or over the input row in a bind_join)
    values,     // rows
    filter,     // in; pred
    project,    // in; exprs
    join,       // in, in2; join; pred (on the joined row); exprs/exprs2: hash keys of the left and right
    aggregate,  // in; exprs: the groups; aggs
    sort,       // in; exprs: keys; desc; nulls_first
    limit,      // in; limit, offset
    distinct,   // in; ndistinct: the leading columns that decide (DISTINCT ON), 0 all
    setop,      // in, in2; setop, all
    recursive,  // in: the anchor, in2: the recursive term; cte; all
    worktable,  // cte
    // Datalog's (5.5):
    lookup,     // in; rel, read; exprs: the key's values of key_cols; take: columns appended;
                // equal: pairs of the relation's columns that must be equal; mode
    extend,     // in; exprs appended (a NULL drops the row)
    range,      // in; exprs: from, to[, step]; a row per value, appended (Soufflé's,
                // `to` excluded; with `series`, SQL's generate_series: included)
    apply,      // in; in2 per input row, its rows appended (a NULL drops the row); the
                // input row is the correlation frame
    window,     // in; wins: a column appended per window function
    external,   // ext opened with `pattern`, its columns bind_cols equal to exprs (no slots)
    bind_join,  // in; in2 an external, or a scan by an index, whose exprs are over in's
                // row, read per row; pred
    project_set,  // in; srfs: a column appended each, their rows side by side per input row,
                  // the shorter padded with NULL (PostgreSQL's ProjectSet, P3)
    lateral,    // in; in2 run per input row, exprs (over in's row) its correlation frame;
                // join inner or left (no rows: NULLs); pred over the joined row.
                // The binder's unit: in empty, exprs over the FROM's canonical slots
};

// count: the input row once with ctx.weight times the number of matches (a
// counting term's semi-join, 8.2: the derivations counted, not listed).
enum class LookupMode: uint8_t { join, semi, anti, count };

// Which rows of the relation a lookup reads (8.2): the present state (NEW,
// also the only one out of a step), the state before the step (OLD), the
// step's changes (each with its weight in ctx.weight), or the changes of a
// negated literal's truth (the keys whose presence changed, weight negated).
enum class LookupView: uint8_t { cur, old, delta, neg_delta };

// A set-returning function of a select list (docs/sql-pg-compat-design.md, P3).
// JSON_TABLE's plan (J4.3): PostgreSQL's JsonTablePlan, a path's scan (its columns,
// its NESTED plan) or a sibling join (UNION of two).
struct JsonTablePlan {
    bool scan{true};
    Value path;                 // a scan's jsonpath
    std::vector<size_t> cols;   // a scan's columns (JsonTableSpec::cols' indexes)
    std::shared_ptr<const JsonTablePlan> child, left, right;
};

struct JsonTableSpec {
    std::shared_ptr<const JsonTablePlan> root;
    bool error_on_error{};             // the top-level ERROR ON ERROR: the paths' errors raised
    std::vector<std::string> names;    // PASSING's
    // The columns' values over the row [the item, PASSING's values...]: JSON_VALUE's,
    // JSON_QUERY's, JSON_EXISTS's (BK::json_expr); null: FOR ORDINALITY's.
    std::vector<BExprP> cols;
};

// The rows of JSON_TABLE (eval.cpp): `args` its context item (jsonb) and PASSING's values.
Expected<std::vector<std::vector<Value>>> json_table_rows(const JsonTableSpec& spec, std::span<const Value> args, Ctx& ctx);

enum class SrfKind: uint8_t {
    series,        // generate_series(from, to[, step]) of integers or numerics
    unnest,        // unnest(array)
    expand_array,  // information_schema._pg_expandarray(array): records (x, n)
    none,          // no rows (pg_partition_ancestors: no partitions here)
    json,          // json(b)_each, _object_keys, _array_elements (J2): `jsrf`'s rows
    regexp_matches,   // regexp_matches(string, pattern[, flags]): a text[] a match
    aclexplode,    // aclexplode(aclitem[]) (CL7): (grantor, grantee, privilege_type, is_grantable) a privilege;
                   // tsrf 1: pg_options_to_table(text[]) (PB5): (option_name, option_value) an option
    user,          // a user function's rows (docs/sql-functions-design.md): `ufn`
    tsearch,       // FTS1: unnest(tsvector), FTS2: ts_parse, ts_token_type, ts_debug, ts_stat (`tsrf`; col as json's)
    partition,     // P1b: pg_partition_ancestors (`tsrf` 0), pg_partition_tree (1; col as json's)
    json_record,   // PB1: json[b]_to_record[set], json[b]_populate_record[set] (`jrec`; col as json's)
};

template <class E> struct SrfCallT {
    using Kind = SrfKind;
    Kind kind{};
    uint8_t tsrf{};   // tsearch: the function (tsearch::Srf)
    JsonSrf jsrf{};
    // json_record: json_record_fn's code (1 jsonb, 2 a set, 4 populate's base
    // first), `shape` the columns' record shape.
    uint8_t jrec{};   // (8: the base a record of no type, the shape a column definition list's)
    int32_t shape = -1;
    int32_t bshape = -1;   // json_record: such a base's own shape (-1: its values')
    int col = -1;   // json: the rows' column; -1 a record of them (one column: it)
    std::shared_ptr<const JsonTableSpec> jtable;   // json: JSON_TABLE's rows (J4.3)
    FunctionP ufn;                                 // user: the function (col as json's)
    std::vector<E> args;
    SqlType type;
};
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

#ifdef MEMORIA_SQL_PRIVATE_FIELDS
private:
#endif
    PK kind{};
    std::vector<SqlType> types;
    std::vector<std::string> names;
    std::vector<ColumnOrigin> origins;   // a SELECT's: its columns' (empty: none)
    std::vector<bool> coll_explicit;     // G15: a set operation's columns whose collation is explicit
    PlanP in, in2;
    std::shared_ptr<Table> table;
    // A table scan's columns the query reads (the binder marks them as it
    // resolves names); the others are not decoded. Null: all.
    std::shared_ptr<std::vector<uint8_t>> cols_used;
    bool series{};   // range: generate_series (to included, step 1, a zero step an error)
    bool unnest{};    // PK::range: unnest(exprs[0]), the array's elements (docs/sql-pg-compat-design.md, P1)
    std::vector<SrfCall> srfs;   // project_set's
    std::vector<std::vector<BExprP>> rows;
    BExprP pred;
    std::vector<BExprP> exprs, exprs2;
    std::vector<AggSpec> aggs;
    std::vector<bool> desc;
    std::vector<bool> nulls_first;
    JoinKind join{};
    SetOp setop{};
    bool all{};
    BExprP limit, offset;
    bool with_ties{};   // limit: the rows tied with the last given on `exprs` too (X-R4)
    int ndistinct{};
    int cte{};
    // lookup
    Relation* rel{};
    bool delta{};                   // the rows [mark, hi), else [0, hi)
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
    // scan of a partitioned table (P1e E2): its leaves pruned, each by its
    // index or its scan; none: every leaf's scan.
    std::shared_ptr<const PartRead> part;
    // Set by jit_compile: this node is the top of a compiled fragment.
    std::shared_ptr<JitFragment> jit;
    mutable int64_t index_slot{-1};   // lookup: the relation's index of key_cols
    LookupView view{};
    int8_t sign{1};                   // delta: the weight's sign (a negated literal's -1)
    std::vector<uint32_t> neg_cols;   // neg_delta: the columns whose values decide presence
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

// A statement of a PL/pgSQL function run by the session (docs/sql-functions-design.md,
// 4): prepared once, run with the variables as its parameters.
struct NestedStmt {
    virtual ~NestedStmt() = default;
    bool bind_failed{};   // its last run's error was its binding's (a plan's error)
    std::string_view writes;   // the word of a statement that writes ("INSERT"), empty if it reads (K-R9)
};

// A nested statement's rows: its Rows, or the one row of a simple expression's
// SELECT (PostgreSQL's simple expressions: no executor, no rows kept). `->` as a
// pointer's, as the Rows' were read.
struct NestedRows {
    const Rows* rows{};
    std::span<const Value> one;
    bool single{};
    size_t size() const noexcept { return single ? 1 : rows ? rows->size() : 0; }
    bool empty() const noexcept { return size() == 0; }
    size_t arity() const noexcept { return single ? one.size() : rows ? rows->arity() : 0; }
    Value cell(size_t i, size_t c) const noexcept { return single ? one[c] : rows->cell(i, c); }
    const NestedRows* operator->() const noexcept { return this; }
};

struct NestedResult {
    NestedRows rows;                    // a query's rows, RETURNING's; valid until it runs again
    std::span<const std::string> names;
    std::span<const SqlType> types;
    uint64_t changes{};                 // INSERT, UPDATE, DELETE: the rows changed
    bool query{};                       // it returns rows (a query, RETURNING)
    bool dml{};                         // INSERT, UPDATE, DELETE (with RETURNING: query too)
};

// G13: advisory locks (docs/sql-pg-gaps-design.md): a key is the locktag's
// fields after the database's: (key >> 32, key & 0xffffffff, 1) of a bigint,
// (k1, k2, 2) of two int4s. A session is its entry (an embedded one's pid is
// the process's, shared).
struct AdvisoryKey {
    uint32_t f2{}, f3{};
    uint16_t f4{};
    auto operator<=>(const AdvisoryKey&) const = default;
};

// G13: Fn::advisory's first argument.
inline constexpr int64_t AdvExcl = 1, AdvXact = 2, AdvTry = 4, AdvUnlock = 8, AdvAll = 16;

struct AdvisoryLock {
    struct Hold {
        const SessionEntry* who;
        int32_t pid;
        bool excl;
        uint32_t session, xact;   // the session's and its transaction's counts
    };
    struct Wait {
        const SessionEntry* who;
        int32_t pid;
        bool excl;
        uint64_t seq;    // the order of the waits (PostgreSQL's wait queue)
        int64_t since;   // timestamptz (pg_locks' waitstart)
    };
    std::vector<Hold> holds;
    std::vector<Wait> waits;
};

class Session {
public:
    virtual ~Session() = default;
    // F5: the triggers' functions running (pg_trigger_depth()).
    int trigger_depth{};
    // A nested statement of one SQL text (42601 for none or several).
    virtual Expected<std::shared_ptr<NestedStmt>> nested_prepare(std::string_view sql)
    {
        (void)sql;
        return sql_error("0A000", "nested statements need a session");
    }
    // It run: `scope` the variables' names (none: $1.. only, EXECUTE's), `types`
    // and `params` their slots'; `max_rows` rows kept (0: all).
    virtual Expected<NestedResult> nested_run(NestedStmt& s, const ParamScope* scope, std::span<const SqlType> types,
                                              std::span<const Value> params, Ctx& ctx, size_t max_rows)
    {
        (void)s; (void)scope; (void)types; (void)params; (void)ctx; (void)max_rows;
        return sql_error("0A000", "nested statements need a session");
    }
    // A nested CALL's procedure, bound and not run; its call.
    virtual Expected<std::pair<FunctionP, ExprRef>> nested_callee(NestedStmt& s, const ParamScope* scope, std::span<const SqlType> types)
    {
        (void)s; (void)scope; (void)types;
        return sql_error("0A000", "nested statements need a session");
    }
    // plpgsql.* settings as a call reads them (no name lookup: a call reads them
    // each time); views valid until a setting changes.
    struct PlSettings {
        std::string_view variable_conflict{"error"};
        std::string_view extra_warnings{"none"};
        std::string_view extra_errors{"none"};
        bool print_strict_params{};
        bool check_asserts{true};
    };
    virtual PlSettings pl_settings() const { return {}; }
    // A subtransaction (PL/pgSQL's EXCEPTION block, F4): begun, its number;
    // ended: rolled back or not, then released.
    virtual Expected<uint64_t> sub_begin() { return sql_error("0A000", "subtransactions need a session"); }
    virtual Expected<void> sub_end(uint64_t n, bool rollback)
    {
        (void)n; (void)rollback;
        return sql_error("0A000", "subtransactions need a session");
    }
    // PL/pgSQL's compiled functions of the session, by their code.
    virtual std::unordered_map<const void*, std::shared_ptr<void>>* pl_caches() { return nullptr; }
    // PL/pgSQL's calls running in the session, the innermost last (GET
    // DIAGNOSTICS pg_context's lines, K-R6).
    virtual std::vector<const void*>* pl_frames() { return nullptr; }
    // F6: PL/pgSQL's cursors are the session's (SQL's DECLARE's, pg_cursors'):
    // one opened with a query's rows (42P03 if the name is taken; `scroll` -1
    // NO SCROLL); a FETCH's or MOVE's rows into `out` (its columns' types),
    // their count; closed (34000 if none). A name for an unnamed one.
    virtual Expected<void> cursor_open(const std::string& name, const NestedResult& r, int scroll, std::string_view statement)
    {
        (void)name; (void)r; (void)scroll; (void)statement;
        return sql_error("0A000", "cursors need a session");
    }
    virtual Expected<size_t> cursor_fetch(const std::string& name, const FetchDef& f, Rows* out, std::vector<std::string>* names)
    {
        (void)name; (void)f; (void)out; (void)names;
        return sql_error("0A000", "cursors need a session");
    }
    virtual Expected<void> cursor_close(const std::string& name)
    {
        (void)name;
        return sql_error("0A000", "cursors need a session");
    }
    virtual std::string cursor_unnamed() { return "<unnamed portal>"; }
    // A FOR loop's cursor kept by a COMMIT in its body (PostgreSQL's pinned portal, held).
    virtual void cursor_pin(const std::string& name, bool pin) { (void)name; (void)pin; }
    // F6: COMMIT or ROLLBACK in a procedure (a CALL's or a DO's outside a
    // transaction block, not in a function's): the statement's transaction
    // ended, a new one begun; 2D000 where it may not.
    virtual Expected<void> pl_transaction(bool rollback, bool chain)
    {
        (void)rollback; (void)chain;
        return sql_error("2D000", "invalid transaction termination");
    }
    // The running procedure's transaction control set (EXECUTE's statements
    // are atomic); the previous setting.
    virtual bool set_nonatomic(bool v) { return v && false; }
    // docs/sql-functions-design.md: a user function's call, its arguments of its
    // input types: its value; a set-returning one's rows (each its columns, or
    // one value). Strings in the statement's pool (`ctx.pool`).
    // G5 (F59): PostgreSQL would inline a call of the function (inline_function:
    // an SQL function's one SELECT of an expression); its error's CONTEXT then
    // says "during inlining", or nothing when the arguments are not constants.
    virtual bool inlinable(const Function& fn) const
    {
        (void)fn;
        return false;
    }
    // H-R4: its inlined body immutable (the plan's constant folding evaluates
    // the functions it calls; a volatile one's error is the run's).
    virtual bool inlined_immutable(const Function& fn) const
    {
        (void)fn;
        return false;
    }
    // H-R5: format_procedure's qualifier of a function ("schema." when the
    // search path would not find it by its name and types; else empty).
    virtual std::string function_qualifier(const Function& fn) const
    {
        (void)fn;
        return {};
    }
    virtual Expected<Value> call_function(const Function& fn, std::span<const Value> args, Ctx& ctx)
    {
        (void)args; (void)ctx;
        return sql_error("0A000", std::format("function {} is called where no session runs it", fn.name));
    }
    virtual Expected<std::vector<std::vector<Value>>> call_function_rows(const Function& fn, std::span<const Value> args, Ctx& ctx)
    {
        (void)args; (void)ctx;
        return sql_error("0A000", std::format("function {} is called where no session runs it", fn.name));
    }
    // FK3: the transaction's deferred checks and the subtransaction now; none: checks are immediate.
    virtual FkDeferred* fk_deferred() { return nullptr; }
    // session_replication_role = replica: the foreign keys' checks and actions
    // do not run (PostgreSQL's RI triggers are ENABLE ORIGIN).
    virtual bool replica_role() const { return false; }
    virtual uint64_t subtransaction() const { return 0; }
    virtual Expected<std::string> show(std::string_view name) const = 0;
    // G7 (docs/sql-pg-gaps-design.md): the user the session started as;
    // pg_has_role(user, role, privilege) ('m' MEMBER, 'u' USAGE, 's' SET), the
    // users and roles by name (42704 for none).
    virtual std::string login_user() const { return "memoria"; }
    // CL7: whether the current user sees the activity of a session of
    // `user` (PostgreSQL's HAS_PGSTAT_PERMISSIONS: its own, a role it has the
    // privileges of, pg_read_all_stats'); and that user's role's OID.
    virtual bool stats_visible(std::string_view user) const { (void)user; return true; }
    virtual uint32_t role_oid_of(std::string_view user) const { (void)user; return 10; }
    // pg_has_role's: `how` 'm' MEMBER, 'u' USAGE, 's' SET, 'a' MEMBER WITH
    // ADMIN OPTION.
    virtual Expected<bool> has_role(std::string_view user, std::string_view role, char how) const
    {
        (void)user; (void)role; (void)how;
        return sql_error("0A000", "roles need a session");
    }
    // G7b: has_*_privilege's question. `what`: 't' table, 'c' column, 'a' any
    // column, 's' sequence, 'n' schema, 'd' database, 'f' function, 'T' type,
    // 'l' language, 'p' tablespace; the user (none: the current; by name or
    // OID), the object by OID (none: by name), the column (by name or attnum),
    // the privileges as written. nullopt: NULL (an OID of nothing).
    struct PrivAsk {
        char what{};
        std::optional<std::string> user;
        std::optional<uint32_t> user_oid;
        std::optional<uint32_t> oid;
        std::string name;
        std::optional<std::string> column;
        std::optional<int32_t> attnum;
        std::string privs;
    };
    virtual Expected<std::optional<bool>> has_privilege(const PrivAsk& q) const
    {
        (void)q;
        return std::optional<bool>(true);
    }
    // G7b2: the current user has one of `privs` on the object (42501 when not).
    virtual Expected<void> check_privilege(uint64_t rid, char kind, uint32_t privs, std::string_view what, std::string_view name) const
    {
        (void)rid; (void)kind; (void)privs; (void)what; (void)name;
        return {};
    }
    // G16: PostgreSQL's check_enable_rls (the table's policies apply to the
    // current user, or to `as`, a view owner's RID; 42501 with row_security
    // off), check_role_for_policy (the user a member of one of the roles).
    virtual Expected<bool> rls_applies(uint64_t rid, std::optional<uint64_t> as, bool no_error = false) const
    {
        (void)rid; (void)as; (void)no_error;
        return false;
    }
    virtual bool rls_member(std::span<const uint64_t> roles, std::optional<uint64_t> as) const
    {
        (void)roles; (void)as;
        return true;
    }
    virtual Expected<void> set(std::string_view name, std::string_view value) = 0;
    // set_config(name, value, is_local): the value it has after; a local one
    // is the transaction's, as SET LOCAL (outside a transaction block: the
    // statement's, so nothing after it). No value: its default (RESET's).
    virtual Expected<std::string> set_config(std::string_view name, std::optional<std::string_view> value, bool local)
    {
        (void)local;
        if (!value) return sql_error("0A000", "set_config with a NULL value is not supported here");
        LOGOS_TRY_VOID(set(name, *value));
        return show(name);
    }
    // Its SQL cursors (pg_cursors); none: no DECLARE yet.
    virtual const Cursors* cursors() const { return nullptr; }
    // Its prepared statements (pg_prepared_statements).
    struct PreparedInfo {
        std::string name, statement;
        std::vector<SqlType> params, results;
        bool from_sql{};
    };
    virtual std::vector<PreparedInfo> prepared() const { return {}; }
    // pg_notify: a NOTIFY of the transaction; pg_listening_channels.
    virtual Expected<void> notify(std::string_view, std::string_view) { return sql_error("0A000", "no session here"); }
    virtual std::vector<std::string> listening_channels() const { return {}; }
    // pg_stat_activity's sessions (the engine's registry) and pg_backend_pid().
    virtual std::vector<std::shared_ptr<SessionEntry>> activity() const { return {}; }
    // A server's databases (docs/msqld-databases-design.md, D5): each one's
    // name and OID (pg_database), and its sessions (pg_stat_activity: every
    // database's). Empty: the session's database is the only one.
    struct DatabaseActivity {
        std::string name;
        uint32_t oid{};
        std::vector<std::shared_ptr<SessionEntry>> sessions;
        int64_t bytes{};   // pg_database_size: its file's
        bool branch{};     // a branch's or a point's (only with_sessions lists them)
        bool utf8{};       // L1: its locale C.UTF-8
    };
    virtual std::vector<DatabaseActivity> databases(bool with_sessions) const { (void)with_sessions; return {}; }
    virtual int32_t backend_pid() const { return 0; }
    // X2: pg_export_snapshot(), the transaction's snapshot exported.
    virtual Expected<std::string> export_snapshot() { return sql_error("0A000", "no session here"); }
    // pg_cancel_backend, pg_terminate_backend (P-R10): the session `pid`'s
    // statement cancelled, or the session ended; false: no session has it.
    // The calling session's own: its statement's error (57014, 57P01).
    virtual Expected<bool> signal_backend(int32_t, bool) { return sql_error("0A000", "no session here"); }
    // CL6: pg_reload_conf() (a superuser's; no server: no files, true) and
    // pg_hba_file_rules' rows (a superuser's; no server: none).
    virtual Expected<bool> reload_conf() { return true; }
    virtual Expected<std::vector<HbaRuleRow>> hba_file_rules() const { return std::vector<HbaRuleRow>{}; }
    // G13: advisory locks. advisory_take: taken (true); else, `wait`, the
    // request queued (once). advisory_unwait: a queued request given up.
    // advisory_deadlock: the waits-for cycle through the session's wait, its
    // lines (empty: none). advisory_unlock: a session hold released (false:
    // none). advisory_timeouts: deadlock_timeout and lock_timeout (0: none).
    virtual Expected<bool> advisory_take(AdvisoryKey, bool excl, bool xact, bool wait)
    {
        (void)excl; (void)xact; (void)wait;
        return sql_error("0A000", "advisory locks need a session");
    }
    virtual void advisory_unwait(AdvisoryKey) {}
    virtual std::string advisory_deadlock(AdvisoryKey) { return {}; }
    virtual bool advisory_unlock(AdvisoryKey, bool excl) { (void)excl; return false; }
    virtual void advisory_unlock_all() {}
    virtual std::map<AdvisoryKey, AdvisoryLock> advisory_locks() const { return {}; }   // pg_locks
    // CC2: the branch's writer, its holder's and its waiters' rows of pg_locks
    // (the holder first, granted).
    struct WriterLock {
        int32_t pid{};
        bool granted{};
        int64_t since{};   // a waiter's waitstart
    };
    virtual std::vector<WriterLock> writer_locks() const { return {}; }
    virtual std::pair<std::chrono::milliseconds, std::chrono::milliseconds> advisory_timeouts() const { return {}; }
    // A server's domains (msql_domains, msql_set_domains; P3.4).
    virtual std::vector<DomainRow> domains() const { return {}; }
    virtual std::vector<WorkerRow> workers() const { return {}; }
    virtual std::vector<CacheRow> caches() const { return {}; }
    virtual int32_t thread() const { return -1; }
    virtual Expected<std::string> set_domains(std::string_view) { return sql_error("0A000", "no session here"); }
    // memoria_branch_delete (BR2): a server's sessions on the branch (none:
    // the engine counts its open sessions), and the branch deleted (its
    // database closed).
    virtual std::optional<bool> branch_in_use(std::string_view) { return std::nullopt; }
    virtual void branch_deleted(std::string_view) {}
    // memoria_checkout (BR2): the session's branch becomes `branch` after
    // the statement (a server's connection; an embedded session's is its
    // Database's: Database::branch).
    virtual Expected<void> checkout(std::string_view) {
        return sql_error_detail("0A000", "memoria_checkout needs a server's session",
                                "An embedded session's branch is its Database's: Database::branch(name) opens another.");
    }
    virtual std::optional<store::DomainCacheStats> domain_cache_stats(int) const { return std::nullopt; }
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
    DlState* dl{};
    int64_t weight{1};                // the delta row's weight of the derivation being made (8.2)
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
};

// A value to a reg type (CAST, a reg type's input): an OID gets its name, a
// name is looked up in the statement's catalog.
Expected<Value> reg_in(const Value& v, TypeId t, Ctx& ctx);

// H-R5: whether the search path finds the function by its name and types (format_procedure's test).
bool function_on_path(StoreAccess& st, const Function& f);

   // eval.cpp
using Sink = std::function<Expected<bool> (RowRef)>;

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

// The root table's row goes to the partition `oid` or one under it.
Expected<bool> partition_row_in(const PartTree& tree, const Row& row, Ctx& ctx, uint64_t oid);

uint64_t pg_hash_any_extended(std::string_view s, uint64_t seed) noexcept;

uint64_t pg_hash_uint32_extended(uint32_t k, uint64_t seed) noexcept;

struct AnalyzeOps {
    const RelationRef* (*relation_ref)(StoreAccess& st, uint64_t oid);
    const RelationRef* (*relation_ref_by_key)(StoreAccess& st, std::string_view key);
    Expected<std::shared_ptr<const PartTree>> (*partition_tree)(StoreAccess& st, uint64_t oid);
    std::string (*partition_key_text)(const PartNode& node);
    std::optional<std::string> (*partition_constraint_text)(StoreAccess& st, const PartTree& tree, uint64_t oid);
    Expected<std::vector<std::vector<Value>>> (*partition_srf_rows)(int which, uint32_t rel, Ctx& ctx);
    std::optional<std::string> (*description_of)(StoreAccess& st, int64_t objoid, int64_t classoid, int64_t subid, bool shared);
    std::optional<std::string> (*index_definition)(StoreAccess& st, uint64_t oid, int column);
    std::optional<std::string> (*constraint_definition)(StoreAccess& st, uint64_t oid);
    std::optional<std::string> (*view_definition_of)(StoreAccess& st, uint64_t oid, bool pretty);
    // M3 Q7: an SQL-standard body's text in ruleutils' layout, from its tree; nothing for one
    // without a tree (function_sqlbody's then).
    std::optional<std::string> (*ruled_function_sqlbody)(StoreAccess& st, const Function& f);
    std::string (*trigger_def)(const StoreAccess& st, const Table& t, const Trigger& tr, bool pretty);
    std::vector<uint32_t> (*fn_signature_oids)(StoreAccess& st, const Function& f);
    // pg_relation_is_updatable, pg_column_is_updatable (relation_updatable_events).
    int (*relation_updatable_events)(StoreAccess& st, std::string_view key, bool include_triggers, const std::vector<int>* cols);
    // S6b2: an error of a domain CHECK (Fn::domain_check's check `i` of `v`) and of a
    // partition key's expression placed in its source (on the error's path only).
    Error (*domain_check_error)(Error err, const BExpr& call, size_t i, const Value& v, Ctx& ctx);
    Error (*partition_key_error)(Error err, const PartTree& tree, const PartNode& node, size_t k, const Row& row, Ctx& ctx);
};

extern AnalyzeOps analyze_ops;

// The engine's live sessions (docs/sql-notify-design.md; the registry of
// docs/sql-system-catalog-design.md 3): in the process's memory.
struct SessionEntry {
    // P3.2: the sessions are of several threads; the entry is written by
    // its session and read by the others (pg_stat_activity, a NOTIFY's
    // delivery) under it. pid and backend_start are set before the entry is
    // registered and do not change.
    mutable std::mutex mutex;
    int32_t pid{};
    std::set<std::string, std::less<>> channels;   // LISTEN's, committed
    std::deque<Notification> inbox;
    // The inbox not empty: read without the lock (a session becoming idle
    // checks it: a wake that came while it was busy found it busy).
    std::atomic<bool> pending{false};
    std::function<void()> wake;
    std::atomic<bool> ended{};
    // pg_stat_activity (docs/sql-system-catalog-design.md, SC3): kept as each
    // statement starts and ends. Times are timestamptz's (0: none).
    enum class State: uint8_t { idle, active, idle_in_transaction, idle_in_transaction_aborted };
    State state{State::idle};
    std::string user, application;   // session_authorization, application_name
    std::string query;                // the running or the last statement's text
    // A server's: the client's text (a Query's whole, an Execute's Parse's), the
    // query shown for each statement it runs (Q-R26: its implicit COMMIT's).
    std::string client_query;
    // Waiting for another session's transaction (a server's lock): "Lock".
    std::string wait_event_type, wait_event;
    // The startup's parameters (a server's): their RESET's, DEFAULT's and RESET
    // ALL's values, PostgreSQL's (Q-R26: the built-in defaults), by lower-case name.
    std::map<std::string, std::string, std::less<>> reset_values;
    int64_t backend_start{}, xact_start{}, query_start{}, state_change{};
    // CC2 (docs/msqld-concurrency-design.md): the session this one waits for
    // (the branch's writer, a server's database: its holder) and since when,
    // under the registry's mutex: an edge of the waits-for graph.
    const SessionEntry* waits_for{};
    int64_t waits_since{};
};

// The relations as the catalog numbers them (pg_class.oid, regclass:
// docs/sql-pg-compat-design.md, P4): tables, views, indexes (a unique key's
// too) and the attached relations, PostgreSQL's OIDs for its system ones.
struct RelationRef {
    uint64_t oid{};
    uint64_t schema{};
    std::string name;
    char kind{};        // r, v, i, S
};

}   // namespace memoria::sql
