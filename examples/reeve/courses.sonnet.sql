-- Which courses a student may take, what is missing, circles, by rules.
-- Written by Sonnet from docs/reeve-brief.md alone (docs/reeve-trial/d-sonnet.md).

create table requires (course text, needs text);
create table same_as (a text, b text);
create table passed (student int, course text);
create table wishes (student int, course text);

create module courses as $reeve$
module courses;

// (a)
rules equal(same_as: relation) {
    eq(a, b) :- same_as(a, b).
    eq(a, b) :- same_as(b, a).
    eq(a, c) :- eq(a, b), eq(b, c).
}

rules study(requires: relation, eq: relation, passed: relation, wishes: relation, students: relation) {
    known(c) :- requires(c, _).
    known(c) :- requires(_, c).
    known(c) :- eq(c, _).
    known(c) :- passed(_, c).
    known(c) :- wishes(_, c).

    have(student, course) :- passed(student, course).
    have(s, d) :- passed(s, c), eq(c, d).

    blocked(student, course) :- students(student), requires(course, n), !have(student, n).
    may(student, course) :- students(student), known(course), !have(student, course), !blocked(student, course).

    lacks(student, course, missing) :-
        wishes(student, course), students(student), !have(student, course),
        requires(course, missing), !have(student, missing).
    lacks(s, c, deeper) :- lacks(s, c, m), requires(m, deeper), !have(s, deeper).
}

fn solve(passed: relation, students: relation) {
    let eq = equal(sql { select a, b from same_as }).eq;
    return study(sql { select course, needs from requires }, eq, passed,
                 sql { select student, course from wishes }, students);
}

// (b)
pub fn may_take(student: int) {
    let may = solve(sql { select student, course from passed },
                    sql { select $student as student }).may;
    return sql select course from $may order by course;
}

// (c)
pub fn impossible() {
    let lacks = solve(sql { select student, course from passed },
                      sql { select distinct student from wishes }).lacks;
    // GUESS: an SQL array in a row comes out as a document's array
    return rows(sql select student, course, array_agg(missing order by missing) as missing
                    from $lacks group by student, course order by student, course);
}

// (d) A requirement is met by the course or by one that counts as it, so a plain
// circle in `requires` may have a way round it. First find what can ever be taken.
rules round(requires: relation, eq: relation, got: relation) {
    known(course) :- requires(course, _).
    known(c) :- requires(_, c).
    known(c) :- eq(c, _).
    have(c) :- got(c).
    have(d) :- got(c), eq(c, d).
    unmet(c) :- requires(c, n), !have(n).
    can(course) :- known(course), !unmet(course).
}

rules loops(requires: relation, eq: relation, can: relation) {
    meets(n, n) :- requires(_, n).
    meets(n, d) :- requires(_, n), eq(n, d).
    link(a, b) :- requires(a, n), meets(n, b), !can(a), !can(b).
    path(a, b) :- link(a, b).
    path(a, c) :- path(a, b), link(b, c).
    circle(course) :- path(course, course).
}

pub fn never() {
    let requires = sql select course, needs from requires;
    let eq = equal(sql { select a, b from same_as }).eq;
    let got = @[];
    while true {
        let can = round(requires, eq, sql { select unnest($got) as course }).can;
        let next = @[r.course for r in rows(can)];
        if len(next) == len(got) { break; }
        got = next;
    }
    let circle = loops(requires, eq, sql { select unnest($got) as course }).circle;
    return sql select course from $circle order by course;
}

// (e)
pub fn after(student: int, extra: [text]) {
    let passed = sql select student, course from passed
                     union select $student, unnest($extra);
    let may = solve(passed, sql { select $student as student }).may;
    return sql select course from $may order by course;
}

test "courses" {
    sql {
        insert into requires values ('algebra2', 'algebra1'), ('calculus', 'algebra2'),
                                    ('x', 'y'), ('y', 'x');
        insert into same_as values ('algebra1', 'basics');
        insert into passed values (1, 'basics');
        insert into wishes values (1, 'calculus');
    }
    assert(@[r.course for r in rows(may_take(1))] == @["algebra2"]);
    assert(impossible() == @[@{student: 1, course: "calculus", missing: @["algebra2"]}]);
    assert(@[r.course for r in rows(never())] == @["x", "y"]);
    assert(@[r.course for r in rows(after(1, @["algebra2"]))] == @["calculus"]);
    assert(count(sql select 1 from passed) == 1);
}
$reeve$;

select test, ok, error->>'message' as message from courses.test();
