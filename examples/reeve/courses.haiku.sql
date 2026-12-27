-- Which courses a student may take, what is missing, circles, by rules.
-- Written by Haiku from docs/reeve-brief.md alone (docs/reeve-trial/d-haiku.md).

create table requires (course text, needs text);
create table same_as (a text, b text);
create table passed (student int, course text);
create table wishes (student int, course text);

create module courses as $reeve$
module courses;

pub fn setup() {
    // GUESS: the tables are not created by the description, so the module creates them
    sql {
        create table if not exists requires (course text, needs text);
        create table if not exists same_as (a text, b text);
        create table if not exists passed (student int, course text);
        create table if not exists wishes (student int, course text);
    }
}

pub rules catalog(req: relation, same: relation, passed: relation, wish: relation) {
    link(a, b) :- same(a, b).
    link(a, b) :- same(b, a).
    counts(a, b) :- link(a, b).
    counts(a, c) :- counts(a, b), link(b, c).
    known(c) :- req(c, _).
    known(c) :- req(_, c).
    known(c) :- same(c, _).
    known(c) :- same(_, c).
    known(c) :- passed(_, c).
    known(c) :- wish(_, c).
    pupil(s) :- passed(s, _).
    pupil(s) :- wish(s, _).
    has(student, course) :- passed(student, course).
    has(student, course) :- passed(student, mid), counts(mid, course).
    needs(course, need) :- req(course, need).
    needs(course, need) :- needs(course, mid), req(mid, need).
    blocked(student, course) :- pupil(student), needs(course, need), !has(student, need).
    ready(student, course) :- pupil(student), known(course), !has(student, course), !blocked(student, course).
    lacks(student, course, missing) :- wish(student, course), !has(student, course), needs(course, missing), !has(student, missing).
    cycle(course) :- needs(course, course).
}

// What a student may take now: not passed yet, and all that it needs is passed or counts as passed.
pub fn may_take(student: int) {
    let r = catalog(
        sql { select course, needs from requires },
        sql { select a, b from same_as },
        sql { select student, course from passed },
        sql { select student, course from wishes }
    ).ready;
    return @[x.course for x in rows(sql select course from $r where student = $student)];
}

// For each wish that is not possible now: the needed courses missing at any depth.
pub fn gaps() {
    let lacks = catalog(
        sql { select course, needs from requires },
        sql { select a, b from same_as },
        sql { select student, course from passed },
        sql { select student, course from wishes }
    ).lacks;
    let out = @[];
    for p in sql select distinct student, course from $lacks {
        out.push(@{
            student: $p.student,
            course: $p.course,
            missing: @[m.missing for m in rows(sql select missing from $lacks where student = $p.student and course = $p.course)]
        });
    }
    return out;
}

// Courses that need themselves in a circle.
pub fn never_takable() {
    let c = catalog(
        sql { select course, needs from requires },
        sql { select a, b from same_as },
        sql { select student, course from passed },
        sql { select student, course from wishes }
    ).cycle;
    return @[x.course for x in rows(sql select distinct course from $c)];
}

// What a student could take after passing the courses in extra. Nothing is written.
pub fn could_take_after(student: int, extra: [text]) {
    let r = catalog(
        sql { select course, needs from requires },
        sql { select a, b from same_as },
        sql { select student, course from passed union all select $student, unnest($extra) },
        sql { select student, course from wishes }
    ).ready;
    return @[x.course for x in rows(sql select course from $r where student = $student)];
}

test "courses" {
    setup();
    sql {
        insert into requires values ('db', 'algo'), ('algo', 'math'), ('p', 'q'), ('q', 'p');
        insert into same_as values ('math', 'math1');
        insert into passed values (1, 'math1');
        insert into wishes values (1, 'db'), (1, 'p');
    }
    assert(may_take(1) == @["algo"]);
    assert(len(gaps()) == 2);
    assert(len(never_takable()) == 2);
    assert(could_take_after(1, @["algo"]) == @["db"]);
}
$reeve$;

select test, ok, error->>'message' as message from courses.test();
