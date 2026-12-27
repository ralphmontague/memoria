-- Who may do what, by rules: groups in groups, denials, and what a new membership would change.
-- Written by Opus from docs/reeve-brief.md alone (docs/reeve-trial/b-opus.md).

create table member (who text, of_group text);
create table grants (grp text, action text, object text);
create table denies (grp text, action text, object text);
create table contains (outer_object text, inner_object text);

create module access as $reeve$
module access;

// (a) `nests` is the table `contains`: the first object has the second in it.
pub rules rights(member: relation, grants: relation, denies: relation, nests: relation) {
    // Whose member somebody is, at any depth.
    belongs(who, grp) :- member(who, grp).
    belongs(who, grp) :- belongs(who, g), member(g, grp).

    // What an object covers: all that is in it, at any depth, and itself.
    covers(whole, part) :- nests(whole, part).
    covers(whole, part) :- covers(whole, o), nests(o, part).
    covers(o, o) :- grants(_, _, o).
    covers(o, o) :- denies(_, _, o).

    granted(who, action, object) :- belongs(who, g), grants(g, action, o), covers(o, object).

    // `grp` and `source` say whose denial it is, and on which object it was put.
    denied(who, action, object, grp, source) :-
        belongs(who, grp), denies(grp, action, source), covers(source, object).

    allowed(who, action, object) :- granted(who, action, object), !denied(who, action, object, _, _).
}

// The rights that follow from these memberships and from the other tables as they are.
fn rights_of(members: relation) {
    return rights(members,   // GUESS: the result of a rules call can be returned and its relations taken later
        sql { select grp, action, object from grants },
        sql { select grp, action, object from denies },
        sql { select outer_object, inner_object from contains });
}

// (b)
pub fn may(who: text, action: text, object: text) {
    let allowed = rights_of(sql select who, of_group from member).allowed;
    return exists(sql select 1 from $allowed r
        where r.who = $who and r.action = $action and r.object = $object);
}

// (c) Why `who` may not do it, in words; null when it is allowed.
pub fn why_not(who: text, action: text, object: text) {
    let r = rights_of(sql select who, of_group from member);
    let granted = r.granted;
    let denied = r.denied;

    let has_grant = exists(sql select 1 from $granted g
        where g.who = $who and g.action = $action and g.object = $object);
    let denials = value(sql select
            string_agg('the denial of group ' || d.grp || ' on ' || d.source, ', ' order by d.grp, d.source)
        from $denied d
        where d.who = $who and d.action = $action and d.object = $object);

    if has_grant and denials == null { return null; }
    let refusal = "${who} may not ${action} ${object}: ";
    if denials == null { return refusal || "there is no grant"; }
    if has_grant { return refusal || denials; }
    return refusal || denials || "; there is no grant either";
}

// (d) The rights that there would be if `who` were a member of `of_group` too, and that there are not now:
// @[@{who, action, object}, ..]. `who` may be a group: then the rights of its members are here as well.
pub fn gained(who: text, of_group: text) {
    let before = rights_of(sql select who, of_group from member).allowed;
    let after = rights_of(sql
        select who, of_group from member
        union
        select $who::text, $of_group::text).allowed;
    return rows(sql
        select who, action, object from $after
        except
        select who, action, object from $before
        order by who, action, object);
}

test "grants go down, a denial wins, a proposal changes nothing" {
    sql {
        insert into member values ('t_ann', 't_editors'), ('t_editors', 't_staff');
        insert into grants values ('t_staff', 'read', 't_library');
        insert into denies values ('t_interns', 'read', 't_cellar');
        insert into contains values ('t_library', 't_cellar'), ('t_cellar', 't_box');
    }
    assert(may("t_ann", "read", "t_box"), "a group in a group, an object in an object");
    assert(not may("t_ann", "write", "t_box"), "another action");
    assert(why_not("t_ann", "read", "t_box") == null, "nothing to explain");
    assert(why_not("t_bob", "read", "t_box") == "t_bob may not read t_box: there is no grant");

    let new = gained("t_bob", "t_editors");
    assert(len(new) == 3, "the library, the cellar and the box");
    assert(new[0].who == "t_bob" and new[0].object == "t_box");
    assert(not may("t_bob", "read", "t_box"), "nothing was changed");
    assert(len(gained("t_ann", "t_interns")) == 0, "a group with denials only gives nothing");

    sql insert into member values ('t_ann', 't_interns');
    assert(may("t_ann", "read", "t_library"), "a denial goes down, not up");
    assert(not may("t_ann", "read", "t_box"), "the denial wins");
    assert(why_not("t_ann", "read", "t_box")
        == "t_ann may not read t_box: the denial of group t_interns on t_cellar");
}
$reeve$;

select test, ok, error->>'message' as message from access.test();
