// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <memoria/replication/core.hpp>

#include <algorithm>
#include <utility>

namespace memoria::replication {

namespace {

bool among(const std::vector<ServerID>& ids, ServerID id) noexcept {
    return std::ranges::find(ids, id) != ids.end();
}

void add(std::vector<ServerID>& ids, ServerID id) {
    ids.insert(std::ranges::lower_bound(ids, id), id);
}

}

bool Members::votes(ServerID id) const noexcept { return among(voters, id); }
bool Members::has(ServerID id) const noexcept { return votes(id) || among(learners, id); }

Core::Core(Opening o, Params params):
    id_(o.id), params_(std::move(params)), kept_(std::move(o.kept)),
    said_term_(kept_.term), said_vote_(kept_.vote), said_members_(kept_.members.back()),
    base_(o.begin - 1), base_term_(o.begin_term), last_(o.end - 1), durable_(last_),
    confirmed_(o.applied), applied_(o.applied), opening_(o.number), random_(o.seed),
    now_(o.now), heard_(o.now)
{
    if (!params_.fit) {
        params_.fit = [](uint64_t from, uint64_t to) { return std::min(to, from + 1024); };
    }
    if (o.lost && kept_.whole) {
        kept_.whole = false;
        changed_ = true;
    }
    // Of a log that lost its end, or its beginning without a word here.
    cut(o.end);
    dropped(o.begin);
    new_timeout();
    if (members().voters == std::vector{id_}) {
        ask();                      // there is nobody to wait for
    }
    remember();
}

// The log ------------------------------------------------------------------

uint64_t Core::term_of(uint64_t index) const noexcept
{
    if (index == base_) {
        return base_term_;
    }
    auto it = std::ranges::upper_bound(kept_.terms, index, {}, &TermStart::index);
    return std::prev(it)->term;
}

// The first entry of the same term, of those in the log.
uint64_t Core::run_first(uint64_t index) const noexcept
{
    auto it = std::ranges::upper_bound(kept_.terms, index, {}, &TermStart::index);
    return std::max(std::prev(it)->index, base_ + 1);
}

// The last entry here that may be in a log whose entry `index` is of `term`.
// base_ - 1: it is before the log's beginning (then base_ > 0).
uint64_t Core::agree(uint64_t index, uint64_t term) const noexcept
{
    uint64_t i = std::min(index, last_);
    while (i > base_ && term_of(i) > term) {
        i = run_first(i) - 1;
    }
    if (i < base_ || (i == base_ && base_term_ > term)) {
        return base_ - 1;
    }
    return i;
}

void Core::add_terms(const std::vector<TermStart>& terms)
{
    for (const TermStart& t: terms) {
        if (kept_.terms.empty() || kept_.terms.back().term != t.term) {
            kept_.terms.push_back(t);
            changed_ = true;
        }
    }
}

void Core::cut(uint64_t from)
{
    while (!kept_.terms.empty() && kept_.terms.back().index >= from) {
        kept_.terms.pop_back();
        changed_ = true;
    }
    if (kept_.whole) {
        add_members(from, NEVER, {});
    }
    last_ = from - 1;
    durable_ = std::min(durable_, last_);
}

// The changes of the members in the entries from .. end. A server that is not
// whole keeps those after them, although it lost their entries: with older
// members it could take itself for the only voter.
void Core::add_members(uint64_t from, uint64_t end, const std::vector<MembersAt>& changes)
{
    auto& all = kept_.members;
    const auto first = std::ranges::find_if(all, [&](const MembersAt& c) { return c.index && c.index >= from; });
    const auto last = std::find_if(first, all.end(), [&](const MembersAt& c) { return c.index > end; });
    auto at = all.end();
    if (first != last) {
        at = all.erase(first, last);
        changed_ = true;
    }
    else {
        at = first;
    }
    for (const MembersAt& c: changes) {
        if (c.index >= from) {
            at = std::next(all.insert(at, c));
            changed_ = true;
        }
    }
}

// Not a reason for a write: what is before the log's beginning does no harm.
void Core::dropped(uint64_t begin)
{
    const uint64_t base = begin - 1;
    if (base > base_) {
        base_term_ = term_of(base);
        base_ = base;
    }
    auto& terms = kept_.terms;
    while (!terms.empty() && (terms.size() > 1 ? terms[1].index <= begin : last_ < begin)) {
        terms.erase(terms.begin());
    }
    auto& members = kept_.members;
    while (members.size() > 1 && members[1].index <= base) {
        members.erase(members.begin());
    }
}

// Writes and messages ------------------------------------------------------

uint64_t Core::issue(Write w)
{
    w.number = ++issued_;
    if (changed_) {
        w.kept = kept_;
        w.promise = kept_.term != said_term_ || kept_.vote != said_vote_ || kept_.members.back() != said_members_;
        said_term_ = kept_.term;
        said_vote_ = kept_.vote;
        said_members_ = kept_.members.back();
        changed_ = false;
    }
    pending_.push_back({w.number, last_, w.cut_from ? w.cut_from - 1 : NEVER});
    out_.writes.push_back(std::move(w));
    return issued_;
}

void Core::remember()
{
    if (changed_) {
        issue(Write{});
    }
}

// What it says is on the disk when it leaves (RC4).
void Core::send(Message m)
{
    remember();
    if (issued_ == written_) {
        out_.messages.push_back(std::move(m));
    }
    else {
        held_.push_back({issued_, std::move(m)});
    }
}

Message Core::message(Message::Kind kind, ServerID to) const
{
    Message m;
    m.kind = kind;
    m.from = id_;
    m.to = to;
    m.term = kept_.term;
    return m;
}

void Core::written(uint64_t number)
{
    if (number <= written_) {
        return;
    }
    written_ = number;
    uint64_t last = durable_;
    while (!pending_.empty() && pending_.front().number <= number) {
        last = pending_.front().last;
        pending_.pop_front();
    }
    // A later write takes a part of it away.
    for (const Pending& p: pending_) {
        last = std::min(last, p.cut_to);
    }
    durable_ = std::max(durable_, last);
    while (!held_.empty() && held_.front().after <= number) {
        out_.messages.push_back(std::move(held_.front().message));
        held_.pop_front();
    }
    if (role_ == Role::CANDIDATE && written_ >= vote_write_) {
        yes_[id_] = kept_.whole;
        if (elected()) {
            lead();
        }
    }
    if (role_ == Role::LEADER) {
        find_confirmed();
    }
}

Output Core::take()
{
    remember();
    const uint64_t to = std::min(confirmed_, durable_);
    if (to > applied_) {
        applied_ = to;
    }
    out_.apply = applied_;
    return std::exchange(out_, Output{});
}

// Elections ----------------------------------------------------------------

bool Core::enough(const std::set<ServerID>& ids) const noexcept
{
    const Members& now = members();
    return size_t(std::ranges::count_if(now.voters, [&](ServerID id) { return ids.contains(id); })) >= now.majority();
}

// By the members that may count: the last ones that are surely confirmed, and
// those of the changes after them.
std::set<ServerID> Core::all_voters() const
{
    std::set<ServerID> all;
    for (auto c = kept_.members.rbegin(); c != kept_.members.rend(); ++c) {
        all.insert(c->members.voters.begin(), c->members.voters.end());
        if (c->index <= confirmed_) break;
    }
    return all;
}

// By a majority of those who have all that they confirmed, or by all voters.
bool Core::elected() const noexcept
{
    std::set<ServerID> whole;
    for (auto [id, is]: yes_) {
        if (is) whole.insert(id);
    }
    return enough(whole) || std::ranges::all_of(all_voters(), [&](ServerID id) { return yes_.contains(id); });
}

// Also one that a change not yet confirmed removes: its log may be the only one
// that can win, and the others then need it.
bool Core::may_lead() const noexcept
{
    return all_voters().contains(id_);
}

void Core::yield() noexcept
{
    yields_ = true;
    if (role_ == Role::LEADER) {
        follow(kept_.term, 0);
    }
    new_timeout();
}

void Core::new_timeout()
{
    elapsed_ = 0;
    timeout_ = params_.election_ticks * (yields_ ? 4 : 1) + uint32_t(random_() % params_.election_ticks);
}

void Core::follow(uint64_t term, ServerID leader)
{
    if (term > kept_.term) {
        kept_.term = term;
        kept_.vote = 0;
        changed_ = true;
        whole_at_ = NEVER;
        seen_ = 0;
    }
    if (role_ != Role::FOLLOWER) {
        role_ = Role::FOLLOWER;
        peers_.clear();
        reads_.clear();
        beats_.clear();
        proved_ = 0;
        yes_.clear();
        hands_to_ = 0;
        out_.states.clear();
        new_timeout();
    }
    leader_ = leader;
}

void Core::tick()
{
    elapsed_++;
    if (role_ == Role::LEADER)
    {
        if (elapsed_ >= params_.election_ticks)
        {
            elapsed_ = 0;
            std::set<ServerID> active{id_};
            std::erase_if(peers_, [&](auto& x) {
                if (std::exchange(x.second.active, false)) {
                    active.insert(x.first);
                    return false;
                }
                return removed(x.first);        // it is not there, and will not hear of it
            });
            if (!enough(active)) {
                follow(kept_.term, 0);
                return;
            }
        }
        if (hands_to_ && ++hands_for_ >= params_.election_ticks) {
            hands_to_ = 0;
        }
        if (++beat_ >= params_.heartbeat_ticks) {
            heartbeat();
        }
        return;
    }
    // Its own vote waits as long as the others' do: of the ticks the first one may have come at once.
    if (elapsed_ >= timeout_ && !is_led())
    {
        leader_ = 0;
        if (may_lead()) {
            ask();
        }
    }
}

// By a server that may count on it (leads_until()).
bool Core::is_led() const noexcept
{
    return now_ - heard_ < params_.patience;
}

// Could this server win?
void Core::ask()
{
    role_ = Role::PRE_CANDIDATE;
    leader_ = 0;
    yes_ = {{id_, kept_.whole}};
    new_timeout();
    if (elected()) {
        campaign();
        return;
    }
    for (ServerID to: all_voters()) {
        if (to != id_) {
            Message m = message(Message::Kind::PRE_VOTE, to);
            m.term++;
            m.index = last_;
            m.index_term = term_of(last_);
            send(std::move(m));
        }
    }
}

// `told`: by the leader, that has no lease then.
void Core::campaign(bool told)
{
    role_ = Role::CANDIDATE;
    leader_ = 0;            // of the term before, if that one said to lead
    yes_.clear();           // its own vote counts when it is on the disk
    seen_ = 0;
    kept_.term++;
    kept_.vote = id_;
    changed_ = true;
    new_timeout();
    vote_write_ = issue(Write{});
    for (ServerID to: all_voters()) {
        if (to != id_) {
            Message m = message(Message::Kind::VOTE, to);
            m.yes = told;
            m.index = last_;
            m.index_term = term_of(last_);
            send(std::move(m));
        }
    }
}

void Core::lead()
{
    role_ = Role::LEADER;
    leader_ = id_;
    elapsed_ = beat_ = 0;
    round_ = 0;
    reads_.clear();
    beats_.clear();
    proved_ = 0;
    peers_.clear();
    own_first_ = last_ + 1;
    if (!kept_.whole) {
        // All voters have agreed that nothing better is left.
        kept_.whole = true;
        changed_ = true;
        add_members(last_ + 1, NEVER, {});
    }
    set_peers();
    beats_.push_back({++round_, now_});             // its first entry goes with it, so there is a proof when that is confirmed
    add_own(Write::Own::BEGIN, 1, {});
    find_reads();
}

bool Core::has_all_of(const Message& m) const noexcept
{
    const uint64_t term = term_of(last_);
    return m.index_term != term ? m.index_term > term : m.index >= last_;
}

// PRE_VOTE, VOTE. Its term is not less than this server's.
void Core::on_vote(const Message& m)
{
    const bool pre = m.kind == Message::Kind::PRE_VOTE;
    bool yes = has_all_of(m);
    if (pre) {
        const bool led = role_ == Role::LEADER || (leader_ && elapsed_ < params_.election_ticks);
        yes = yes && !led && (m.term > kept_.term || !kept_.vote || kept_.vote == m.from);
    }
    else {
        yes = yes && (!kept_.vote || kept_.vote == m.from);
        if (yes && !kept_.vote) {
            kept_.vote = m.from;
            changed_ = true;
            new_timeout();
        }
    }
    vote_answer(m, yes);
}

void Core::vote_answer(const Message& to, bool yes)
{
    Message m = message(to.kind == Message::Kind::VOTE ? Message::Kind::VOTE_ANSWER : Message::Kind::PRE_VOTE_ANSWER, to.from);
    if (yes) {
        m.term = to.term;
    }
    m.yes = yes;
    m.whole = kept_.whole;
    m.index = confirmed_;
    m.index_term = term_of(confirmed_);
    send(std::move(m));
}

void Core::on_vote_answer(const Message& m)
{
    // A change of the members may be confirmed by this, and a server that is
    // out needs no longer be asked.
    if (m.index > confirmed_ && m.index <= last_ && term_of(m.index) == m.index_term) {
        confirm(m.index);
    }
    if (role_ == (m.kind == Message::Kind::VOTE_ANSWER ? Role::CANDIDATE : Role::PRE_CANDIDATE))
    {
        if (m.yes && m.term == kept_.term + (role_ == Role::PRE_CANDIDATE)) {
            yes_[m.from] = m.whole;
        }
        if (elected()) {
            role_ == Role::CANDIDATE ? lead() : campaign();
        }
    }
}

// Messages -----------------------------------------------------------------

Expected<void> Core::step(const Message& m)
{
    using Kind = Message::Kind;
    if (m.to != id_ || m.from == id_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "server {}: a message from {} to {}", id_, m.from, m.to);
    }
    const bool of_leader = m.kind == Kind::ENTRIES || m.kind == Kind::STATE;

