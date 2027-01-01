# Reeve, a scripting language for the database

**Status:** 2026-12-26. ML1 to ML3 are built (section 14): modules, functions, relations as values, sets of rules, tasks, a module's tests. ML4 is (section 11): code tried and undone, reports, steps, `msql --mcp`; the program as relations; why a row of rules is there. ML5 is, actors in tests and in msqld ([reeve-actors-design.md](reeve-actors-design.md)). Services are ML6, [reeve-services-design.md](reeve-services-design.md): calls over HRPC from tasks and actions, streams, a module as a service, objects that a service gives; all its steps are built. What was built otherwise than proposed is in 4.2 and 7.1. What the user decided is marked **(user)**. The rest is proposed; the
questions are in section 15. Points marked *(trial)* came from [the first trial on paper](reeve-trial.md); the user has agreed to them, 2026-12-26. *(trial 2)* is from the second one, of the same day; the user has agreed to these too, 2026-12-26. Actors are written in this language: [reeve-actors-design.md](reeve-actors-design.md) says how they run, this document how they are written.

## 1. What it is for

- **A simple dynamic glue language (user)**: a hybrid of control flow, SQL and Datalog, for stored functions, actors and whatever else is dynamic. What is not checked statically is
  checked at run time.
- **Two reasons to leave PL/pgSQL (user).** The first is programming in the large: abstractions, reuse of code, debugging. The second is a dynamic language for models: much introspection, good
  debugging, work over MCP with few tools, fast iteration.
- **Logos has another purpose (user)**: heavy functions, compiled. PL/pgSQL stays for PostgreSQL's programs.
- **The full SQL and the full Datalog that we support are in it (user)**, by adapted grammars. This is the main difficulty of the syntax, section 4.
- **Writ is integrated as in Logos (user)**, section 5.
- **The runtime works with our fiber IO; the language has no threads, no fibers and no IO (user).** Integration with Memoria and HRPC is provided for, sections 9 and 10.

```
module logistics;

pub fn recent(t: relation, days: int) {
    return sql select * from $t where at > now() - $days * interval '1 day';
}

rules routes(roads: relation) {
    reach(a, b) :- roads(a, b).
    reach(a, c) :- reach(a, b), roads(b, c).
}

pub fn stuck(city: text) {
    let ok = routes(recent(roads, 7)).reach;
    for r in sql select id, dest from orders where dest not in (select b from $ok where a = $city) {
        sql insert into problems values ($r.id, 'no way to ' || $r.dest);
    }
}
```

## 2. The name

**Reeve (user, 2026-12-26)**: Old English *gerēfa*, the steward who runs an estate for its lord. It stands beside Deem, Writ and Hest. A quick search found no language and no database of this name; there are several small projects called Reeve, two of them agents.
This was not a trademark search. *Milpa* was the other candidate.

## 3. The base

Braces, `let`, `fn`, `if`, `for`, `while`, `match`, `return`: the look of a simplified Logos. Statements end with `;`.

- **Types are optional.** A parameter without a type takes anything; one with a type is checked at the call. At definition the names, tables, columns and numbers of arguments are checked, as far as they are known.
- **One arithmetic.** The operators are the SQL engine's: `7 / 2` is 3 in both, `1.5` is a `numeric`, an overflow is an error. One exception: `==` and `!=` treat null as a value, as `IS NOT DISTINCT FROM` does.
- **A null in a condition counts as false (user, 2026-12-26)**, in `if`, `while` and `assert`, as in PL/pgSQL.
- **`==` compares documents and arrays by content**, numbers by value. `and` and `or` go from left to right and stop when the answer is known, unlike SQL's. *(trial)*
- **`list.push(x);`** puts a new array into the variable; the old one does not change for others who hold it. *(trial)*
- **`coalesce(x, 1)`**, and `a[i..j]` for a part of an array. *(trial 2)*
- **Functions are values**, closures too. There are no classes.
- **An error has a kind, a message and data**: `fail("no_stock", "only 3 left", @{sku: $s})`. SQLSTATE is the kind of the engine's errors.
- **`try { .. } catch e { .. }` undoes what was written in it.** It is a savepoint, taken at the first write, so a `try` that only reads costs nothing in the store. As in PL/pgSQL, a cancelled statement and the store's own
  errors are not caught. On an OLTP store DDL in a `try` cannot be undone (0A000), as with savepoints now.

## 4. Three languages in one text

### 4.1. How not to do it

- **A fourth grammar with a part of SQL in it.** `sql.peg` has 2,214 lines and had 8 commits in the last 30 days. A copy would soon be behind.
- **Queries as strings.** That is PL/pgSQL's `EXECUTE`: errors come at run time, places in the text are lost, and values are pasted into queries.

*Proposed first:* three grammars, each with its own lexer, that call each other over one text. It asked for four things of Logos's generator: an embed by prefix, a rule left open for the caller, a memory of embeds by position, one furthest error for all.

### 4.2. How it is built

**A piece is cut out by its own language's lexical rules, and then parsed by that language's parser.** Nothing changed in Logos, in `sql.peg`'s expressions or in `datalog.peg`.

1. The language has a parser of its own, written by hand as PL/pgSQL's is (`lib/reeve/parse.cpp`). It goes on after an error, so several come at once.
2. After `sql` it walks over the text by SQL's lexical rules: strings, names in quotes, comments, brackets. By 4.5 a statement ends at a `;`, `)`, `}` or `{` outside its own brackets, so where it ends can be told without a grammar. In `rules { .. }` it is the closing brace by Datalog's rules.
3. The captures on the way are parsed as expressions of the language and taken out. What is left, with `$1`, `$2` in their places, goes to the same `parse_sql` that a client's text goes to; for Datalog a capture is a variable that the rule gets from a relation of one row.
4. **Whether a capture is a value or a relation is told by SQL's parser.** It is a parameter first. If the parser stops at that parameter, a name takes its place and the text is parsed again.
5. A map of the pieces' places gives an error its line and column in the module.

