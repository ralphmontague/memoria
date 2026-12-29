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

// Values of a running program (docs/reeve-design.md, 5, 6). A number, a boolean and null are in
// the value; the rest is an object counted by its holders, without atomics: a run stays on one
// thread (9). What goes into the database or out of it is SQL's value, a document a jsonb (Writ).

#include "ast.hpp"

#include "../types/sql_types.hpp"

#include <memoria/sql/text_pool.hpp>
#include <memoria/sql/value.hpp>

#include <functional>
#include <span>
#include <utility>
#include <vector>

namespace memoria::sql::reeve {

struct Program;   // a module compiled (program.hpp)

enum class VT : uint8_t { null, boolean, integer, real, text, scalar, array, doc, draft, fn, relation, ruleset, actor, stream, object, bound };

class Val;
struct Obj;

// Objects that nobody holds any more. A value in a value in a value .. goes one after another, however deep: what an object holds
// is taken out of it before it is destroyed.
class Gone {
public:
    void take(Val& v) noexcept;
    void take(std::vector<Val>& vs) noexcept;

private:
    friend class Val;
    Obj* first_{};
};

struct Obj {
    union {
        uint32_t refs{};
        Obj* next;                    // in Gone: nobody counts then
    };
    virtual ~Obj() = default;
    // Its values, where they can hold such an object as well: all of them to `to`.
    virtual void let_go(Gone&) noexcept {}
};
struct TextO;
struct ScalarO;
struct ArrayO;
struct DocO;
struct FnO;
struct RelationO;
struct RulesetO;
struct ActorO;
struct StreamO;                       // streams.hpp
struct ObjectO;                       // objects.hpp

class Val {
public:
    Val() noexcept: i_{} {}
    Val(const Val& o) noexcept: t_(o.t_), st_(o.st_), i_(o.i_) { if (held()) o_->refs++; }
    Val(Val&& o) noexcept: t_(o.t_), st_(o.st_), i_(o.i_) { o.t_ = VT::null; }
    Val& operator=(Val o) noexcept
    {
        std::swap(t_, o.t_);
        std::swap(st_, o.st_);
        std::swap(i_, o.i_);
        return *this;
    }
    ~Val() { if (held() && --o_->refs == 0) destroy(o_); }

    static Val of(bool b) noexcept { Val v; v.t_ = VT::boolean; v.i_ = b; return v; }
    static Val of_int(int64_t i, TypeId t = TypeId::int4) noexcept { Val v; v.t_ = VT::integer; v.st_ = t; v.i_ = i; return v; }
    // An integer of the least type that holds it, int at least, as SQL reads a literal.
    static Val of_literal(int64_t i) noexcept { return of_int(i, i >= INT32_MIN && i <= INT32_MAX ? TypeId::int4 : TypeId::int8); }
    static Val of(double d) noexcept { Val v; v.t_ = VT::real; v.st_ = TypeId::float8; v.d_ = d; return v; }
    static Val of(VT t, Obj* o) noexcept { Val v; v.t_ = t; v.o_ = o; o->refs++; return v; }
    static Val of_text(std::string s);

