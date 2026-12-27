-- Who may do what, by rules: groups in groups, denials, and what a new membership would change.
-- Written by Sonnet from docs/reeve-brief.md alone (docs/reeve-trial/b-sonnet.md).

create table member (who text, of_group text);
create table grants (grp text, action text, object text);
create table denies (grp text, action text, object text);
create table contains (outer_object text, inner_object text);

create module access as $reeve$
module access;

rules model(member: relation, grants: relation, denies: relation, contains: relation) {
    // a subject is itself, and in every group above it
    is_in(who, grp) :- member(who, grp).
    is_in(x, x) :- member(x, _).
    is_in(x, x) :- member(_, x).
    is_in(x, x) :- grants(x, _, _).
    is_in(x, x) :- denies(x, _, _).
    is_in(w, g) :- is_in(w, h), member(h, g).

    // a right on `top` is a right on `obj`
    covers(top, obj) :- contains(top, obj).
    covers(o, o) :- grants(_, _, o).
    covers(o, o) :- denies(_, _, o).
    covers(o, o) :- contains(o, _).
    covers(o, o) :- contains(_, o).
    covers(a, c) :- covers(a, b), contains(b, c).

    granted(who, act, obj) :- is_in(who, g), grants(g, act, top), covers(top, obj).
    denial(who, act, obj, grp, src) :- is_in(who, grp), denies(grp, act, src), covers(src, obj).
    denied(who, act, obj) :- denial(who, act, obj, _, _).
    allowed(who, act, obj) :- granted(who, act, obj), !denied(who, act, obj).
}

fn over(members: relation) {
    return model(members,
        sql { select grp, action, object from grants },
        sql { select grp, action, object from denies },
        sql { select outer_object, inner_object from contains });
}

fn current() { return over(sql { select who, of_group from member }); }

pub fn may(who: text, action: text, object: text) {
    let allowed = current().allowed;
    return exists(sql select 1 from $allowed r
        where r.who = $who and r.act = $action and r.obj = $object);
}

pub fn why_not(who: text, action: text, object: text) {
    let m = current();
    let granted = m.granted;
    let denial = m.denial;

    let has_grant = exists(sql select 1 from $granted r
        where r.who = $who and r.act = $action and r.obj = $object);
    let denials = value(sql select string_agg(
            format('group %s is denied %s on %s', d.grp, d.act, d.src), '; ' order by d.grp, d.src)
        from $denial d
        where d.who = $who and d.act = $action and d.obj = $object);

    if denials != null {
        if has_grant { return "${who} may not ${action} ${object}: ${denials}"; }
        return "${who} may not ${action} ${object}: ${denials}; there is no grant either";
    }
    if not has_grant {
        return "${who} may not ${action} ${object}: there is no grant to any group of ${who} on it or on anything that contains it";
    }
    return "${who} may ${action} ${object}: nothing is refused";
}

// The rights that would be new, for `who` and for everything under `who`. Writes nothing.
pub fn would_add(who: text, to_group: text) {
    let before = current().allowed;
    let after = over(sql {
        select who, of_group from member
        union select $who::text, $to_group::text }).allowed;
    return rows(sql select n.who, n.act as action, n.obj as object
        from (select who, act, obj from $after
              except
              select who, act, obj from $before) n
        order by 1, 2, 3);
}

test "a denial wins, and a proposal changes nothing" {
    sql insert into member values ('t-ann', 't-dev'), ('t-dev', 't-staff');
    sql insert into grants values ('t-staff', 'read', 't-docs'), ('t-ops', 'run', 't-docs');
    sql insert into denies values ('t-dev', 'read', 't-secret');
    sql insert into contains values ('t-docs', 't-secret');

    assert(may("t-ann", "read", "t-docs"), "inherited grant");
    assert(not may("t-ann", "read", "t-secret"), "the denial wins");
    let added = would_add("t-ann", "t-ops");
    assert(len(added) == 2, "run on the docs and on what they contain");
    assert(not may("t-ann", "run", "t-docs"), "nothing changed");
}
$reeve$;

select test, ok, error->>'message' as message from access.test();