    if (m.term < kept_.term)
    {
        // It has to learn of the term.
        if (of_leader) {
            answer(m, false, m.index, base_, base_term_);
        }
        else if (m.kind == Kind::PRE_VOTE || m.kind == Kind::VOTE) {
            vote_answer(m, false);
        }
        // What is confirmed stays so. A server that is out hears of no later term, and only it may know that its vote is not needed.
        else if (m.kind == Kind::PRE_VOTE_ANSWER || m.kind == Kind::VOTE_ANSWER) {
            on_vote_answer(m);
        }
        return {};
    }
    // Its term is not taken either: a leader that is heard would have to go for it.
    if ((m.kind == Kind::VOTE || m.kind == Kind::PRE_VOTE) && !m.yes && is_led()) {
        vote_answer(m, false);
        return {};
    }
    if (m.term > kept_.term && m.kind != Kind::PRE_VOTE && !(m.kind == Kind::PRE_VOTE_ANSWER && m.yes)) {
        follow(m.term, of_leader ? m.from : 0);
    }
    if (of_leader)
    {
        if (role_ == Role::LEADER || (leader_ && leader_ != m.from)) {
            return make_error(ErrorCode::CORRUPT_DATA, "server {}: {} and {} both lead in term {}",
                              id_, leader_, m.from, kept_.term);
        }
        follow(m.term, m.from);
        elapsed_ = 0;
        heard_ = now_;
        seen_ = std::max(seen_, m.round);
        // One that says less is an old one, or of a leader that does not know yet.
        if (m.kind == Kind::ENTRIES && m.confirmed >= said_.entry) said_ = {m.confirmed, now_};
    }

