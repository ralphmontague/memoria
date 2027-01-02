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

// L4's vocabulary (docs/sql-l4-design.md, S4c): what the numbers of an L4 document mean (a
// Call's `func`, an Agg's, a WinSpec's, a Srf's `kind`), and the specifications of the calls
// that have more than arguments. The binder writes in it, an engine reads it; `E` is a
// scalar: the binder's (lib/analyze/bound.hpp's SExpr) or the row engine's (BExprP).

#pragma once

#include "../catalog/catalog.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace memoria::sql {


// Fn::json_fn's functions (args[0] the number).
enum class JsonFn: uint8_t {
    // -> ->> #> #>> of json or jsonb (the first argument's type), a key or an index
    field, field_text, element, element_text, path, path_text,
    // jsonb's
    contains, contained, exists, exists_any, exists_all,
    concat, delete_key, delete_index, delete_keys, delete_path,
    // json's or jsonb's
    typeof_, array_length,
    // J2.2: jsonb_set(target, path, new, create), jsonb_set_lax(..., create, treatment)
    // (not strict), jsonb_insert(target, path, new, after), json(b)_strip_nulls(v, in_arrays),
    // jsonb_pretty(v)
    set, set_lax, insert, strip_nulls, pretty,
    // J3.2: jsonb_path_exists, _match, _query_array, _query_first (target, path, vars,
    // silent); the operators @? and @@ the first two of (target, path)
    path_exists, path_match, path_query_array, path_query_first,
    // J2.3, json or jsonb by the result's type. to_json(v, mod): v's JSON (mod its
    // type's, a record's shape); row_to_json, array_to_json(v, mod, pretty);
    // build_object(k1, v1, ...): keys texts, values JSON texts (to_json's), not
    // strict; build_array(v...): not strict; object(text[] [, text[]])
    to_json, row_to_json, build_object, build_array, object,
    // J4.1, SQL/JSON's: sql_object(absent, unique, k1, v1, ...) and sql_array(absent,
    // v...) json_build_object_worker's and json_build_array_worker's (not strict); parse(text,
    // unique) JSON()'s; is_json(text | json | jsonb, kind, unique) IS JSON's (kind 0 VALUE,
    // 1 SCALAR, 2 ARRAY, 3 OBJECT); to_bytes(text) convert_to's of UTF8, from_bytes(bytea)
    // convert_from's
    sql_object, sql_array, parse, is_json, to_bytes, from_bytes,
    // PB1: json[b]_populate_record(base, json) (not strict): a record of the
    // result's shape, absent keys the base's
    populate_record,
};

// json[b]_each and the like: a set of a json value's parts.
enum class JsonSrf: uint8_t { each, each_text, object_keys, array_elements, array_elements_text, path_query };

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
    // signature's index (an int4 constant, core/tsearch_signatures.inc); strict
    ts_fn,
    // PostgreSQL's pg_input_is_valid, pg_input_error_info: args[1]'s type the type
    input_is_valid, input_error_info,
    // PB3: bit strings' functions (args[0] the varbit::Op, core/signatures.hpp); strict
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
    compare_copies,     // msql_compare([database]) (docs/copies-compared-design.md)
    change_group,  // msql_group_add(address), msql_group_remove(number), msql_group_replace(number, address) (docs/group-servers-design.md)
    move_in_group, // msql_group_move(number, address)
    // Sequences (docs/sql-sequences-design.md, SQ1): args[0] the sequence's
    // OID; setval's value and is_called after.
    nextval, currval, lastval, setval, seq_last_value, serial_sequence,
    set_domains,   // msql_set_domains(text) (P3.4)
    // Branches (docs/sql-branches-design.md, BR2): memoria_branch(name[, at]),
    // memoria_branch_delete(name), memoria_checkout(name), memoria_active_branch().
    branch_create, branch_delete, branch_checkout, active_branch,
    // BR3: memoria_branch_reset(name, at), memoria_snapshot().
    branch_reset, current_point,
    // docs/reeve-design.md, 11: reeve_try(code), reeve_report(), reeve_with(module, piece), reeve_interface(module); args[0] which (ReeveFn).
    reeve,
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
    wal_place,           // args: 0: the last confirmed entry; 1: that this server knows of; 2: that the session's database shows
    wal_diff,            // pg_wal_lsn_diff
    in_recovery,         // pg_is_in_recovery(): the database is led by another server (docs/msqld-copies-design.md)
    // A new one goes here, at the end: their numbers are in stored trees.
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
    bits, lot,         // Deem's: memoria/ee/chance.hpp
    path, steps, len, up, common,   // memoria/ee/path.hpp
    word, value,       // the binder's: a value of an SQL type as the word that functors take (to_datalog), and back
};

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
    dl_count, dl_sum, dl_min, dl_max, dl_mean, dl_pick,   // Datalog's: last (accumulate_dl from dl_count on)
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
    // dl_min, dl_max: values of the extremum's row, output after the aggregate's; dl_pick: of the row drawn, by the number `arg2`.
    std::vector<E> witnesses;
    // G18: an ordered-set aggregate's direct arguments (a percentile's fraction, a
    // hypothetical row's keys), their values the group's first row's.
    std::vector<E> direct;
};

