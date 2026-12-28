# Programs in Reeve

Reeve is the scripting language of stored functions in Memoria's SQL. The language on two pages: [docs/reeve-brief.md](../../docs/reeve-brief.md); its design: [docs/reeve-design.md](../../docs/reeve-design.md).

Each file stands alone: it makes its tables, its module, and runs the module's tests or a few calls.

```
build/release/dsl-engine/msql -f examples/reeve/orders.sql
```

`msql` without a file name works on a database in memory, so nothing is left behind.

| Start with | What it shows |
|---|---|
| [orders.sql](orders.sql) | documents checked by schemas, `match`, errors that undo |
| [imports.sql](imports.sql) | `try`: a bad line does not stop the others |
| [roads.sql](roads.sql) | a query as an argument, a set of rules over it |
| [parts.opus.sql](parts.opus.sql) | rules for "contains, to any depth", a table by its name |
| [archive.opus.sql](archive.opus.sql) | a `task`: each batch is a transaction of its own |
| [shop.sql](shop.sql) | an actor: events, a timer, rules, an action, and a test that passes four days |
| [assistant.sql](assistant.sql) | a service's stream read in an action, a stop, and a test whose stub breaks off |

Files with a model's name (`parts.haiku.sql`) were written by that model from the brief alone, before the language had a compiler: [the two trials](../../docs/reeve-trial.md). They are as they were written, so one task can be compared in several hands. Programs that the compiler refuses are not here.

Actors live in msqld, in a database that is a file, and in a module's tests. `shop`, `payouts`, `rooms` and `assistant` have such tests, where `stub` takes the place of a service and `pass` moves the clock. `library`, `machine` and `robot` have none and are checked when they are defined. In msqld an action calls the service that the administrator has set up by `CREATE SERVER` ([reeve-services-design.md](../../docs/reeve-services-design.md)); until then it fails.

```
build/release/dsl-engine/msqld --data DIR &
psql -h 127.0.0.1 -p 5433 -U postgres -f examples/reeve/shop.sql
```