    switch (m.kind)
    {
        case Kind::PRE_VOTE:
        case Kind::VOTE:
            on_vote(m);
            break;
        case Kind::PRE_VOTE_ANSWER:
        case Kind::VOTE_ANSWER:
            on_vote_answer(m);
            break;
        case Kind::ENTRIES:
            return on_entries(m);
        case Kind::STATE:
            return on_state(m);
        case Kind::LEAD_NOW:
            on_lead_now(m);
            break;
        case Kind::ENTRIES_ANSWER:
            if (role_ == Role::LEADER) {
                return on_answer(m);
            }
            break;
    }
    return {};
}

void Core::answer(const Message& to, bool yes, uint64_t index, uint64_t hint, uint64_t hint_term)
{
    Message m = message(Message::Kind::ENTRIES_ANSWER, to.from);
    m.yes = yes;
    m.index = index;
    m.last = hint;
    m.index_term = hint_term;
    // Rounds are counted in each term anew. This goes with the term of now, to a server that may lead in it once more.
    m.round = to.term == kept_.term ? to.round : 0;
    m.opening = opening_;
    m.whole = kept_.whole && !yields_;
    send(std::move(m));
}

Expected<void> Core::on_entries(const Message& m)
{
    const uint64_t end = m.index + m.count;             // the last one
    bool good = m.count ? !m.terms.empty() && m.terms[0].index == m.index + 1 && m.terms[0].term >= m.index_term
                        : m.terms.empty();
    for (size_t i = 0; i < m.terms.size(); i++) {
        good = good && m.terms[i].index <= end && m.terms[i].term <= m.term &&
               (i == 0 || (m.terms[i].index > m.terms[i - 1].index && m.terms[i].term > m.terms[i - 1].term));
    }
    if (!good || m.last < end) {
        return make_error(ErrorCode::CORRUPT_DATA, "server {}: a message with the entries {} to {} from {} is not sound",
                          id_, m.index + 1, end, m.from);
    }
    if (!kept_.whole && m.opening == opening_) {
        whole_at_ = std::min(whole_at_, m.last);
        // Members of a lost entry that the leader does not have either: they
        // were never confirmed. Those that are confirmed here stay: the message
        // may be older than a state that came meanwhile.
        add_members(std::max(m.last, confirmed_) + 1, NEVER, {});
    }

    if (end <= confirmed_ && m.index < confirmed_) {
        // An old one. What is confirmed is the leader's, too.
        answer(m, true, confirmed_);
        return {};
    }
    // Entries up to confirmed_ need no look.
    if (m.index >= confirmed_ && (m.index > last_ || term_of(m.index) != m.index_term)) {
        // What is confirmed agrees with every leader.
        const uint64_t hint = std::max(agree(m.index, m.index_term), confirmed_);
        answer(m, false, m.index, hint, term_of(hint));
        return {};
    }

    // The first entry that is not here, or is another one here.
    uint64_t from = end + 1;
    for (size_t i = 0; i < m.terms.size() && from > end; i++)
    {
        const uint64_t run_end = i + 1 < m.terms.size() ? m.terms[i + 1].index - 1 : end;
        uint64_t at = std::max(m.terms[i].index, base_ + 1);
        while (at <= run_end)
        {
            if (at > last_ || term_of(at) != m.terms[i].term) {
                from = at;
                break;
            }
            auto next = std::ranges::upper_bound(kept_.terms, at, {}, &TermStart::index);
            at = next == kept_.terms.end() ? last_ + 1 : next->index;
        }
    }
    if (from <= confirmed_) {
        return make_error(ErrorCode::CORRUPT_DATA, "server {}: {} has another entry {}, and here it is confirmed",
                          id_, m.from, from);
    }

    Write w;
    if (from <= end)
    {
        if (from <= last_) {
            w.cut_from = from;
            cut(from);
        }
        w.first = from;
        w.count = end - from + 1;
        w.skip = from - m.index - 1;
        for (const TermStart& t: m.terms) {
            if (!w.terms.empty() && t.index <= from) w.terms.clear();
            w.terms.push_back({std::max(t.index, from), t.term});
        }
        w.data = m.data;
        add_terms(w.terms);
        add_members(from, end, m.members);
        last_ = end;
    }
    if (!kept_.whole && end >= whole_at_) {
        kept_.whole = true;
        changed_ = true;
        add_members(last_ + 1, NEVER, {});
    }
    if (w.count) {
        issue(std::move(w));
    }
    confirm(std::min(m.confirmed, end));
    answer(m, true, end);
    return {};
}

