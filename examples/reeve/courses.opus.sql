-- Which courses a student may take, what is missing, circles, by rules.
-- Written by Opus from docs/reeve-brief.md alone (docs/reeve-trial/d-opus.md).

create table requires (course text, needs text);
create table same_as (a text, b text);
create table passed (student int, course text);
create table wishes (student int, course text);

create module courses as $reeve$
module courses;

// `student` has one column: the students that are asked about.
pub rules plan(requires: relation, same_as: relation, passed: relation, wishes: relation, student: relation) {
    course(c) :- requires(c, _).
    course(c) :- requires(_, c).
    course(c) :- same_as(c, _).
    course(c) :- same_as(_, c).
    course(c) :- passed(_, c).
    course(c) :- wishes(_, c).

    twin(a, b) :- same_as(a, b).
    twin(a, b) :- same_as(b, a).

    // passed, itself or by a course that counts as it
    has(s, c) :- student(s), passed(s, c).
    has(s, c) :- has(s, b), twin(b, c).

    // c needs n directly, and s does not have it
    lacks(s, c, n) :- student(s), requires(c, n), !has(s, n).

    may(s, c) :- student(s), course(c), !has(s, c), !lacks(s, c, _).

    missing(s, w, n) :- wishes(s, w), !has(s, w), lacks(s, w, n).
    missing(s, w, m) :- missing(s, w, n), lacks(s, n, m).
}

// `lacks(course, needs)`: only the needs that nothing can satisfy.
rules circles(lacks: relation, same_as: relation) {
    needs(c, n) :- lacks(c, n).
    needs(c, n) :- needs(c, m), same_as(m, n).
    needs(c, n) :- needs(c, m), same_as(n, m).
    needs(c, n) :- needs(c, m), lacks(m, n).
    circle(c) :- needs(c, c).
}

fn plan_for(passed: relation, student: relation) {
    // GUESS: what a call of rules gives can be returned, and its relations taken from it later
    return plan(table("requires"), table("same_as"), passed, table("wishes"), student);
}

fn takeable(passed: relation, student: int) {
    let may = plan_for(passed, sql { select $student as s }).may;
    return sql select c as course from $may order by c;
}

// (b) A relation (course).
pub fn may_take(student: int) {
    return takeable(table("passed"), student);
}

// (c) A wish that is passed already is not in the answer: nothing is missing for it.
pub fn blocked_wishes() {
    let gaps = plan_for(table("passed"), sql { select distinct student from wishes }).missing;
    return rows(sql select s as student, w as course, array_agg(n order by n) as missing
        from $gaps group by s, w order by s, w);
}

// `passed` of an imaginary student 0
fn only(got: [text]) {
    return sql select 0 as student, c as course from unnest($got) as g(c);
}

// (d) A relation (course).
// A circle does no harm when one of its courses has a twin that can be taken. So an imaginary
// student first passes all that can be passed; circles are looked for in what is left.
pub fn circular() {
    let got = @[];
    while true {
        let more = rows(takeable(only(got), 0));
        if len(more) == 0 { break; }
        for m in more { got.push(m.course); }
    }
    let lacks = plan_for(only(got), sql { select 0 as s }).lacks;
    let circle = circles(sql { select c, n from $lacks }, table("same_as")).circle;
    return sql select c as course from $circle order by c;
}

// (e) A relation (course). Writes nothing: the new courses are added in the query.
pub fn could_take(student: int, extra: [text]) {
    let after = sql select student, course from passed
        union select $student, c from unnest($extra) as x(c);
    return takeable(after, student);
}

test "courses" {
    sql {
        delete from requires;
        delete from same_as;
        delete from passed;
        delete from wishes;
        insert into requires values
            ('algebra2', 'algebra1'), ('analysis', 'algebra2'),
            ('chicken', 'egg'), ('egg', 'chicken'),
            ('knot1', 'knot2'), ('knot2', 'knot1');
        insert into same_as values
            ('algebra1', 'maths1'), ('basics', 'maths1'), ('knot2', 'way_out');
        insert into passed values (1, 'basics');
        insert into wishes values
            (1, 'algebra2'), (1, 'analysis'), (1, 'egg'), (1, 'maths1'), (2, 'analysis');
    }

    // basics counts as algebra1 through maths1
    assert(@[r.course for r in rows(may_take(1))] == @["algebra2", "way_out"]);

    assert(blocked_wishes() == @[
        @{student: 1, course: "analysis", missing: @["algebra2"]},
        @{student: 1, course: "egg", missing: @["chicken", "egg"]},
        @{student: 2, course: "analysis", missing: @["algebra1", "algebra2"]}
    ]);

    // knot1 and knot2 need each other, but way_out counts as knot2
    assert(@[r.course for r in rows(circular())] == @["chicken", "egg"]);

    assert(@[r.course for r in rows(could_take(1, @["algebra2"]))] == @["analysis", "way_out"]);
    assert(count(sql select 1 from passed) == 1);
}
$reeve$;

select test, ok, error->>'message' as message from courses.test();
