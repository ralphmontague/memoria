-- A task: old rows go to an archive, each batch a transaction, a bad row noted and stepped over.
-- Written by Opus from docs/reeve-brief.md alone (docs/reeve-trial/c-opus.md).

create module archives as $reeve$
module archives;

pub schema Job { source: text, archive: text, days: int, batch: int?, .. }

// Moves the rows of `source` older than `days` days into `archive`.
// Gives @{moved, stuck}: how many went, and the ids of those that could not.
pub task archive(request: any) {
    let job = request as Job;
    let size = job.batch;
    if size == null { size = 1000; }
    if size < 1 { fail("bad_request", "batch must be 1 or more", @{batch: $size}); }
    if job.days < 0 { fail("bad_request", "days must not be negative", @{days: $job.days}); }
    if job.source == job.archive { fail("bad_request", "a table cannot be its own archive", @{source: $job.source}); }

    let source = table(job.source);
    let target = table(job.archive);
    // GUESS: a table value may stand after LIKE.
    sql create table if not exists $target (like $source);
    sql create table if not exists archive_errors (source text, id bigint, why text, at timestamptz);

    let cutoff = now() - job.days * interval("1 day");
    let moved = 0;
    let stuck = @[];
    // Batches go by id, so a row that stayed behind is not met again. Null: nothing to move.
    let last = value(sql select min(id) - 1 from $source where at < $cutoff);
    while last != null {
        let found = rows(sql select id from $source
                             where at < $cutoff and id > $last order by id limit $size);
        if len(found) == 0 { break; }
        let ids = @[r.id for r in found];
        let part = move(job.source, source, target, cutoff, ids);
        moved = moved + part.moved;
        stuck = @[..$stuck, ..$part.stuck];
        last = ids[len(ids) - 1];
    }
    return @{moved: $moved, stuck: $stuck};
}

// A task, because each half has to be committed by itself.
task move(name: text, source, target, cutoff: timestamptz, ids) {
    let why = "";
    try {
        // One statement, so one transaction: a row is in one of the two tables at any time.
        // GUESS: the value of a WITH that ends in INSERT is the number of rows inserted.
        let n = sql with gone as (
                delete from $source where id = any($ids) and at < $cutoff returning *)
            insert into $target select * from gone;
        return @{moved: $n, stuck: @[]};
    } catch e {
        why = e.message;
    }

    if len(ids) == 1 {
        sql insert into archive_errors values ($name, ${ids[0]}, $why, now());
        return @{moved: 0, stuck: $ids};
    }

    let half = len(ids) / 2;
    // GUESS: a comprehension takes a range, as `for` does.
    let a = move(name, source, target, cutoff, @[ids[i] for i in 0..half]);
    let b = move(name, source, target, cutoff, @[ids[i] for i in half..len(ids)]);
    return @{moved: ${a.moved + b.moved}, stuck: @[..$a.stuck, ..$b.stuck]};
}

test "old rows go, a row that cannot is noted and stepped over" {
    sql {
        create table trial_events (id bigint primary key, at timestamptz, what text);
        create table trial_events_old (id bigint check (id <> 3), at timestamptz, what text);
        insert into trial_events
            select i, now() - interval '40 days', 'old' from generate_series(1, 6) i;
        insert into trial_events values (7, now(), 'new');
    }
    let request = @{source: "trial_events", archive: "trial_events_old", days: 30, batch: 4, asked_by: "Ann"};

    assert(archive(request) == @{moved: 5, stuck: @[3]});
    assert(count(sql select 1 from trial_events_old) == 5);
    assert(count(sql select 1 from trial_events where id in (3, 7)) == 2);
    assert(count(sql select 1 from trial_events) == 2);
    assert(count(sql select 1 from archive_errors where source = 'trial_events' and id = 3) == 1);

    // A second run moves nothing twice.
    assert(archive(request).moved == 0);
    assert(count(sql select 1 from trial_events_old) == 5);
}
$reeve$;

select test, ok, error->>'message' as message from archives.test();