Expected<void> Core::on_state(const Message& m)
{
    if (m.members.size() != 1 || m.index_term > m.term) {
        return make_error(ErrorCode::CORRUPT_DATA, "server {}: a state from {} is not sound", id_, m.from);
    }
    if (m.index <= confirmed_) {
        answer(m, true, confirmed_);
        return {};
    }
    if (m.index <= last_ && term_of(m.index) == m.index_term) {
        confirm(m.index);
        answer(m, true, m.index);
        return {};
    }
    Write w;
    w.cut_from = confirmed_ + 1;
    w.restart = true;
    w.state_index = m.index;
    w.state_term = m.index_term;
    w.data = m.data;
    durable_ = std::min(durable_, confirmed_);
    kept_.terms.clear();
    kept_.members = m.members;
    changed_ = true;
    base_ = last_ = confirmed_ = applied_ = m.index;
    base_term_ = m.index_term;
    issue(std::move(w));
    answer(m, true, m.index);
    return {};
}

// No question before: the leader is there, and those who hear it would say no. It was sent when this server had all entries. A late one is of an entry
// that others came after.
// Not an old one: the leader has a lease again when this server has answered a later round, and the server may have been opened anew since.
void Core::on_lead_now(const Message& m)
{
    if (m.index == last_ && m.opening == opening_ && m.round >= seen_ && !yields_ && members().votes(id_)) {
        campaign(true);
    }
}