So the language has the full SQL by construction, as the first proposal had, and G2 needs no gate. The price is that SQL is parsed once more for each relation captured, at the definition only. Words expected by the generated parsers are not told in the messages; that would be work in the generator.

### 4.3. What SQL gets

| In a module's SQL | Where it may stand | What it is |
|---|---|---|
| `$name` | an expression, wherever a parameter may stand | the variable's value, as a typed parameter, never as text |
| `$name` | an item of FROM; the target of INSERT, UPDATE, DELETE, MERGE | a relation, or an array of documents (FROM only); a target has to be a table |
| `${expr}` | the same places | an expression of the language |
| `$r.id`, `$o.items` | the same places | a field of a document; the dots after `$name` belong to the capture. In Writ literals too *(trial)* |
| `$t` of `table(name)` | wherever a table's name stands, `create table if not exists $t (..)` too *(trial)* | the table with this name, which need not be there yet |
| `@{..}`, `@[..]` | an expression | a Writ literal |

In plain SQL, sent by a client, these are syntax errors. Refused in a module, with the way round: `$1` as a parameter.

- **A name without `$` is a column, never a variable.** PL/pgSQL's ambiguity (42702) cannot arise. If there is no such column and there is a variable, the error says "write $city".
- **`a$b` stays one name**, as in PostgreSQL. `$a$ .. $a$`, a string with a tag, is refused in a module.
- **A table's or column's name from a variable** is not pasted into a query. `table(text)` gives the relation with this name, with the reader's rights. The rest is `sql_text(text, args)`, the engine's EXECUTE, which stands out in a review.

### 4.4. Where a piece of SQL begins

**All SQL begins with the word `sql` (user, 2026-12-26)**, a query as well as a statement; `SQL` is the same word.

```
sql insert into log values ($id, now());
let late = sql select * from orders where due < now();
for r in sql select id from orders { .. }
sql { create table t (a int); create index on t (a); }
```

- **`sql` is the only word that SQL takes from the language.** Names like `show`, `set`, `values` and `close` stay free for functions and variables.
- **Inside SQL the word is not repeated**: a subquery is SQL's own. Inside `${..}` the language has begun again, and a query there needs its `sql`.
- **A forgotten `sql` has a message of its own.** Where the parse fails at a word that begins a statement of SQL, the error says "SQL begins with `sql`: write `sql select ..`".
- **Datalog is the same**: it stands after `rules`, `rules { .. }` or `rules name(args) { .. }`.

What cannot run inside a function is refused as in PL/pgSQL: BEGIN and COMMIT, COPY from the client, LISTEN, CREATE DATABASE.

### 4.5. Where it ends

There are two forms. `sql { .. }` ends at its brace: it holds several statements, or one query where a value is wanted. `sql` without a brace takes one statement, as far as SQL's rule goes:

- **`;`, `)` and `}`** outside its own parentheses are no part of a statement, so it ends there.
- **`{` is not a character of SQL.** `for r in sql select id from orders o { .. }` ends before the brace, with `o` as the alias.
- **The comma belongs to SQL.** In `f(sql select a from t, u)` there is one argument, a join of `t` and `u`. With other arguments beside it a query stands in braces: `f(sql { select a from t }, 3)`. A comma after a query without them is an error that says this.
- **An operator after a query belongs to it.** `let n = sql select count(*) from t + 1` is an error of SQL. `value(sql select count(*) from t) + 1` is what was meant.

### 4.6. What Datalog gets

- `$name` and `${expr}` as values in rules, and relations as parameters of a rule set.
- **`$name` has a meaning in Datalog already**: Soufflé's constructor of a variant, `$Cons(1, x)` or `$Nil`. In a module `$Cons(..)`, with parentheses, is a constructor, and without them it is a capture. So a constructor without arguments is written `$Nil()`, which the grammar takes today. If `$Nil` is no variable and is a constructor, the error says so.
- The block ends at the `}` that begins no item. Components and variants have braces in pairs, inside their own rules.
- **Words of Datalog that are good names**, `contains` and `match`: if a relation or a parameter of the rules is called so, the word is its name there. Two models of three met this. *(trial)*
- **The scan before the parse has to go.** Today a dot inside a name like `crm.company` is replaced in the text by another byte, since the lexer would take `.comp` for a directive. That scan does not know where the Datalog ends. It becomes a rule of the lexer.
- Refused in a module: `.input` and `.printsize`, as in views. `event`, `state`, `timer`, `action`, `.phase`, `+r`, `-r` are for actors.
- Since 2026-12-31 a module's rules may have keys, `.over`, `least`, `circular`, `may r` and `gap r` in a body, facts as values and the library by `.use`: they run in a machine then, which is made for the call ([deem-reeve-design.md](deem-reeve-design.md), 7). `.budget` is for actors too.

### 4.7. Comments and strings

| | the language | SQL | Datalog |
|---|---|---|---|
| comment to the end of the line | `//` | `--` and `//` | `//` |
| comment in the middle | `/* */` | `/* */` | `/* */` |
| a string | `"..."` | `'...'` | `"..."` |
| `"..."` is | a string | a name | a string |

This is the price of having the real SQL, and the mistakes are known in advance: `where city = "Riga"`, `--` in the language, `[]` for `@[]`. Each gets a message with the right spelling.

**`//` is a comment in a module's SQL as well** *(trial)*: all three models wrote it, and no operator of our SQL has this spelling. In SQL from a client it stays an error, so the lexer is told by its caller.

### 4.8. How a module comes in

From MCP and over HRPC the text comes as it is. From a PostgreSQL client it is `CREATE MODULE logistics AS $reeve$ .. $reeve$`, since psql cuts at `;` and knows such strings. Our SQL knows strings with tags too. The tag is needed because a function's body in the module may use `$$` itself.

## 5. Values are Writ

