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

Files with a model's name (`parts.haiku.sql`) were written by that model from the brief alone, before the language had a compiler: [the two trials](../../docs/reeve-trial.md). They are as they were written, so one task can be compared in several hands. Programs that the compiler refuses are not here.

Actors and services are not built yet. The programs that need them (`library`, `machine`, `rooms`, `payouts`, `shop`, `robot`, `assistant`) are checked when they are defined, and say so when they run.