// Confirming ---------------------------------------------------------------

void Core::confirm(uint64_t index)
{
    if (index <= confirmed_) {
        return;
    }
    confirmed_ = index;
    if (role_ != Role::LEADER) {
        return;
    }
    if (kept_.members.back().index <= confirmed_)
    {
        const Members& now = members();
        const bool leaves = !now.votes(id_);
        std::erase_if(peers_, [&](auto& x) {
            if (leaves || !now.has(x.first)) send_entries(x.first, x.second, true);
            return knows(x.first, x.second);
        });
        if (leaves) {
            follow(kept_.term, 0);
            return;
        }
    }
    if (yields_) {              // others have all that it had
        follow(kept_.term, 0);
    }
}

bool Core::removed(ServerID server) const noexcept
{
    return !members().has(server) && kept_.members.back().index <= confirmed_;
}

// Those that go stay among the peers till they have the entry that says so. One that needs a state gets none.
bool Core::knows(ServerID server, const Peer& peer) const noexcept
{
    return removed(server) && (peer.mode == Mode::STATE || peer.match >= kept_.members.back().index);
}

// The last entry that a majority has on the disk, if it is of this term.
void Core::find_confirmed()
{
    const auto by = [&](const Members& now) {
        std::vector<uint64_t> has;
        for (ServerID id: now.voters) {
            has.push_back(id == id_ ? durable_ : peers_.at(id).match);
        }
        std::ranges::sort(has, std::greater{});
        return has[now.majority() - 1];
    };
    uint64_t index = by(members());
    if (kept_.members.back().index > std::max(durable_, confirmed_)) {
        // After a crash now this server has the members before the change.
        index = std::min(index, by(std::prev(kept_.members.end(), 2)->members));
    }
    if (index >= own_first_) {
        confirm(index);
    }
}

