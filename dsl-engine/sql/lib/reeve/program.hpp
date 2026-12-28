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

// A module compiled: instructions for a machine of a stack, a function a list of them
// (docs/reeve-design.md, 9). The frames of a run are on the heap (vm.hpp).

#include "ast.hpp"
#include "rules.hpp"
#include "value.hpp"

namespace memoria::sql::reeve {

enum class Op : uint8_t {
    null_,          // push null
    constant,       // push consts[a]
    load, store,    // the variable of slot a
    load_box, store_box, new_box,   // a boxed one: the slot holds its cell; new_box: a new cell with the value taken
    load_cell, store_cell,          // a variable of a function around: the closure's cell a
    pop, dup,
    jump,           // to a
    jump_false,     // takes a value; false and null jump
    and_jump, or_jump,   // jumps to a if the value, kept, decides
    and_, or_, not_, neg,
    bin,            // a: BinOp
    field,          // strings[a]; b: `?`
    index, slice,   // slice, b: 1 has a lower bound, 2 an upper one
    doc, array,     // makes[a]
    text,           // texts[a]: its parts between b values
    call,           // the function under its a arguments
    call_fn,        // codes[a], b arguments
    call_sql,       // strings[a], a function of SQL's own, b arguments
    call_module,    // strings[a] "module", strings of the next instruction's a the function's; b arguments
    builtin,        // a: BI, b arguments
    method,         // strings[a], b arguments
    closure,        // codes[a]
    ret,
    iter,           // a sequence to an iterator
    range,          // lo, hi (a: there is one) to an iterator
    next,           // the iterator's next value on top of it, or to a; b: two variables wanted
    append,         // the value on top to the array under the iterator (a: how deep it lies)
    try_, end_try,  // errors go to a
    sql,            // pieces[a]: its captures on the stack
    rules,          // rules[a], b arguments
    as_,            // types[a]
    match,          // patterns[a]: the value stays; to b if it does not fit
    no_match,
    push, set_field,   // list.push(x): a value to the array of the variable; draft.f = x: strings[a]
    module_const,   // consts of the module, a
    foreign_const,  // strings[a] "module.name"
    commit,         // a task's statement ended
    begin, end,     // transaction { .. }
    // Actors (docs/reeve-actors-design.md). The actor is under the b arguments.
    self,           // the one whose action or handler this is
    actor_new,      // module's actors[a], b arguments
    actor_upgraded, // likewise, one argument: the rows of its former states
    send,           // strings[a] the event
    call_actor,     // likewise, and its answer
    ask,            // strings[a] a function
    do_,            // codes[a], an action: ordered
    cancel,         // codes[a]; makes[b]: 0 where any argument will do, and it is not on the stack
    action_id,
    service,        // strings[a] the service, strings of the next instruction's a its function; b arguments
    stub,           // likewise; takes a function value
};

struct Ins {
    Op op;
    int32_t a{}, b{};
    Pos pos{};
};

// How an array or a document is made of the values on the stack: a key each, "" of a
// document's `..value`; an array's: 1 a value, 0 `..value`.
struct Make {
    std::vector<std::string> keys;
    std::vector<uint8_t> one;
    ShapeP shape;                     // a document without `..`: its names
};

struct Code {
    const Fn* fn{};
    std::string name;                 // for messages: "take", "take:fn" a function value's
    int params{};
    int slots{};
    std::vector<Ins> code;
    std::vector<bool> boxed_param;
    std::vector<VT> quick;            // a parameter's type told by its value's: null: none given; bound: look closer
    // Its variables, and the instructions where they have a value (an error's report, a run's steps).
    struct Seen {
        const Var* var;
        int from{}, to{INT32_MAX};
    };
    std::vector<Seen> seen;
    // A closure's cells: a slot of the function around (>= 0), or that one's cell (~n).
    std::vector<int> cells;
};

struct Program: std::enable_shared_from_this<Program> {
    uint64_t number{};                // of its own in the process: an address comes back when a program is gone
    std::shared_ptr<const Module> module;
    std::string text;                 // the module's
    std::vector<Val> consts;
    std::vector<std::string> strings;
    std::vector<std::vector<std::string>> texts;
    std::vector<Make> makes;
    std::vector<const SqlPiece*> pieces;
    std::vector<const Type*> types;
    std::vector<const Pattern*> patterns;
    std::vector<Code> codes;          // the module's functions first, by their numbers
    std::vector<int> const_codes;     // the constants' expressions
    std::vector<int> test_codes;
    std::vector<int> rules_codes;     // give the captures of a set of rules, from its arguments
    std::vector<RulesRead> rules;
    std::vector<std::vector<int>> handler_codes;       // by actors, in the order of their handlers
    std::vector<std::vector<int>> actor_rules_codes;   // by actors: the captures of its sets of rules
    int schema(std::string_view name) const noexcept;
    int line(Pos at) const noexcept { return int(line_column(text, at).first); }
};

std::shared_ptr<const Program> compile(std::shared_ptr<const Module> m, std::string text);

}
