-- Who may do what, by rules: groups in groups, denials, and what a new membership would change.
-- Written by Haiku from docs/reeve-brief.md alone (docs/reeve-trial/b-haiku.md).

create table member (who text, of_group text);
create table grants (grp text, action text, object text);
create table denies (grp text, action text, object text);
create table contains (outer_object text, inner_object text);

create module access as $reeve$
module access;

// The rules. Each argument is a relation, columns by position.
rules access(member: relation, grants: relation, denies: relation, contains: relation) {
    in_group(w, g) :- member(w, g).
    in_group(w, g) :- in_group(w, h), member(h, g).

    node(o) :- grants(_, _, o).
    node(o) :- denies(_, _, o).
    node(o) :- contains(o, _).
    node(o) :- contains(_, o).
    covers(o, o) :- node(o).
    covers(o, i) :- covers(o, m), contains(m, i).

    allow(w, a, i) :- in_group(w, g), grants(g, a, o), covers(o, i).
    denial(w, a, i, g, o) :- in_group(w, g), denies(g, a, o), covers(o, i).
    permit(w, a, i) :- allow(w, a, i), !denial(w, a, i, _, _).
}

// The relations of the rules, for a given membership table.
fn acl(members) {
    return access(
        members,
        sql { select grp, action, object from grants },
        sql { select grp, action, object from denies },
        sql { select outer_object, inner_object from contains });
}

// (b) true or false.
pub fn may(who: text, action: text, object: text) {
    let p = acl(sql { select who, of_group from member }).permit;
    return exists(sql select 1 from $p where w = $who and a = $action and i = $object);
}

// (c) the reason of a refusal, in words.
pub fn explain(who: text, action: text, object: text) {
    let r = acl(sql { select who, of_group from member });
    let p = r.permit;
    if exists(sql select 1 from $p where w = $who and a = $action and i = $object) {
        return "allowed";
    }
    let d = r.denial;
    let found = rows(sql select g, o from $d where w = $who and a = $action and i = $object limit 1);
    if len(found) > 0 {
        return "refused: group ${found[0].g} is denied ${action} on ${found[0].o}";
    }
    return "refused: no grant gives ${action} on ${object} to ${who}";
}

// (d) the rights that `who` would gain if `grp` were added to their memberships. Changes nothing.
pub fn gained(who: text, grp: text) {
    let before = acl(sql { select who, of_group from member }).permit;
    let after = acl(sql { select who, of_group from member union all select $who, $grp }).permit;
    return rows(sql select a as action, i as object from $after where w = $who
        except
        select a, i from $before where w = $who);
}
$reeve$;

insert into member values ('ann', 'staff'), ('bob', 'guests');
insert into grants values ('staff', 'read', 'house');
insert into contains values ('house', 'cellar');
insert into denies values ('guests', 'read', 'cellar');
select access.may('ann', 'read', 'cellar'), access.may('bob', 'read', 'cellar');
select access."explain"('bob', 'read', 'cellar');
select access.gained('bob', 'staff');