bool Core::answered(uint64_t round) const
{
    std::set<ServerID> yes{id_};
    for (const auto& [id, peer]: peers_) {
        if (peer.round >= round) yes.insert(id);
    }
    return enough(yes);
}

void Core::find_reads()
{
    while (!beats_.empty() && answered(beats_.front().round))
    {
        const Beat last = beats_.front();
        beats_.pop_front();
        proved_ = last.at;
        while (!reads_.empty() && reads_.front().ticket <= last.round) {
            out_.reads.push_back(reads_.front());
            reads_.pop_front();
        }
    }
}

uint64_t Core::leads_until() const noexcept
{
    if (!proved_ || !reads_well() || !members().votes(id_)) {
        return 0;
    }
    // One that was told to lead does so whatever the others heard.
    if (std::ranges::any_of(peers_, [](const auto& p) { return p.second.told && p.second.round <= p.second.told; })) {
        return 0;
    }
    return proved_ + params_.patience / 10 * LEASE;
}

// The leader ---------------------------------------------------------------

Expected<void> Core::takes() const
{
    if (hands_to_) {
        return make_error(ErrorCode::CONFLICT, "server {} hands the group over to server {}", id_, hands_to_);
    }
    return {};
}

std::optional<uint64_t> Core::lacks(ServerID server) const noexcept
{
    const auto it = peers_.find(server);
    if (role_ != Role::LEADER || it == peers_.end() || !it->second.can || !members().votes(server)) {
        return std::nullopt;
    }
    return last_ - it->second.match;
}

Expected<void> Core::hand_over(ServerID to)
{
    if (role_ != Role::LEADER) {
        return make_error(ErrorCode::REFUSED, "server {} does not lead the group, {} does", id_, leader_);
    }
    LOGOS_TRY_VOID(takes());
    if (!lacks(to)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "server {} is no voter that could lead", to);
    }
    hands_to_ = to;
    hands_for_ = 0;
    tell_to_lead();
    return {};
}

// Also after each answer: the last one may be lost.
void Core::tell_to_lead()
{
    if (hands_to_ && peers_.at(hands_to_).match == last_) {
        Peer& peer = peers_.at(hands_to_);
        Message m = message(Message::Kind::LEAD_NOW, hands_to_);
        m.index = last_;
        m.round = peer.told = round_;
        m.opening = peer.opening;
        out_.messages.push_back(std::move(m));
    }
}

Expected<uint64_t> Core::propose(uint64_t count, Data data)
{
    if (role_ != Role::LEADER) {
        return make_error(ErrorCode::REFUSED, "server {} does not lead the group, {} does", id_, leader_);
    }
    if (count == 0) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "no entries");
    }
    LOGOS_TRY_VOID(takes());
    return add_own(Write::Own::NONE, count, std::move(data));
}

uint64_t Core::add_own(Write::Own own, uint64_t count, Data data)
{
    Write w;
    w.own = own;
    w.first = last_ + 1;
    w.count = count;
    w.data = std::move(data);
    w.terms = {{w.first, kept_.term}};
    add_terms(w.terms);
    last_ += count;
    const uint64_t first = w.first;
    issue(std::move(w));
    for (auto& [id, peer]: peers_) {
        send_entries(id, peer, false);
    }
    return first;
}

