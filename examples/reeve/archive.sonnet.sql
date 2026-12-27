-- A task: old rows go to an archive, each batch a transaction, a bad row noted and stepped over.
-- Written by Sonnet from docs/reeve-brief.md alone (docs/reeve-trial/c-sonnet.md).

create module archive as $reeve$
module archive;

pub schema Job { table: text, archive: text, days: int, batch: int?, .. }

// ids are sorted and distinct
task shift(src, dst, source: text, ids: [int]) {
    try {
        // GUESS: a writing WITH statement is allowed and its value is the rows inserted
        let n = sql with gone as (delete from $src where id = any($ids) returning *)
            insert into $dst select * from gone;
        return @{moved: $n, failed: @[]};
    } catch e {
        if len(ids) == 1 {
            sql insert into archive_errors values ($source, ${ids[0]}, $e.message, now());
            return @{moved: 0, failed: $ids};
        }
    }
    let middle = ids[len(ids) / 2];
    let low = shift(src, dst, source, @[x for x in ids if x < middle]);
    let high = shift(src, dst, source, @[x for x in ids if x >= middle]);
    return @{moved: ${low.moved + high.moved}, failed: @[..$low.failed, ..$high.failed]};
}

pub task archive_old(msg: any) {
    let j = msg as Job;
    let size = j.batch;
    if size == null { size = 1000; }
    if size < 1 or j.days < 0 { fail("bad_job", "batch or days out of range", msg); }

    let src = table(j.table);
    let dst = table(j.archive);
    sql {
        create table if not exists $dst (like $src including all);
        create table if not exists archive_errors (source text, id bigint, why text, at timestamptz);
    }

    let cutoff = now() - j.days * interval("1 day");
    let after = null;
    let moved = 0;
    let failed = @[];
    while true {
        let ids = @[r.id for r in rows(sql select id from $src
            where at < $cutoff and ($after is null or id > $after)
            order by id limit $size)];
        if len(ids) == 0 { break; }
        let done = shift(src, dst, j.table, ids);
        moved = moved + done.moved;
        for id in done.failed { failed.push(id); }
        after = ids[len(ids) - 1];
    }
    return @{moved: $moved, failed: $failed};
}

test "old rows move and a bad row is noted" {
    sql {
        create table events (id bigint primary key, at timestamptz, what text);
        create table events_old (id bigint primary key, at timestamptz,
                                 what text check (what <> 'bad'));
        insert into events values
            (1, now() - interval '40 days', 'a'),
            (2, now() - interval '40 days', 'bad'),
            (3, now() - interval '40 days', 'c'),
            (4, now(), 'd');
    }
    let r = archive_old(@{table: "events", archive: "events_old", days: 30, extra: true});
    assert(r.moved == 2 and r.failed == @[2]);
    assert(count(sql select 1 from events) == 2);
    assert(count(sql select 1 from events_old) == 2);
    assert(value(sql select id from archive_errors where source = 'events') == 2);
}
$reeve$;

select test, ok, error->>'message' as message from archive.test();