Every value is a Writ value: numbers, texts, times, arrays, documents. A `jsonb` of our engine is a Writ image already ([sql-json-design.md](sql-json-design.md), R2), so a document goes into a column and out of it without conversion of its form.

```
schema Item  { sku: text, qty: int, price: numeric }
schema Order { id: int, items: [Item], note: text? }

pub fn accept(msg: any) {
    match msg {
        @{kind: "order", body} => {
            let o = body as Order;                                   // checked here
            sql insert into lines select $o.id, sku, qty from $o.items;  // a document as a relation
            return @{ok: true, id: $o.id, total: ${sum(i.qty * i.price for i in o.items)}};
        }
        @{kind: "cancel", id} => { sql delete from lines where order_id = $id; }
        other => { fail("unknown message", other); }
    }
}
```

- **One capture for all**: `$name` and `${expr}` mean the same in a Writ literal, in SQL and in Datalog.
- **Patterns** in `match`, with `..` for the rest. A comprehension: `@[x * x for x in arr if x > 0]`.
- **A field `T?` may be missing**, and `as` puts a null in its place. **A field that the schema does not name is refused**, by its name, unless the schema ends with `..`. *(trial)*
- **`schema` as in Logos**, checked at run time by `as`, which names the path of what does not fit: `items[3].qty: a text, int expected`. Schemas have 52 fields at most today (Logos's ADR 0065); a row of a wider table is a Writ `Row`.
- **`doc.a` of a missing field is an error** that names similar fields; `doc.a?` is null.
- **Documents do not change.** `@{..$o, note: "x"}` is a new one. A large one is built as a draft: `let d = draft(); d.a = 1;`.
- **A document is a graph source** for both: `from $o.items` in SQL, `**` for any depth in Datalog. Texts are made by Trama's templates.
- **There are no macros in the first version.** A program can be read as a document.

## 6. A relation is a value

- **A query in a variable is not run.** It is a plan (L4) with the values that were captured. It can be passed to a function, returned, and stand in FROM of another query or as a parameter of a rule set. The engine then sees one query and can move a condition through all of it.
- **It is read at the moment of use**, as a view is. The captured values are those of the moment it was made; the tables are read as they are when it runs. `keep(q)` takes the rows now and holds them, in memory: 100,000 rows of three columns take 9 MB.
- **It runs when rows are asked for**: `for`, `rows(q)`, `row(q)` (one row, an error if there are more), `value(q)` (one row of one column, null without a row), `exists(q)`, `count(q)`.
- **A statement that writes runs where it stands, once.** Its RETURNING gives rows, already taken.
- **A relation does not write.** A query that calls a function which writes rows is an error at run time, since nobody could say how many times it will run.
- **A query as a statement by itself is an error**: its rows go nowhere.
- A relation cannot be stored in a table or sent in a message. Its rows can.

**Plans.** A query's plan is kept by its place in the module, the types of the captured values and the plans of the captured relations. The second run with the same ones binds nothing. A program that builds a new shape of a query each time pays for a bind each time; that cost has to be measured (section 13).

## 7. Modules

A module is an object of the catalog with an owner, rights, a version and dependencies, changed in a transaction. It holds functions, rule sets, schemas, constants, actors and tests.

- **It is a namespace, as a schema is.** `select logistics.stuck('Riga')` calls its function from SQL. 
- **Everything is closed unless it says `pub` (user, 2026-12-26)**: functions, tasks, rule sets, schemas, constants, actors, and in an actor its events, states and functions. Closed means that only the module's own code can name it. SQL of a client, other modules and those who hold a reference to an actor are outside.
  - `pub` opens, and rights say to whom: a client needs EXECUTE, INSERT or SELECT on it as on any object.
  - In an actor `pub` counts only if the actor is `pub`; without that it is refused at definition, as it would open nothing. A `pub` function whose signature names a closed schema is refused too.
  - Timers and actions have no `pub`: nobody outside sets the one or orders the other.
  - The owner of a module sees all of it in the relations of the program (section 11), closed or not. Its tests are its own code.
- **`use crm.money as m;`** names another module. A change of a module checks those that use it. If one breaks, the change is refused with the list, and several modules can be changed in one transaction.
- **A run keeps the version it began with.**
- **Tests are in the module**: `test "a late order" { .. }`. A test runs in a transaction that is rolled back.
- **An actor is tested with a clock and with services of the test's own** *(trial)*: `pass(interval("12 days"));` moves the time and makes all steps and actions that are due on the way; `stub mail { fn send(m) { .. } }` takes the service's place. Both are a `Host` (section 9). `error_of(f)` undoes what `f` wrote, as `try` does.
- **Rights**: a function has the caller's rights if nothing is said, as in PostgreSQL. An actor's handlers have the owner's.
- **A function is the same whoever calls it** *(2026-12-29)*: from SQL, from another module and over HRPC. The caller needs `USAGE` on the module and `EXECUTE` on the function, asked at each call, and `SECURITY DEFINER` and `ALTER FUNCTION .. SET` hold. Within one module functions call each other as code does: without rights and with the settings that there are. A task commits, so it has no settings of its own: one that `ALTER PROCEDURE` has given some is refused when it is called, `2D000`.

```
test "an order without stock" {
    sql insert into stock values ('A1', 0);
    let e = error_of(fn() { accept(@{kind: "order", body: @{id: 1, items: [@{sku: "A1", qty: 1, price: 2.0}]}}); });
    assert(e.kind == "no_stock");
}
```

### 7.1. In the catalog

There is no new kind of object. `CREATE [OR REPLACE] MODULE [name] AS $$ .. $$` makes a schema with the module's name and functions of the language `reeve` in it, so owners, rights, dependencies, pg_dump and a reopened store work as they do for functions:

- `m.module()` has the whole text as its body, and gives it.
- `m.test()` runs the tests, each undone after it: the test, whether it holds, the error.
- Each `pub fn` is a function and each `pub task` a procedure. One that takes a relation or a function is for other modules only. A `pub fn` may not be called `module` or `test`.

| In the module | In SQL |
|---|---|
| `int`, `bigint`, `float`, `numeric`, `text`, `bytes`, `uuid`, times | the same, `bytea`, `float8` |
| `any`, a schema, no type | `jsonb` |
| `[T]` | an array, of documents a `jsonb` |
| `fn f(..) -> T` | the result's type; none: `jsonb` |
| `-> [Schema]` | rows with the schema's fields as columns |

`DROP MODULE` drops the module's functions, and the schema if nothing else is in it. A changed module drops the functions it no longer has; if a view uses one, the change is refused. A module that calls another is not checked again yet when that one changes: a call that no longer fits is an error at run time.

**A function of SQL is called by its name**, `upper(x)`, `substr(t, 1, 3)`, where the module and the language have none of that name. The definition refuses a name that nobody knows.

**A composed relation is composed as text** (R1 holds by construction): the captured query in brackets, its values as further parameters. An array of documents is `reeve_rows(n)`, its rows held under a number while the statement runs. A set of rules is a CTE for each relation given to it and a program `datalog '..'` over them. Statements are kept by their text and the parameters' types. A null in what is given to rules is an error with the column's name.

**A captured query's names are its own.** If the outer query has a `with t as (..)` and a query captured in it reads a table `t`, it reads the table. The machine gives the binder the places of the captured texts in the composed one, and a name in such a place never means a WITH query from outside it (`ClosedTexts`).

## 8. Actors

**An actor is a module's part with events, states, timers, rules and handlers (user).** An instance is its state and its queue.

```
const period = interval("3 days");
use service mail;

pub actor clerk {
    pub event placed(amount: numeric);
    pub event paid();
    pub state open(amount: numeric);          // pub: can be read from outside by SELECT
    timer remind(at: timestamptz);

    rules {
        +open(s) :- placed(s).
        +remind(t + $period) :- placed(_), now(t).
        -open(s) :- paid(), open(s).
        send_mail(cat("Still open: ", to_string(s))) :- remind(_), open(s).
    }

    on placed(amount) {                       // in the step
        if amount <= 0 { reject("the amount must be positive"); }
    }

    do send_mail(body: text) retry 3 {        // after the step
        mail.send(@{to: "office", text: $body, key: ${action.id}});
    }

    pub fn debt() { return sql select sum(amount) from open; }
}

let c = clerk.new();
send c.placed(10);
let d = value(ask c.debt());
```

There are two kinds of code in it, and the difference is what makes a replay possible:

| | `rules` and `on`: in the step | `do`: after the step |
|---|---|---|
| reads and changes the state | yes | no |
| sends messages, orders actions | yes | sends messages |
| tables of the main database, services, long waits | no | yes |
| time | `now`, the entry's time; no `random()` | the clock |
| in a replay | runs again, with the same result | does not run |

- **Rules are optional.** A state is changed in `on` by SQL, `sql insert into open values (..)`, `sql delete from open`, which is what `+open` and `-open` are in a rule.
- **A `do` declares the action and how it is carried out.** (An earlier sketch had `action` and `do` apart.) It says `retry n` or `once`; there is no default. After a crash in the middle a `retry` runs again. A `once` does not: the actor gets the event `send_mail.unknown(body)` and decides. When the retries are used up, it gets `send_mail.failed(body, why)`. Both have the action's own arguments, so a rule can join them with the state.
- **From a handler** an action is ordered by `do send_mail(..);`, in a rule by its head.
- **`on` takes** events, timers and the outcomes `x.failed` and `x.unknown`. By SQL it reads and writes states and timers. *(trial)*
- **`on new(name, model) { .. }`** takes the arguments of `watcher.new(..)`, the first message there is. *(trial)*
- **An event without `pub` can be sent only from within the module (user, 2026-12-26).** `event settled(ref, result)`, by which an action tells the actor what the bank said, must not be open to everybody who has the reference: a false one gives money back.
- **A state is a set of rows**, as a relation of Datalog is. If one step wishes a row in and out, it stays. *(trial 2)*
- **`next_id()`** in a handler gives the actor's next number, the same in a replay. *(trial 2)*
- **A function of the actor may write** and order actions when a handler calls it. `ask` of such a function is an error. *(trial)*
- **In a step names are the actor's relations, in a `do` the database's tables.** *(trial)*
- **Handlers run first**, one statement after the other, and each sees what the ones before it wrote. The rules see the events and the state as the handlers left it, and a row that a handler put in is `+s(x)` for them; their own changes are seen from the next phase on, as in [datalog-events-design.md](datalog-events-design.md).
- **An error is retried as a crash is**, with growing pauses. For a `once`, `failed` has to mean that it did not happen: a service answered with an error, or none had been called yet. All else is `unknown`, a crash, a lost connection and the end of `within` too. *(trial 2)*
- **`do ask(n: int) retry 3 within "5 minutes"`** ends all tries when the time is over, as `failed`, or as `unknown` if it is a `once`. *(trial)*
- **`action.id` is the same in every try.** It is what a service is given to know a repeated call by.
- **What a `do` found out comes back as an event**, `send self.mailed(..)`, in the queue like the others.
- **An action can be cancelled** from a rule, `-send_mail(b) :- ..`, or a handler, `cancel send_mail(b);`; `_` stands for any argument *(trial)*. (The machine knows no `-` of an action yet.) A `do` meets it as an error at its next wait, and it may clean up.
- **`ask`** calls a function of an actor that only reads, between its steps, and waits for the answer. It is refused in a step.
- **A new version** of the module comes to an actor through its queue. If the form of a state has changed, the module has to have a function from the old to the new one, or the version is refused at the definition. (Built, RA5: the function is a handler, `on upgrade(state) { .. }`.)

### An answer from an actor

**`call` and `reply` (user, 2026-12-26).** `send` says nothing back, and `ask` only reads. For a request, `let r = call lib.wanted(book, reader);` sends the message and waits until its step is durable. A handler or a rule gives the answer, `reply(@{lent: true})`, in the same step; a `reject` is an error at the caller.
A `call` waits for another server, so it is allowed where a service is: in a `do` and in a `task` (section 10). In a transaction it would wait for a step that comes after the commit, for ever.

### Several things at once

The language has no way to start something beside itself. What runs side by side are actors, and the `do`s of one actor. A program that has to ask two services at once orders two actions, and a rule joins the two answers when both have come. *To be watched:* whether that is too much ceremony for a
plain function; section 15, Q6.

## 9. The runtime and fibers

- **The interpreter is plain blocking code on the fiber that called it**, as the SQL executor is. Who waits is the store, a lock or a call, below the interpreter. It starts no fibers and knows none. The same interpreter runs in a test or a tool without a reactor.
- **All that waits or is outside goes through one interface, `Host`**: run a statement, call a service, the time, random numbers, send, a log. The step of an actor has a `Host` that refuses what a step may not do; a replay has one that answers from the record. So the two columns of section 8 are not a matter of discipline.
- **The frames of a program are on the heap**, not on the C++ stack. The depth of calls is then a limit that we set and not the fiber's 2 MiB, and the variables of a run that failed can be shown. (The PL/pgSQL interpreter recurses on the stack.)
- **A run stays on one thread**, so values are counted without atomics. What leaves it, a message or a result, is a Writ image. A function in a variable that it uses itself holds itself, and a count does not free it: the run knows its variables that functions hold, and empties those that are left at its end (until 2026-12-28 each such run lost its program's memory). That costs 28 instructions for each function made that holds a variable: a turn of a loop that makes one is 1936 instructions of msqld's own, 1908 before; a turn that calls one made outside, 1297, and a turn of a plain loop, 343, are as they were (release, 300 thousand turns).
- **Nothing of a thread's is held over a call that may wait**: what the engine keeps by `StackSuspend` now holds for the interpreter as well.
- **It polls** at the backward jump of a loop and at calls: the interrupt ([sql-interrupt.md](sql-interrupt.md)), the limit of steps, and a turn for other fibers of the thread after so many steps.
- **Limits of a run**: steps, memory of values, depth, time. Past one the run ends with an error that says which, and where most of it went.

A module is compiled at its definition into a tree of instructions, a Writ document of `lib/ir` as L2 to L4 are. The interpreter reads it in place. Compiled code is not in this design.

## 10. Memoria and HRPC

The idea. How it is to be built, and where that differs from this section, is in [reeve-services-design.md](reeve-services-design.md) (approved 2026-12-28).

**The language has no IO of its own (user).** What is outside is an object with an interface, and a call is a method.

*Proposed:* one mechanism for both. Logos's ADR 0064 has interfaces described by a Writ document: methods, a command with its schema for each, a result's schema, channels, references to objects (`Ref<I>`). It is built there for Logos and for clients in C++. A dynamic language needs no generated code for it: it reads the description, checks the arguments
against the command's schema, and sends the document.

- **A service** is a remote object. An administrator makes it: `CREATE SERVER mail FOREIGN DATA WRAPPER hrpc OPTIONS (interface 'acme.Mailer', address '..')`, with the keys and the rights. A module says `use service mail;`. No address and no secret is in the program, and there is no `http.post`: a service that speaks HTTP to the world stands behind HRPC.
- **A store, a snapshot, a container of Memoria** are objects of the same kind, in the process. So the language gets Memoria's own API below SQL as soon as it has such interfaces (the ADR's row I8 on the C++ side, not built).
- **What a service gives as a reference is an object** too, a value with methods: `store.snapshot(@{at: 5}).users().find(@{id: 1})`. It lives as long as the run that has it, and the service hears when it is needed no more. Built ([reeve-services-design.md](reeve-services-design.md), "SV6 in detail").
- **C++ functions** linked into msqld (`MEMORIA_SQL_FUNCTION`) are called as they are from SQL.
- **A channel is a sequence.** `for chunk in llm.answer(@{prompt: $p}) { send self.partial($chunk); }` reads a channel of the server; a sequence given as an argument feeds one of the client. The waiting is the reactor's. Built, with `s.result()` for the method's answer ([reeve-services-design.md](reeve-services-design.md), 7).
- **The other direction**: a module's `pub` functions with typed parameters are an interface too. An msqld that has `--hrpc-listen` serves them over HRPC to whom the rights allow, and the description is made from the types. Built; `reeve_interface('logistics')` shows it ([reeve-services-design.md](reeve-services-design.md), "SV5 in detail").

**Where a service may be called.** A function in a statement may hold the database's only writer, and a call of a remote service would hold it for as long as the other side likes. So a call is allowed in a `do` and in a `task`, and is an error elsewhere: "a service cannot be called in a transaction; order an action".

**A `task`** (user, 2026-12-26) is a function that runs outside a transaction, as a procedure of PostgreSQL's that commits. Each of its statements is a transaction, and `transaction { .. }` joins several. It is started by a client, `CALL lending.lend(..)`, by another task or by an action; a function cannot call it.
Without it `call` could be used in actions only, since a function always runs in the transaction of its caller. A function that a task calls has a transaction of its own. `try` in a task catches an error and does not undo what is committed; `try { transaction { .. } } catch e { .. }` does both. *(trial 2)*
Several statements of a `do` or a `task` that belong together stand in `transaction { .. }`, and there a service cannot be called either.

## 11. For models

What a model needs to write programs here: a short way from a text to its effect, and answers that have all that the next try needs.

- **Four tools over MCP** (`tools/mcp` is there): `define` a module or one function of it; `run` a piece of code; `ask` a relation, with SQL or Datalog; `explain` a plan, a run or a row.
- **`run` is rolled back unless told otherwise**, and says which rows of which tables would have changed.
- **An error has all that is needed for the next try**: the place, the values of the variables there, similar names. Several errors of one definition come at once, as the parser goes on after a `;` or a `}`.
- **The program can be asked as data**: relations of modules, functions, who calls whom, which function reads or writes which table and column, runs and their steps. "What breaks if I drop this column" is a query.

**Before anything is built** the language is tried on paper: a brief in two pages, six programs, and models that write others. Where several of them err at the same place, the language is changed. [Two trials](reeve-trial.md) are done.

### 11.1. Where it is

All of it is in the engine, as functions, a statement and relations of SQL. The MCP server is a client of a database: `msql --mcp [TARGET]`, where the target is what msql takes, a file, nothing (a database in memory) or a server's address. So a model works on a live msqld with the same four tools, a person has the same things in any client of PostgreSQL, and the rights are those of the user who is connected.

| SQL | What it does |
|---|---|
| `reeve_try(code)` | runs a piece of code, undoes what it did, gives the report (11.3), a `jsonb` |
| `DO $$ .. $$ LANGUAGE reeve` | runs a piece of code and keeps what it did |
| `reeve_report()` | the report of the session's last run, by `DO` too |
| `reeve_with(module, piece)` | the module's text with one item of it put in or changed (11.5) |
| `reeve_why(code, row)` | why a set of rules gives a row, or does not (11.8) |
| `reeve_actor_why(actor, fact)`, `reeve_actor_would(actor, facts)` | why something is so for an actor that lives, and what if ([deem-reeve-design.md](deem-reeve-design.md), 5) |
| `reeve_runs`, `reeve_steps` | the session's last runs and what they did, step by step (11.4) |
| `reeve_modules`, `reeve_functions`, `reeve_calls`, `reeve_uses` | the program (11.6) |

A model's program is given the server as any other of MCP, for instance `claude mcp add shop -- msql --mcp postgres://user@host/shop`. The server tells the model what to read first; the language in brief is in it (`explain` with `about: "reeve"`).

### 11.2. A piece of code

A piece is statements, with declarations among them if it needs some (`use`, `const`, `schema`, `fn`, `rules`). Its value is that of `return`, or of its last statement if this is an expression; the last `;` may be left out. `1 + 2`, `sql select * from orders` and `shop.take(@{..})` are pieces.

Modules of the database are known in it by their names, without `use`. A closed function stays closed: a piece is no part of a module.

A piece is one transaction, as a function is. If it calls a task or has `transaction { .. }`, it is a task, and each of its statements is a transaction of its own. That is told by its text. Under `reeve_try` nothing is committed in either case, as in a test.

### 11.3. A report

```
{ ok: true, value: .., kept: false, run: 7, steps: 41,
  changes: [ { table: "public.orders", inserted: 1, updated: 2, deleted: 0,
               rows: [ { now: {..} }, { was: {..}, now: {..} } ] } ],
  log: [ ".." ],
  error: { kind, message, data, detail, hint, where,
           frames: [ { function: "shop.take", line: 12, text: "let n = value(..)", vars: { id: 7, items: [..] } } ] } }
```

- **`changes`** is what the piece changed in the end. A row that was put in and taken out is not in it, nor is what a `try` undid. Triggers and foreign keys count, whoever changed the row. The first 50 rows of a table are shown and all are counted; past 10,000 changes the rest is counted by its kind alone, and `more: true` says so. Temporary tables are not told of.
- **`frames`** go from the place of the error out. `vars` are the variables that the place can see, a long value is cut.
- Deferred constraints are checked at the end of a `reeve_try`, as a commit would.
- What a sequence gave is not taken back, as in PostgreSQL.
- The results of `shop.test()` have `frames` in their `error` too.

How the changes are found: the session's storage tells each changed row to the incremental views' keeper already. While a piece runs, a listener stands before the keeper and passes everything on. A row written otherwise costs what it cost.

### 11.4. Steps

A run by `reeve_try` or `DO` is written down: a call with its arguments, what it returned, a variable set, a statement of SQL with its values, its rows and its time, a call of a service with its document, the answer or the error and the time, an error and whether it was caught. `reeve_steps(run, step, depth, function, line, kind, name, value, rows, us)` has them, for the last 10 runs of the session, the first 10,000 steps of each; a value is cut at 400 bytes. With the values set, the variables at any step can be told from the relation, and a question about a run is a query:

```sql
select line, value from reeve_steps where run = 7 and kind = 'set' and name = 'total';
```

The machine's loop is compiled twice, with the writing down and without, so that a call that nobody watches pays nothing.

**Replay is left for ML6.** What a replay is for, to look at any step of a run, the relation gives. Running again with the same inputs is of use where the inputs do not come again: a service's answers. It comes with services.

### 11.5. A definition

`define` takes a module's text or one item (`fn`, `task`, `rules`, `schema`, `const`, `test`, `use`, `actor`) with the module's name. The item takes the place of the one of its kind and name, with the comment that stands right before it, or goes to the end of the module. The answer has the errors, or the functions made, notes and the tests' results.

A **note** is told of what may be right and looks wrong: a table, a column or a function of SQL that is not there now, in a query or in a statement that writes. It is not an error, since the table may be made later, by the module itself. With a table's name comes the nearest one there is.

With `try: true` nothing is kept.

### 11.6. The program as relations

- `reeve_modules(name, text, functions, tests, error, library)`; `error`: the text is not right any more; `library`: the texts of Deem's library that its actors' rules use, kept with it, or null ([deem-reeve-design.md](deem-reeve-design.md), 4).
- `reeve_functions(module, name, kind, open, arguments, result, line, last_line, text)`; `kind`: fn, task, rules, test, const, schema, actor, action, on.
- `reeve_calls(module, function, line, callee_module, callee, kind, problem)`: every place that names a function, a set of rules, a constant or a schema. `callee_module` is null for a function of SQL's, `kind` is `sql` then; for a call of a service it is the service's name, `kind` is `service`. `problem`: another module has no such function any more, has closed it, or takes another number of arguments; there is no such service, or what it says of itself does not fit the call.
- `reeve_methods(service, method, field, type, required, direction)`: what the services take and give, as they have said it ([reeve-services-design.md](reeve-services-design.md), 9).
- `reeve_uses(module, function, line, does, schema, relation, column, problem)`; `does`: `read`, `write`, `make` (made, changed or dropped), `call` (a function of a user's called in SQL). The statements are bound to the catalog as it is when the relation is read, by the binder that runs them, and stopped before they read or write.

A problem is a row of its own, with `does` null: the message of a statement that does not bind. The notes of 11.5 are the problems of both relations.

What is not told, or told in part:

- A relation captured by `$q` in FROM is not known before a run. A statement with one is told of by the names in its text, without columns.
- The type of a captured value is known if it is a parameter with a type that nothing is assigned to, a field of such a document, a text or a cast. Of a statement with another value only missing names are told, since the rest may follow from the type.
- A view is told of without its columns, and what it reads is the view's own.
- A table that the module makes itself is not missing. A statement over it does not bind before a run, and is told of by the names in its text.
- `table(name)` and `sql_text(..)` are seen where their text stands in the program.

```sql
-- what breaks if this column goes
select module, function, line from reeve_uses where relation = 'orders' and "column" = 'note';
```

### 11.7. Steps of ML4

- **a.** Built. A piece, `reeve_try`, `DO`, the report with changes and frames, the steps; `msql --mcp` with `define`, `run`, `ask`, `explain` of plans and runs.
- **b.** Built. The program as relations, notes in the answer of `define`.
- **c.** Built. Why a row of rules is there, for `explain` (11.8).

### 11.8. Why a row of rules is there

`reeve_why(code, row)` answers for a relation that a set of rules derives. The code's value is that relation, `lib.routes(sql { select a, b, km from road }, 10).reach`; the row is a JSON document of some of its columns, and those left out may be anything. The answer is a text, a tree of rules and rows, with the lines of the module:

```
reach("x", "z")  by line 5: reach(a, c) :- reach(a, b), road(b, c, k), k <= $most.
  reach("x", "y")  by line 4: reach(a, b) :- road(a, b, k), k <= $most.
    road("x", "y", 3)  given
  road("y", "z", 4)  given
```

If there is no such row, the answer has the rules that come nearest to it, and for each what is missing.

The rules run once more for the question, in a circuit, whose search is that of [datalog-why-design.md](datalog-why-design.md). So a question costs a run of the rules, and the program that is not asked pays nothing. What a circuit does not take (`autoinc()`) cannot be asked about. A null in a relation given to the rules is refused, as at a run. What the code did is undone.

## 12. A larger example: a robot's head

An actor that hears, sees and has an arm. Recognition of speech, objects and the arm's control are services beside it; their results are events. The language model only proposes. The actor decides by rules. A stop for safety stands below, in the arm's controller, and does not wait for anybody.

A fuller version in Datalog alone (27 rules, with interrupted speech) was run on `deem --steps` on 2026-12-26, at about 0.1 ms an event.

```
module robot;
use service llm;  use service arm;  use service speech;
const patience = interval("1500 ms");
schema Proposal { act: text, object: text }

pub actor head {
    pub event heard(id: int, who: text, words: text);
    pub event saw(o: text, kind: text, place: text, sure: int);
    pub event lost(o: text);
    event proposed(id: int, act: text, o: text);              // the model's answer
    event arm_done(id: int);

    state at(o: text, kind: text, place: text);
    state thinks(id: int);
    state running(id: int, act: text, o: text);
    timer late(at: timestamptz, id: int);

    rules {
        .phase sense
        +at(o, k, p) :- saw(o, k, p, c), c >= 60.
        -at(o, k, p) :- saw(o, _, q, c), c >= 60, at(o, k, p), p != q.
        -at(o, k, p) :- lost(o), at(o, k, p).
        +thinks(i) :- heard(i, _, _).
        -thinks(j) :- heard(i, _, _), thinks(j), j < i.       // the newer request counts
        +late(t + $patience, i) :- heard(i, _, _), now(t).

        .phase judge
        danger(cat(o, " is near the arm")) :- at(o, "child", "table").
        refused(i, "I do not see it") :- proposed(i, _, o), !at(o, _, _).
        refused(i, "that request is no longer the last") :- proposed(i, _, _), !thinks(i).
        refused(i, w) :- proposed(i, _, _), danger(w).
        refused(i, "the arm is busy") :- proposed(i, _, _), running(_, _, _).

        .phase act
        think(i, w, t) :- heard(i, w, t).
        move(i, a, o) :- proposed(i, a, o), !refused(i, _).
        +running(i, a, o) :- proposed(i, a, o), !refused(i, _).
        -thinks(i) :- proposed(i, _, _), thinks(i).
        -running(i, a, o) :- arm_done(i), running(i, a, o).
        stop(i, w) :- +danger(w), running(i, _, _).
        -running(i, a, o) :- +danger(_), running(i, a, o).
        speak(cat("I will not: ", w)) :- refused(_, w).
        speak("one moment") :- late(_, i), thinks(i).
        speak(cat("I stop: ", w)) :- +danger(w), running(_, _, _).
    }

    do think(id: int, who: text, words: text) retry 2 {
        let seen = rows(ask self.scene());
        let a = llm.answer(@{who: $who, words: $words, scene: $seen}) as Proposal;
        send self.proposed(id, a.act, a.object);
    }
    do move(id: int, act: text, o: text) once {
        arm.perform(@{id: ${action.id}, act: $act, object: $o});
        send self.arm_done(id);
    }
    do stop(id: int, why: text) retry 5 { arm.stop(@{why: $why}); }
    do speak(words: text) once { speech.say(@{text: $words}); }

    fn scene() { return sql select o, kind, place from at; }
}
```

What it showed about the design:

- `move` has to be `once`: an arm that repeats a movement after a crash is worse than one that asks. `stop` has to be `retry`. This is why there is no default.
- `why` explains rows of the last step only. "Why did you stop a minute ago" needs a history of steps or a log of decisions.
- A stopped task is forgotten. A goal has to be a state of its own, longer than one movement.
- One number for "sure enough" is too coarse; how sure one has to be depends on what is done with the answer.

## 13. Laws and costs

- **G1. The same SQL.** Every statement of the SQL tests, parsed after `sql` in a module, in both forms, gives the tree it gives alone, but for places in the text. The same for the Datalog corpus in `rules { .. }`. A gate, run with each change of a grammar. Built as two tests, `[g1]` in `tests/unit/sql_reeve_test.cpp`. For SQL the test compares the text that is cut out, since the parser after it is the same. For Datalog it compares the numbers of declarations, rules and types. Refused on purpose, and counted apart: what 4.4 lists, `$1`, strings with a tag, `$Nil` without parentheses.
- **G2. Nothing changes outside.** A client's SQL is parsed as before: only CREATE and DROP MODULE are new in `sql.peg`.
- **G3. A place is a place.** An error in an embedded piece has the line and column of the whole text.
- **R1. A relation composed is the relation written out**: `f($q)` gives the rows of the one query with `q` put in by hand.
- **R2. A value does not become code.** No value of a variable changes how a query is parsed.
- **S1. A step is a function** of the state, the entry and the module's version. `on` and `rules` run twice give the same bytes.
- **S2. The two hosts agree**: a recorded run and its replay go the same way.
- **F1. Fibers do not show**: a program run on a thread without a reactor gives what it gives in msqld.

**Costs**, instructions a turn by `scripts/reeve-costs.py` on a release build, 2026-12-26 (measured again with the steps of 11.4 built and nobody watching: the same within the 2%):

| | Reeve | PL/pgSQL |
|---|---|---|
| a turn of a loop, `x = x + 1` | 471 | 2,010 |
| a call of a function, in a loop | 1,366 | 6,418 |
| a call from SQL, a row of a query | 4,934 | 5,187 |
| a point query, always the same | 17,061 | 18,114 |
| a point query by a parameter | 22,147 | 21,915 |
| the same through a captured query | 24,510 | |
| a document made and a field read | 1,579 | |
| `for r in` a query of 100 rows, a row | 9,205 | 17,959 |

The numbers move by 1 to 2% from run to run, Reeve's call by 8%. Most of a query's cost is the store's: its reads are alike on both sides. A module of 1,000 lines with 400 queries is defined in 108 M instructions, 17 ms, its 200 functions in the catalog included; one of the same length without SQL in 62 M. So a text is parsed once more for each relation captured (4.2) at a price that a definition can pay. A query of a new text or a new shape at each run is parsed and planned anew: 202,000 instructions for a point query by `sql_text`, 189,000 by PL/pgSQL's `EXECUTE`. Rows taken by `keep` cost 1,700 instructions a row each time a query reads them.

## 14. Steps

0. **The language on paper**: [the brief](reeve-brief.md) with six programs, [two trials](reeve-trial.md), done.
1. **ML1. The parser**, built: section 4.2, the checker of names and places. G3.
2. **ML2. Functions**, built: values, control flow, statements with captures, errors, `try`; tasks; `CREATE MODULE`; calls from SQL. Bytecode and a machine with its frames on the heap (`lib/reeve/vm*.cpp`).
3. **ML3. Relations as values**, built: rule sets with parameters, `keep`. R1, R2, G1. A module that uses a changed one is not checked again when that one changes, `reeve_calls` tells what does not fit (11.6); a query's tables are looked up when it runs.
4. **ML4. For models**, built (section 11): relations of the program, `run` that is rolled back, traces, tests, MCP.
5. **ML5. Actors**: the two hosts, `rules`, `on`, `do`. S1, S2. How they run: [reeve-actors-design.md](reeve-actors-design.md); its RA1 to RA5, actors in tests and in msqld, and new versions of a module for actors that live, are built.
6. **ML6. Services**: descriptions read, calls, channels; a module as a service. Its own document: [reeve-services-design.md](reeve-services-design.md), SV1 to SV6.

## 15. Questions

- **Q1. The name.** Answered by the user, 2026-12-26: Reeve.
- **Q2. Three grammars that call each other**, with the work in the generator? Built another way, without work in the generator (4.2).
- **Q3. Where SQL begins.** Answered by the user, 2026-12-26: all SQL begins with `sql` (4.4).
- **Q4. Strings stay different** between the languages, with messages, and `//` is a comment in all three. Yes (user, 2026-12-26).
- **Q5. A null in an `if`.** Answered by the user, 2026-12-26: false, as in PL/pgSQL.
- **Q6. Two calls of services at once in one function:** not in the first version (user, 2026-12-28). If the examples suffer, `all { a: .., b: .. }`, which waits for all its parts, can be added without giving the language fibers.
- **Q7. Is a module a namespace of its own**, beside the schemas and in one space of names with them? A module is a schema (7.1).
- **Q8. Interfaces of ADR 0064 for services and for Memoria's objects alike?** Yes (user, 2026-12-28). The C++ side of Memoria would have to serve such descriptions, and that is work of its own.
- **Q9. `call` and `reply`** (section 8). Yes (user, 2026-12-26).
- **Q10. `task`**, a function outside a transaction, for `call` and for services (section 10). Yes (user, 2026-12-26).
- **Q11. `pub event`.** Yes, and the same for everything else in a module (user, 2026-12-26; section 7).
- **Q12. A key of a state**, `state payment(ref: text key, ..)`: later? *Recommended: yes*, as its meaning for `+s` in rules is not clear.