Expected<uint64_t> Core::change(Change what, ServerID server)
{
    if (role_ != Role::LEADER) {
        return make_error(ErrorCode::REFUSED, "server {} does not lead the group, {} does", id_, leader_);
    }
    LOGOS_TRY_VOID(takes());
    if (confirmed_ < own_first_) {
        return make_error(ErrorCode::CONFLICT, "server {} leads since a moment, and nothing of its term is confirmed yet", id_);
    }
    if (kept_.members.back().index > confirmed_) {
        return make_error(ErrorCode::CONFLICT, "the change of the members by entry {} is not confirmed yet",
                          kept_.members.back().index);
    }
    Members now = members();
    switch (what)
    {
        case Change::ADD_LEARNER:
            if (server == 0 || now.has(server)) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "server {} is a member already", server);
            }
            add(now.learners, server);
            peers_.erase(server);               // it was here before, and may have nothing of that
            break;
        case Change::MAKE_VOTER: {
            if (!among(now.learners, server)) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "server {} is not a learner", server);
            }
            if (!peers_.at(server).can) {
                return make_error(ErrorCode::CONFLICT, "server {} could not lead yet", server);
            }
            const uint64_t match = peers_.at(server).match;
            if (match + params_.near < confirmed_ || match == 0) {
                return make_error(ErrorCode::CONFLICT, "server {} has the entries up to {}, confirmed are {}",
                                  server, match, confirmed_);
            }
            std::erase(now.learners, server);
            add(now.voters, server);
            break;
        }
        case Change::REMOVE:
            if (!now.has(server)) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "server {} is not a member", server);
            }
            if (now.voters.size() == 1 && now.votes(server)) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "server {} is the only voter", server);
            }
            std::erase(now.learners, server);
            std::erase(now.voters, server);
            break;
    }
    kept_.members.push_back({last_ + 1, std::move(now)});
    changed_ = true;
    set_peers();
    return add_own(Write::Own::MEMBERS, 1, {});
}

void Core::set_peers()
{
    const auto put = [&](ServerID id) {
        if (id != id_) {
            peers_.try_emplace(id, Peer{.next = last_ + 1});
        }
    };
    std::ranges::for_each(members().voters, put);
    std::ranges::for_each(members().learners, put);
}

Expected<uint64_t> Core::read()
{
    if (role_ != Role::LEADER) {
        return make_error(ErrorCode::REFUSED, "server {} does not lead the group, {} does", id_, leader_);
    }
    const uint64_t ticket = round_ + 1;
    // What leaders before it confirmed is before its first entry.
    reads_.push_back({ticket, std::max(confirmed_, own_first_)});
    heartbeat();
    return ticket;
}

void Core::tell(ServerID to)
{
    const auto it = peers_.find(to);
    if (role_ == Role::LEADER && it != peers_.end()) send_entries(to, it->second, true);
}

// Each is a round: what a majority has answered proves that this server led when it went.
void Core::heartbeat()
{
    beat_ = 0;
    beats_.push_back({++round_, now_});
    for (auto& [id, peer]: peers_) {
        send_entries(id, peer, true);
    }
    find_reads();                       // it may be the only voter
}

void Core::needs_state(ServerID server, Peer& peer)
{
    peer.mode = Mode::STATE;
    peer.sent.clear();
    if (members().has(server)) {
        out_.states.push_back(server);
    }
}

void Core::send_entries(ServerID to, Peer& peer, bool heartbeat)
{
    if (peer.mode != Mode::STATE && peer.next <= base_) {
        needs_state(to, peer);
    }
    bool sent = false;
    if (peer.mode == Mode::STREAM) {
        while (peer.next <= last_ && peer.sent.size() < params_.window) {
            const uint64_t end = params_.fit(peer.next, last_ + 1);
            entries_message(to, peer, peer.next - 1, end);
            peer.sent.push_back(end - 1);
            peer.next = end;
            sent = true;
        }
    }
    else if (peer.mode == Mode::PROBE && !peer.waiting) {
        entries_message(to, peer, peer.next - 1, peer.next <= last_ ? params_.fit(peer.next, last_ + 1) : peer.next);
        peer.waiting = sent = true;
    }
    if (heartbeat && !sent) {
        const uint64_t before = std::max(peer.next - 1, base_);
        entries_message(to, peer, before, before + 1);
    }
}