    VT type() const noexcept { return t_; }
    bool null() const noexcept { return t_ == VT::null; }
    bool is(VT t) const noexcept { return t_ == t; }
    bool b() const noexcept { return i_ != 0; }
    int64_t i() const noexcept { return i_; }
    double d() const noexcept { return d_; }
    TypeId int_type() const noexcept { return st_; }
    const std::string& text() const noexcept;
    template <class T> T& as() const noexcept { return *static_cast<T*>(o_); }
    Obj* obj() const noexcept { return held() ? o_ : nullptr; }

private:
    friend class Gone;
    bool held() const noexcept { return t_ >= VT::text; }
    static void destroy(Obj* o) noexcept;
    VT t_{VT::null};
    TypeId st_{};
    union {
        int64_t i_;
        double d_;
        Obj* o_;
    };
};

// A document's fields' names, shared by the rows of a query; with the types, where SQL or a
// schema gave them.
struct Shape {
    std::vector<std::string> names;
    std::vector<SqlType> types;       // empty: not known
    int find(std::string_view n) const noexcept
    {
        for (size_t i = 0; i < names.size(); i++) if (names[i] == n) return int(i);
        return -1;
    }
};
using ShapeP = std::shared_ptr<const Shape>;

struct TextO: Obj { std::string s; };
struct ScalarO: Obj {                 // numeric, a time, uuid, bytes, ...
    SqlType type;
    Value v;
    TextPool pool;                    // the value's bytes
};
struct ArrayO: Obj {
    std::vector<Val> v;
    ShapeP rows;                      // rows of a query, documents of a schema: their columns (none: not known)
    SqlType elem{};                   // its elements' type where one was given: an empty array has no other sign of it
    void let_go(Gone& to) noexcept override { to.take(v); }
};
struct DocO: Obj {                    // a draft too
    ShapeP shape;
    std::vector<Val> v;
    void let_go(Gone& to) noexcept override { to.take(v); }
};
// A boxed variable. A function that is in a variable that it uses itself holds itself: all objects that do so go
// through a cell, so the run knows its cells and empties those that are left (Run::cell()).
struct Cell: Obj {
    Val v;
    Cell** at{};
    Cell* next{};
    ~Cell() override { unlink(); }
    void let_go(Gone& to) noexcept override { to.take(v); }
    void link(Cell*& first) noexcept
    {
        next = first;
        if (next) next->at = &next;
        at = &first;
        first = this;
    }
    void unlink() noexcept
    {
        if (!at) return;
        *at = next;
        if (next) next->at = at;
        at = nullptr;
    }
};
struct FnO: Obj {
    std::shared_ptr<const Program> program;
    int code{};                       // its number there
    std::vector<Val> cells;           // Cell objects (VT::bound)
    void let_go(Gone& to) noexcept override { to.take(cells); }
};
struct RelationO: Obj {               // a query with its captured values
    std::shared_ptr<const Program> program;
    const SqlPiece* piece{};          // null: `table(name)` (table), or a derived relation of `rules`
    std::vector<Val> captured;
    std::string table;                // its name, quoted
    Val rules;                        // the RulesetO
    int derived{};
    std::string raw;                  // sql_text's
    void let_go(Gone& to) noexcept override
    {
        to.take(rules);
        to.take(captured);
    }
};
struct RulesetO: Obj {                // rules(..) called
    std::shared_ptr<const Program> program;
    int rules{};
    std::vector<Val> args;            // the relations, by the parameters (null: a value's)
    std::vector<Val> captured;
    void let_go(Gone& to) noexcept override
    {
        to.take(captured);
        to.take(args);
    }
};
struct ActorO: Obj {
    std::string module, actor;
    std::string id;
};

inline const std::string& Val::text() const noexcept { return static_cast<TextO*>(o_)->s; }

// Where a stream stands and cannot.
inline constexpr std::string_view StreamHint = "`rows(s)` is an array of all that comes, `for x in s { .. }` goes through it";
// And an object of a service's.
inline constexpr std::string_view ObjectHint = "it is of this run alone: keep what it takes to ask the service for it again";
// What a value is, for messages: "a text", "a document".
std::string kind_of(const Val& v);
// A value's text, `"${x}"`'s and fail()'s: SQL's text of a scalar, JSON of a document.
Expected<std::string> show(const Val& v);
Expected<void> to_json(const Val& v, std::string& out);

// SQL's value as the program's; strings are copied. A jsonb is a document, an array of it an
// array, a record a document.
Expected<Val> from_sql(const Value& v, SqlType t);
Expected<Val> from_json(std::string_view text);
// The program's as SQL's: a document and an array of documents a jsonb, another array an
// array, its bytes in the pool.
struct SqlArg {
    Value v;
    SqlType type;                     // unknown: by its place in the statement (null, an empty array)
};
Expected<SqlArg> to_sql(const Val& v, TextPool& pool);
Expected<Value> to_jsonb(const Val& v, TextPool& pool);
Val scalar(const Value& v, SqlType t);

// The columns that an array of documents has as a relation: as known, or from the documents.
Expected<ShapeP> columns_of(const ArrayO& a);
// A type as SQL writes it in a column definition.
std::string sql_type_name(SqlType t);

// `==`: null equals null, documents and arrays by content, numbers by value.
// `poll`, if given, is asked now and then whether to go on: parts that stand in many places each are compared in each.
Expected<bool> equal(const Val& a, const Val& b, const std::function<Expected<void>()>& poll = {});

Unexpected fail(std::string_view kind, std::string what, std::string_view hint = {});

}