inline bool ordered_set(AggFn f) noexcept { return f >= AggFn::percentile_cont && f <= AggFn::hyp_cume_dist; }

inline bool hypothetical_set(AggFn f) noexcept { return f >= AggFn::hyp_rank && f <= AggFn::hyp_cume_dist; }

// Window functions (Q6): ranking, offsets, values of the frame, aggregates.
enum class WinFn: uint8_t {
    row_number, rank, dense_rank, percent_rank, cume_dist, ntile,
    lag, lead, first_value, last_value, nth_value, aggregate,
};

template <class E> struct WinBoundT {
    BoundKind kind{BoundKind::current};
    E n;   // preceding, following: an offset (rows)
};

template <class E> struct WinSpecT {
    WinFn fn{};
    std::vector<E> args;                // an aggregate's FILTER after its arguments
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
    with,       // L4's: relations that several places read (`worktable`s), and what reads them
    kept,       // inputs[0], of no frame, its rows kept in the statement; all: for several readers; keyed: read by the
                // values of some columns, in a frame (docs/query-core-design.md, 8)
    recursion,  // inputs: the rules of `recursion`, which fill its relations; read by `relation` and `lookup`
    relation,   // the relation `cte` of `recursion`: of its rows those of `round`, whose columns bind_cols equal exprs (over no
                // slots); inputs[0]: the recursion, of a reader outside it
    // Datalog's (5.5):
    lookup,     // in; rel, or a `relation`'s fields; read; exprs: the key's values of key_cols; take: columns appended;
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
    program,    // inputs: a Datalog program's tables; program: its text (V-a)
    project_set,  // in; srfs: a column appended each, their rows side by side per input row,
                  // the shorter padded with NULL (PostgreSQL's ProjectSet, P3)
    lateral,    // in; in2 run per input row, exprs (over in's row) its correlation frame;
                // join inner or left (no rows: NULLs); pred over the joined row.
                // The binder's unit: in empty, exprs over the FROM's canonical slots
};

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

// JSON_TABLE's plan (J4.3): PostgreSQL's JsonTablePlan, a path's scan (its columns,
// its NESTED plan) or a sibling join (UNION of two).
struct JsonTablePlan {
    bool scan{true};
    Value path;                 // a scan's jsonpath
    std::vector<size_t> cols;   // a scan's columns (JsonTableSpec::cols' indexes)
    std::shared_ptr<const JsonTablePlan> child, left, right;
};

// `E`: a scalar, the binder's or the row engine's.
template <class E> struct JsonTableSpecT {
    std::shared_ptr<const JsonTablePlan> root;
    bool error_on_error{};             // the top-level ERROR ON ERROR: the paths' errors raised
    std::vector<std::string> names;    // PASSING's
    // The columns' values over the row [the item, PASSING's values...]: JSON_VALUE's,
    // JSON_QUERY's, JSON_EXISTS's (BK::json_expr); null: FOR ORDINALITY's.
    std::vector<E> cols;
};

// SrfCall::jrec of changes_of(relation, start): the columns `change`, `commit` and the relation's (docs/sql-changes-design.md). Its
// arguments: the relation's RID, whether the rows there are come first.
inline constexpr int JrecChanges = 64;

template <class E> struct SrfCallT {
    using Kind = SrfKind;
    Kind kind{};
    uint8_t tsrf{};   // tsearch: the function (tsearch::Srf)
    JsonSrf jsrf{};
    // json_record: json_record_fn's code (1 jsonb, 2 a set, 4 populate's base
    // first; 16 reeve_rows(number), the rows an array of documents of Reeve's has;
    // 48 reeve_state("module.actor.state"), the rows its actors have),
    // `shape` the columns' record shape.
    uint8_t jrec{};   // (8: the base a record of no type, the shape a column definition list's)
    int32_t shape = -1;
    int32_t bshape = -1;   // json_record: such a base's own shape (-1: its values')
    int col = -1;   // json: the rows' column; -1 a record of them (one column: it)
    std::shared_ptr<const JsonTableSpecT<E>> jtable;   // json: JSON_TABLE's rows (J4.3)
    FunctionP ufn;                                 // user: the function (col as json's)
    std::vector<E> args;
    SqlType type;
};

}   // namespace memoria::sql