// The entries before + 1 .. end - 1. They need not be on this disk, and the term is.
void Core::entries_message(ServerID to, const Peer& peer, uint64_t before, uint64_t end)
{
    Message m = message(Message::Kind::ENTRIES, to);
    m.index = before;
    m.index_term = term_of(before);
    m.count = end - before - 1;
    if (m.count)
    {
        m.terms.push_back({before + 1, term_of(before + 1)});
        for (const TermStart& t: kept_.terms) {
            if (t.index > before + 1 && t.index < end) m.terms.push_back(t);
        }
        for (const MembersAt& c: kept_.members) {
            if (c.index > before && c.index < end) m.members.push_back(c);
        }
    }
    m.confirmed = confirmed_;
    m.last = last_;
    m.round = round_;
    m.opening = peer.opening;
    m.yes = members().votes(to);
    out_.messages.push_back(std::move(m));
}

Expected<void> Core::on_answer(const Message& m)
{
    auto it = peers_.find(m.from);
    if (it == peers_.end()) {
        return {};
    }
    Peer& peer = it->second;
    peer.active = true;
    peer.can = m.whole;
    const bool later = m.round > peer.round;
    peer.round = std::max(peer.round, m.round);
    if (m.opening != peer.opening)
    {
        // It was opened anew, and may have less than it had.
        peer.opening = m.opening;
        peer.match = 0;
        if (peer.mode == Mode::STREAM) {
            peer.mode = Mode::PROBE;
            peer.waiting = false;
            peer.sent.clear();
        }
    }
    if (m.yes)
    {
        if (m.index > last_) {
            return make_error(ErrorCode::CORRUPT_DATA, "server {}: {} has the confirmed entry {}, the last one here is {}",
                              id_, m.from, m.index, last_);
        }
        peer.match = std::max(peer.match, m.index);
        while (!peer.sent.empty() && peer.sent.front() <= peer.match) {
            peer.sent.pop_front();
        }
        if (peer.mode != Mode::STREAM && peer.match >= base_) {
            peer.mode = Mode::STREAM;
            peer.waiting = false;
            peer.next = peer.match + 1;
        }
        peer.next = std::max(peer.next, peer.match + 1);
        find_confirmed();           // the lead may end here
    }
    else if (peer.mode == Mode::PROBE ? m.index == peer.next - 1 : peer.mode == Mode::STREAM && m.index > peer.match)
    {
        peer.next = std::max(agree(std::min(m.last, m.index), m.index_term), peer.match) + 1;
        peer.mode = Mode::PROBE;
        peer.waiting = false;
        peer.sent.clear();
        // A new server, that has no state either: the entries before one are of no use to it. If it can't be given one it gets them.
        if (m.last == 0 && !m.whole) {
            needs_state(m.from, peer);
        }
    }
    if (role_ == Role::LEADER) {
        if (later) {
            find_reads();
        }
        if (auto now = peers_.find(m.from); now != peers_.end()) {
            if (knows(m.from, now->second)) {
                peers_.erase(now);
            }
            else {
                send_entries(m.from, now->second, false);
            }
        }
        tell_to_lead();
    }
    return {};
}

void Core::state_sent(ServerID to, std::optional<uint64_t> index)
{
    auto it = peers_.find(to);
    if (it != peers_.end() && it->second.mode == Mode::STATE) {
        // The next heartbeat's answer says what it has.
        it->second.mode = Mode::PROBE;
        it->second.waiting = true;
        // Not from the beginning of the log if it has more: that goes on meanwhile, and the server would lack entries once more.
        it->second.next = std::max(it->second.next, std::max(base_, index.value_or(0)) + 1);
    }
}

Expected<State> Core::state_at(uint64_t index) const
{
    if (index < base_ || index > applied_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a state with the entries up to {}, the log has {} to {}, applied are {}",
                          index, base_ + 1, last_, applied_);
    }
    State s{index, term_of(index), {}};
    for (const MembersAt& c: kept_.members) {
        if (c.index <= index) s.members = c;
    }
    return s;
}

Expected<Message> Core::state_message(ServerID to, uint64_t index) const
{
    if (role_ != Role::LEADER) {
        return make_error(ErrorCode::REFUSED, "server {} does not lead the group, {} does", id_, leader_);
    }
    LOGOS_TRY(State s, state_at(index));
    Message m = message(Message::Kind::STATE, to);
    m.index = s.index;
    m.index_term = s.term;
    m.members = {std::move(s.members)};
    m.round = 0;
    return m;
}

}
