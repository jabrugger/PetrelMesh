// Randomized model of the replication algorithm (docs/architecture.md). No Firebird: it checks the algorithm, not the SQL.
// Each run builds a random connected topology with skewed clocks and interleaves application writes, sealing,
// delayed deliveries, apply failures, outages, grace-period purges and restores from backup. Then it lets
// the mesh go quiet and checks:
//   - every node holds the same rows (convergence);
//   - the surviving value was not already overwritten by someone who had seen it (no lost causality);
//   - one (version, node) never names two different contents.
// Broken variants of the algorithm must be caught, otherwise a clean result would mean nothing.
//
// Usage: petrelmesh_model [runs-per-mode] [first-seed]    The rarest failures need about 150000 runs per mode.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace {

enum class Backups { None, Recent, OlderThanRetention };

enum class Bug {
    None,
    ApplyIgnoresPendingMarks,   // applier does not look for local unsealed edits
    VersionIsJustTheClock,      // no "previous version + 1"
    PurgeWithoutAcks,           // purge by age only
    PurgeWithoutInbound,        // waits for the neighbours' acks, not for what they had already sent
    NoRestoreDetection,         // no seal stamps nor ack/cursor comparison
    SenderIgnoresPendingMarks,  // sends a row whose content is newer than its version
    NothingBackToAuthor,        // assumes that a node always has what it wrote
    ReconcileUsesNow,           // the row that wins a reconciliation is stamped as if just written
    StampOfAppliedSeal,         // remembers the applied seal instead of the newest one seen
    SkippedKeysNotOwed,         // a skipped row is only left to a later seal
    PriorityBeforeVersion,      // node priority decides before the version
    ReconcileIgnoresFloor,      // "missing" is always read as "never seen"
    ReconcileSkipsEqualRows,    // the cursors start at the present, so equal rows do not learn their versions
    RestoredEditsSealedLater,   // the unnumbered edits that a backup brings back are numbered after reconciling
    CopyWithoutVersions,        // a table copied whole forgets the versions of its rows, and carries unnumbered edits
    CopyTellsNobody,            // a node that receives a whole table does not reconcile again with its other neighbours
};

struct Ver {
    int64_t v = 0;
    int node = -1;
    // Ties go to the older identity: an edit that a backup brought back unnumbered must not beat, on a tie, the
    // later edit of the same node that the others already have.
    bool operator<(const Ver& o) const { return v != o.v ? v < o.v : node > o.node; }
    bool operator==(const Ver& o) const { return v == o.v && node == o.node; }
};

struct State { int event = 0; bool alive = false; };   // event is a ghost id used only by the checks
struct Entry { Ver ver; int seal = 0; };                // seal 0: applied, not sequenced yet
struct Mark { int key; int64_t ts; };
// `seen` is the newest seal the source had when it was read, not the last one applied: a key that had moved to a
// later seal was not sent, and a restore between both points would otherwise go unnoticed.
// `round` counts the reconciliations of the pair. Starting again from the first batch erases what the cursor said about
// the past, so without it a second restore right after a reconciliation would go unnoticed. `state` is A when the link
// works; while the pair is being reconciled it says who decides: S the source, T the target, B both went back in time,
// N nobody did: they are meeting.
struct Cursor { int seal = 0; int seen = 0; uint64_t stamp = 0; int round = 0; char state = 'A'; };

struct Node {
    std::map<int, State> data;
    int id = 0;                            // identity in versions; a restored node takes a new one
    std::map<int, Entry> ver;
    std::vector<Mark> marks;
    int seal = 0;
    std::map<int, uint64_t> seal_log;
    int64_t floor = 0;
    std::map<int, Cursor> cursor;          // by source; lives with the data it describes
    std::map<int, std::set<int>> parked;   // by source
    std::map<int, int> ack;                // by destination
    std::map<int, int> ack_round;          // by destination
    std::set<int> again;                   // destinations that did not see a table that was copied whole into this node
    int gc_seal = 0;
    std::map<int, int> gc_need;
};

struct Item { int key; Ver ver; State st; };
struct Message { int epoch; int from_cursor; Cursor upto; std::vector<Item> items; std::vector<int> owed; };
struct Event { int parent; int key; int64_t at = 0; };

struct Reconcile {
    bool active = false, both = false, meeting = false;
    int reference = 0, next_key = 0;
    Cursor head_a, head_b;
};

class Sim {
public:
    Sim(uint64_t seed, Bug bug, Backups backups) : rng_(seed), bug_(bug), backups_mode_(backups) {
        n_ = 2 + pick(4);
        nodes_.resize(n_);
        for (int i = 0; i < n_; ++i) nodes_[i].id = next_id_++;
        for (int i = 0; i < n_; ++i) skew_.push_back(pick(41) - 20);
        for (int i = 1; i < n_; ++i) add_edge(pick(i), i);
        for (int e = pick(3); e > 0; --e) { int a = pick(n_), b = pick(n_); if (a != b) add_edge(a, b); }
        // Rows older than the installation: same content everywhere, no version entry.
        for (int k = 0; k < 2; ++k) {
            events_.push_back({-1, k});
            for (auto& nd : nodes_) nd.data[k] = {int(events_.size()), true};
        }
        const int start = pick(4);
        if (start < 2) return;
        if (start == 2) {   // some nodes are empty; the others have the same
            for (auto& nd : nodes_) if (pick(2)) nd.data.clear();
            vanished_ = std::all_of(nodes_.begin(), nodes_.end(), [](const Node& n) { return n.data.empty(); });
            for (auto& e : edges_) start_reconcile(e.first, e.second, e.first, false, true);
            return;
        }
        vanished_ = true;
        // Links that start between databases that already differ: every pair begins with a reconciliation.
        for (int k = 0; k < kKeys; ++k) {
            for (auto& nd : nodes_) {
                if (pick(3) == 0) nd.data.erase(k);
                else if (pick(2)) { events_.push_back({0, k}); nd.data[k] = {int(events_.size()), true}; }
            }
        }
        for (auto& e : edges_) start_reconcile(e.first, e.second, pick(2) ? e.first : e.second, false);
    }

    std::string run() {
        const int steps = (250 + pick(250)) * (old_backups() ? 2 : 1);
        for (int i = 0; i < steps && err_.empty(); ++i) { now_ += pick(4); step(); }
        up_all();
        for (int round = 0; round < 60 && err_.empty(); ++round) {   // quiet period
            now_ += 5;
            for (int i = 0; i < n_; ++i) seal(i);
            for (auto& e : edges_) {
                check_history(e.first, e.second);
                while (rec_[e].active) reconcile_step(e.first, e.second);
                for (int dir = 0; dir < 2; ++dir) {
                    int s = dir ? e.second : e.first, d = dir ? e.first : e.second;
                    while (!wire_[{s, d}].empty()) deliver(s, d, false);
                    send(s, d, 1000);
                    while (!wire_[{s, d}].empty()) deliver(s, d, false);
                    retry(s, d, false);
                }
            }
            for (int i = 0; i < n_; ++i) gc(i);
        }
        if (err_.empty()) check_final();
        return err_;
    }

    int purged = 0, restored = 0, reconciled = 0, deferred = 0, conflicts = 0, useless = 0, copied = 0, late = 0;

private:
    static constexpr int kKeys = 5;

    int pick(int n) { return int(rng_() % uint64_t(n)); }
    void add_edge(int a, int b) { edges_.insert({std::min(a, b), std::max(a, b)}); }
    std::vector<int> neighbours(int i) const {
        std::vector<int> out;
        for (auto& e : edges_) { if (e.first == i) out.push_back(e.second); if (e.second == i) out.push_back(e.first); }
        return out;
    }
    bool link_up(int s, int d) { return down_until_[{s, d}] <= now_; }   // each direction fails on its own
    void up_all() { for (auto& d : down_until_) d.second = 0; }
    static bool pending(const Node& n, int k) {
        return std::any_of(n.marks.begin(), n.marks.end(), [k](const Mark& m) { return m.key == k; });
    }

    void step() {
        const int what = pick(100);
        const int i = pick(n_);
        auto e = *std::next(edges_.begin(), pick(int(edges_.size())));
        if (pick(2)) std::swap(e.first, e.second);
        const int s = e.first, d = e.second;
        const auto key = std::make_pair(std::min(s, d), std::max(s, d));
        if (what < 28) app_write(i);
        else if (what < 46) seal(i);
        else if (what < 88) {
            if (!link_up(s, d)) return;
            check_history(key.first, key.second);
            if (rec_[key].active) { reconcile_step(key.first, key.second); return; }
            if (what < 62) send(s, d, 1 + pick(4));
            else if (what < 80) deliver(s, d, pick(12) == 0);
            else retry(s, d, pick(4) == 0);
        }
        else if (what < 94) gc(i);
        else if (what < 97) { down_until_[{s, d}] = now_ + pick(old_backups() ? 5 : 60); if (pick(2)) down_until_[{d, s}] = down_until_[{s, d}]; }
        else if (backups_mode_ != Backups::None) backup_or_restore(i);
    }

    // The application commits: the row and its mark appear together. It never touches `ver`.
    void app_write(int i) {
        Node& nd = nodes_[i];
        const int tables = 1 + pick(2);
        for (int t = 0; t < tables; ++t) {
            const int k = pick(12) ? 2 + pick(kKeys - 2) : pick(2);   // keys 0 and 1 are rarely written
            State& st = nd.data[k];
            events_.push_back({st.event, k, now_});
            st = {int(events_.size()), st.alive ? pick(3) != 0 : true};
            saw_.insert({i, st.event});
            if (!st.alive) deleted_.insert(k);
            nd.marks.push_back({k, now_ + skew_[i]});
            held_.insert(st.event);
        }
    }

    // Sealer: gives a version to every edited key and numbers local and applied changes in commit order.
    void seal(int i) {
        Node& nd = nodes_[i];
        std::map<int, int64_t> ts;
        for (auto& m : nd.marks) ts[m.key] = std::max(ts[m.key], m.ts);
        bool work = !ts.empty();
        for (auto& v : nd.ver) work = work || v.second.seal == 0;
        if (!work) return;
        const int s = ++nd.seal;
        nd.seal_log[s] = rng_();
        for (auto& [k, t] : ts) {
            auto it = nd.ver.find(k);
            const int64_t prev = it != nd.ver.end() ? it->second.ver.v : nd.floor;
            Ver v{bug_ == Bug::VersionIsJustTheClock ? t : std::max(t, prev + 1), nd.id};
            nd.ver[k] = {v, s};
            name_content(v, k, nd.data[k]);
        }
        for (auto& v : nd.ver) if (v.second.seal == 0) v.second.seal = s;
        nd.marks.clear();
    }

    void name_content(const Ver& v, int k, const State& st) {
        auto ins = content_.insert({{k, v.v, v.node}, st.event});
        if (!ins.second && ins.first->second != st.event && !restored) err_ = "one version, two contents";
    }

    // Sender: one snapshot of the source, seals after the last one read.
    void send(int s, int d, int seals) {
        Node& src = nodes_[s];
        auto& wire = wire_[{s, d}];
        if (wire.size() > 2) return;
        const Cursor from = wire.empty() ? nodes_[d].cursor[s] : wire.back().upto;
        if (src.seal <= from.seal) return;
        Message m;
        m.epoch = epoch_[{s, d}];
        m.from_cursor = from.seal;
        m.upto.seal = std::min(src.seal, from.seal + seals);
        m.upto.seen = bug_ == Bug::StampOfAppliedSeal ? m.upto.seal : src.seal;
        m.upto.stamp = src.seal_log[m.upto.seen];
        m.upto.round = from.round;
        for (auto& [k, e] : src.ver) {
            if (e.seal <= from.seal || e.seal > m.upto.seal) continue;
            if (bug_ != Bug::SenderIgnoresPendingMarks && pending(src, k)) {
                // Its content is newer than its version. A later seal will carry it, unless the source is restored
                // to a point before that edit: so the destination writes down that this key is owed.
                if (bug_ != Bug::SkippedKeysNotOwed) m.owed.push_back(k);
                continue;
            }
            if (bug_ == Bug::NothingBackToAuthor && e.ver.node == nodes_[d].id) continue;
            m.items.push_back({k, e.ver, src.data[k]});
        }
        wire.push_back(m);
    }

    bool newer(const Ver& in, const Ver& cur) const {
        if (bug_ == Bug::PriorityBeforeVersion && in.node != cur.node) return in.node > cur.node;
        return cur < in;
    }

    // Applier for one key. Returns false when it has to be tried again later.
    bool apply(int s, int d, const Item& it, bool fail) {
        Node& dst = nodes_[d];
        auto cur = dst.ver.find(it.key);
        if (cur != dst.ver.end() && !newer(it.ver, cur->second.ver) && !pending(dst, it.key)) return true;
        if (bug_ != Bug::ApplyIgnoresPendingMarks && pending(dst, it.key)) { ++deferred; return false; }
        if (fail) return false;
        if (cur != dst.ver.end() && cur->second.ver.node != it.ver.node) ++conflicts;
        if (!restored) {
            for (int p = events_event(dst.data[it.key].event); p > 0; p = events_[p - 1].parent) {
                if (p == it.st.event) { err_ = "a node went back to a value it had replaced"; break; }
            }
        }
        if (cur == dst.ver.end() && dst.data[it.key].event == it.st.event) ++useless;
        saw_.insert({d, it.st.event});
        dst.data[it.key] = it.st;
        dst.ver[it.key] = {it.ver, 0};
        name_content(it.ver, it.key, it.st);
        (void)s;
        return true;
    }

    int events_event(int ev) const { return ev > 0 ? events_[ev - 1].parent : 0; }

    // Data, cursor and parked keys are one destination transaction.
    void deliver(int s, int d, bool fail) {
        auto& wire = wire_[{s, d}];
        if (wire.empty()) return;
        Message m = wire.front();
        wire.pop_front();
        Node& dst = nodes_[d];
        if (m.epoch != epoch_[{s, d}] || dst.cursor[s].seal != m.from_cursor) return;
        const int bad = fail && !m.items.empty() ? pick(int(m.items.size())) : -1;
        for (int i = 0; i < int(m.items.size()); ++i) {
            if (!apply(s, d, m.items[i], i == bad)) dst.parked[s].insert(m.items[i].key);
            else dst.parked[s].erase(m.items[i].key);
        }
        for (int k : m.owed) dst.parked[s].insert(k);
        dst.cursor[s] = m.upto;
        if (pick(5)) nodes_[s].ack[d] = m.upto.seal;   // a crash may lose the ack; the next one repeats it
    }

    void retry(int s, int d, bool fail) {
        Node& src = nodes_[s];
        Node& dst = nodes_[d];
        for (int k : std::set<int>(dst.parked[s])) {
            auto it = src.ver.find(k);
            if (it == src.ver.end() || pending(src, k)) continue;
            if (apply(s, d, {k, it->second.ver, src.data[k]}, fail)) dst.parked[s].erase(k);
        }
        nodes_[s].ack[d] = dst.cursor[s].seal;
    }

    // Purge of old version entries, deleted or not, after a grace period: (1) every neighbour confirmed
    // everything up to gc_seal, (2) we then consumed whatever each neighbour had already numbered.
    void gc(int i) {
        Node& nd = nodes_[i];
        const auto nb = neighbours(i);
        if (bug_ != Bug::PurgeWithoutAcks) {
            if (nd.gc_seal == 0) { nd.gc_seal = nd.seal; nd.gc_need.clear(); }
            bool ok = nd.gc_seal > 0;
            for (int j : nb) {
                if (rec_[{std::min(i, j), std::max(i, j)}].active) { ok = false; continue; }
                check_history(std::min(i, j), std::max(i, j));
                if (rec_[{std::min(i, j), std::max(i, j)}].active) { ok = false; continue; }
                if (nd.ack[j] < nd.gc_seal) { ok = false; continue; }
                if (bug_ == Bug::PurgeWithoutInbound) continue;
                if (!link_up(j, i)) { ok = false; continue; }
                if (!nd.gc_need.count(j)) {   // what it applied but has not numbered yet will be in its next seal
                    bool unnumbered = false;
                    for (auto& v : nodes_[j].ver) unnumbered = unnumbered || v.second.seal == 0;
                    nd.gc_need[j] = nodes_[j].seal + (unnumbered ? 1 : 0);
                }
                if (nd.cursor[j].seal < nd.gc_need[j]) ok = false;
            }
            if (!ok) return;
        }
        for (auto it = nd.ver.begin(); it != nd.ver.end();) {
            const int k = it->first;
            bool keep = it->second.seal == 0 || pending(nd, k) || now_ + skew_[i] - it->second.ver.v < retention();
            if (bug_ != Bug::PurgeWithoutAcks) {
                keep = keep || it->second.seal > nd.gc_seal;
                for (int j : nb) keep = keep || nodes_[j].parked[i].count(k) || nd.parked[j].count(k);
            }
            if (keep) { ++it; continue; }
            nd.floor = std::max(nd.floor, it->second.ver.v);
            it = nd.ver.erase(it);
            ++purged;
        }
        nd.gc_seal = 0;
        nd.gc_need.clear();
    }
    // Without restores the grace period alone must be enough, so the retention is made very short.
    int64_t retention() const { return backups_mode_ == Backups::None ? 5 : old_backups() ? 45 : 150; }
    bool old_backups() const { return backups_mode_ == Backups::OlderThanRetention; }

    // A node went back in time if its log lacks the seal the other side remembers, or if its cursor is behind
    // what it had already confirmed.
    void check_history(int a, int b) {
        if (bug_ == Bug::NoRestoreDetection || rec_[{a, b}].active) return;
        auto regressed = [&](int x, int y) {
            const Cursor& c = nodes_[y].cursor[x];
            const bool lost_log = c.seen > 0 && (!nodes_[x].seal_log.count(c.seen) || nodes_[x].seal_log[c.seen] != c.stamp);
            const Cursor& own = nodes_[x].cursor[y];
            const int its_round = nodes_[y].ack_round[x], own_round = nodes_[x].ack_round[y];
            // Here every pair has links both ways and the log of the other node already gives it away. With only one link
            // the count is the only sign: see restored_target_of_one_link in test_replication_fb.cpp.
            if (own.round < its_round || own_round < c.round) return true;
            return lost_log || (own.seal < nodes_[y].ack[x] && own.round == its_round);
        };
        const bool ra = regressed(a, b), rb = regressed(b, a);
        const char in_a = nodes_[a].cursor[b].state, in_b = nodes_[b].cursor[a].state;
        if (!ra && !rb) {
            const bool again = nodes_[a].again.count(b) || nodes_[b].again.count(a);
            if (in_a == 'A' && in_b == 'A' && !again) return;
            if (again || in_a == 'N' || in_b == 'N') { start_reconcile(a, b, a, false, true); return; }
            const bool both = in_a == 'B' || in_b == 'B';   // it was interrupted: start it again
            start_reconcile(a, b, both ? further(a, b) : in_b == 'S' || in_a == 'T' ? a : b, both);
            return;
        }
        ++reconciled;
        // A new identity: otherwise "previous version + 1" could repeat a version it had already given away.
        // Its edits without a number get one before comparing. Later they would pass for new, however old the backup is.
        for (int x : {ra ? a : -1, rb ? b : -1}) {
            if (x < 0) continue;
            nodes_[x].id = next_id_++;
            if (bug_ != Bug::RestoredEditsSealedLater) seal(x);
        }
        // The side that did not go back decides what versions cannot. If both did, whoever purged up to a later point.
        start_reconcile(a, b, ra && rb ? further(a, b) : ra ? b : a, ra && rb);
    }
    int further(int a, int b) const { return nodes_[a].floor < nodes_[b].floor ? b : a; }

    // Both links start again from the first batch, so every version travels once more.
    void start_reconcile(int a, int b, int reference, bool both, bool meeting = false) {
        Reconcile r;
        r.active = true;
        r.reference = reference;
        r.both = both;
        r.meeting = meeting;
        r.head_a = head(a);
        r.head_b = head(b);
        rec_[{a, b}] = r;
        for (auto p : {std::make_pair(a, b), std::make_pair(b, a)}) {
            ++epoch_[p];
            wire_[p].clear();
            Node &src = nodes_[p.first], &dst = nodes_[p.second];
            const int round = std::max(src.ack_round[p.second], dst.cursor[p.first].round) + 1;
            const Cursor h = head(p.first);
            dst.cursor[p.first] = {0, h.seen, h.stamp, round, meeting ? 'N' : both ? 'B' : reference == p.first ? 'S' : 'T'};
            dst.parked[p.first].clear();
            src.ack[p.second] = 0;
            src.ack_round[p.second] = round;
            src.again.erase(p.second);
        }
    }
    Cursor head(int i) { return {nodes_[i].seal, nodes_[i].seal, nodes_[i].seal ? nodes_[i].seal_log[nodes_[i].seal] : 0}; }

    // One key per step, with the application still writing on both sides. It only gives a version to the rows that
    // differ and that no version settles; carrying them is left to the links.
    void reconcile_step(int a, int b) {
        Reconcile& r = rec_[{a, b}];
        if (r.next_key >= kKeys) {
            if (bug_ == Bug::ReconcileSkipsEqualRows) {
                nodes_[b].cursor[a].seal = r.head_a.seal;
                nodes_[a].cursor[b].seal = r.head_b.seal;
            }
            nodes_[b].cursor[a].state = nodes_[a].cursor[b].state = 'A';
            r.active = false;
            return;
        }
        Node &na = nodes_[a], &nb = nodes_[b];
        if (r.next_key == 0 && r.meeting) {
            const bool ea = blank(na), eb = blank(nb);
            if (ea != eb) {
                copy_all(ea ? b : a, ea ? a : b);
                r.next_key = kKeys;
                return;
            }
        }
        const int k = r.next_key++;
        if (na.data[k].event == nb.data[k].event || (!na.data[k].alive && !nb.data[k].alive)) return;   // same row
        if (pending(na, k) || pending(nb, k)) return;   // it is about to get a version
        auto ia = na.ver.find(k), ib = nb.ver.find(k);
        const bool ea = ia != na.ver.end(), eb = ib != nb.ver.end();
        int winner = r.reference;
        if (ea && eb) {
            if (!(ia->second.ver == ib->second.ver)) return;   // otherwise the same version was given twice
        } else if (ea || eb) {
            const int without = ea ? b : a;
            const int64_t v = (ea ? ia : ib)->second.ver.v;
            if (v > nodes_[without].floor || bug_ == Bug::ReconcileIgnoresFloor) return;
            if (r.both) winner = without;
            if (winner != without) return;
            // The promise has a limit: an edit that has not arrived after the whole retention looks like one that was
            // purged. The engine keeps such a row as a conflict.
            const int ev = (ea ? na : nb).data[k].event;
            if (ev > 0 && !saw_.count({without, ev}) && now_ - events_[ev - 1].at > retention() && late_.insert(ev).second) ++late;
        } else if (r.meeting && na.data[k].alive != nb.data[k].alive) {
            winner = na.data[k].alive ? a : b;   // nothing says that it was deleted
        }
        // A version just above everything both sides know. Never the current time: old content would then beat a
        // newer edit made on a third node.
        Node& w = nodes_[winner];
        int64_t top = std::max(na.floor, nb.floor);
        if (ea) top = std::max(top, ia->second.ver.v);
        if (eb) top = std::max(top, ib->second.ver.v);
        w.ver[k] = {{bug_ == Bug::ReconcileUsesNow ? std::max(now_ + skew_[winner], top + 1) : top + 1, w.id}, 0};
        name_content(w.ver[k].ver, k, w.data[k]);
    }

    static bool blank(const Node& n) {
        return n.ver.empty() && n.marks.empty() && std::none_of(n.data.begin(), n.data.end(), [](const auto& d) { return d.second.alive; });
    }
    // An empty table is filled in one go, with the versions its rows had, if any. The other neighbours of that node
    // cannot notice the rows without one. Rows being edited are left for the links.
    void copy_all(int from, int to) {
        Node &src = nodes_[from], &dst = nodes_[to];
        const bool exact = bug_ != Bug::CopyWithoutVersions;
        for (auto& [k, st] : src.data) {
            if (exact && pending(src, k)) continue;
            const auto v = src.ver.find(k);
            if (st.alive || v != src.ver.end()) { dst.data[k] = st; saw_.insert({to, st.event}); }
            if (exact && v != src.ver.end()) dst.ver[k] = {v->second.ver, 0};
        }
        ++copied;
        if (bug_ == Bug::CopyTellsNobody) return;
        for (int j : neighbours(to)) if (j != from) dst.again.insert(j);
    }

    void backup_or_restore(int i) {
        auto it = backups_.find(i);
        if (it == backups_.end()) { backups_[i] = {now_, nodes_[i]}; return; }
        const int64_t age = now_ - it->second.first;
        const bool old = old_backups();
        if (age < (old ? 120 : 15)) return;
        if (!old && age > 60) { it->second = {now_, nodes_[i]}; return; }
        nodes_[i] = it->second.second;
        backups_.erase(it);
        ++restored;
        for (int j : neighbours(i)) {
            const auto e = std::make_pair(std::min(i, j), std::max(i, j));
            rec_[e].active = false;
            for (auto p : {std::make_pair(i, j), std::make_pair(j, i)}) { ++epoch_[p]; wire_[p].clear(); }
        }
        // Edits that only the restored node had are gone. If the backup is older than the retention, what it
        // still holds has no say either: the reference side wins the ambiguous cases.
        held_.clear();
        for (int j = 0; j < n_; ++j) {
            if (j == i && old) continue;
            for (auto& s : nodes_[j].data) held_.insert(s.second.event);
        }
    }

    void check_final() {
        for (int k = 0; k < kKeys; ++k) {
            const State ref = nodes_[0].data[k];
            if (!restored && k < 2 && !ref.alive && !deleted_.count(k) && !vanished_) { err_ = "a row that nobody deleted is gone"; return; }
            for (int i = 1; i < n_; ++i) {
                const State st = nodes_[i].data[k];
                if (st.alive != ref.alive) { err_ = "divergence: row present in one node only"; return; }
                if (st.alive && st.event != ref.event) { err_ = "divergence: different contents"; return; }
            }
            for (int ev : held_) {
                if (late_.count(ev)) continue;
                if (ev == 0 || events_[ev - 1].key != k || !ref.alive) continue;
                for (int p = events_[ev - 1].parent; p > 0; p = events_[p - 1].parent) {
                    if (p == ref.event) { err_ = "an overwritten value came back"; return; }
                }
            }
        }
    }

    std::mt19937_64 rng_;
    Bug bug_;
    Backups backups_mode_;
    int n_ = 0;
    int64_t now_ = 1000;
    int next_id_ = 0;
    std::vector<int> skew_;
    std::vector<Node> nodes_;
    std::set<std::pair<int, int>> edges_;
    std::map<std::pair<int, int>, std::deque<Message>> wire_;
    std::map<std::pair<int, int>, int> epoch_;
    std::map<std::pair<int, int>, Reconcile> rec_;
    std::map<std::pair<int, int>, int64_t> down_until_;
    std::map<int, std::pair<int64_t, Node>> backups_;
    std::vector<Event> events_;
    std::set<int> held_, deleted_, late_;
    std::set<std::pair<int, int>> saw_;    // node, event
    bool vanished_ = false;                // at the start no node had it, or not all agreed about it
    std::map<std::tuple<int, int64_t, int>, int> content_;
    std::string err_;
};

}  // namespace

int main(int argc, char** argv) {
    const int runs = argc > 1 ? std::atoi(argv[1]) : 20000;
    const uint64_t first = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1;
    struct Mode { const char* name; Bug bug; Backups backups; };
    const Mode modes[] = {
        {"diseno, sin restauraciones", Bug::None, Backups::None},
        {"diseno, con restauraciones", Bug::None, Backups::Recent},
        {"diseno, backups mas viejos que la retencion", Bug::None, Backups::OlderThanRetention},
        {"ROTO: aplicar sin mirar marcas pendientes", Bug::ApplyIgnoresPendingMarks, Backups::None},
        {"ROTO: version = reloj, sin +1", Bug::VersionIsJustTheClock, Backups::None},
        {"ROTO: purga solo por antiguedad", Bug::PurgeWithoutAcks, Backups::None},
        {"ROTO: purga sin esperar lo entrante", Bug::PurgeWithoutInbound, Backups::None},
        {"ROTO: enviar filas con marca pendiente", Bug::SenderIgnoresPendingMarks, Backups::None},
        {"ROTO: suponer que el autor tiene lo suyo", Bug::NothingBackToAuthor, Backups::Recent},
        {"ROTO: conciliar con la hora actual", Bug::ReconcileUsesNow, Backups::OlderThanRetention},
        {"ROTO: sello del lote aplicado, no del visto", Bug::StampOfAppliedSeal, Backups::Recent},
        {"ROTO: fila saltada sin anotar", Bug::SkippedKeysNotOwed, Backups::Recent},
        {"ROTO: prioridad antes que version", Bug::PriorityBeforeVersion, Backups::None},
        {"ROTO: sin deteccion de restauracion", Bug::NoRestoreDetection, Backups::Recent},
        {"ROTO: conciliar sin mirar el piso", Bug::ReconcileIgnoresFloor, Backups::OlderThanRetention},
        {"ROTO: conciliar y arrancar desde el presente", Bug::ReconcileSkipsEqualRows, Backups::Recent},
        {"ROTO: numerar lo restaurado despues de conciliar", Bug::RestoredEditsSealedLater, Backups::OlderThanRetention},
        {"ROTO: copiar filas sin sus versiones", Bug::CopyWithoutVersions, Backups::None},
        {"ROTO: copiar sin avisar a los otros vecinos", Bug::CopyTellsNobody, Backups::None},
    };
    std::atomic<int> status{0};
    std::mutex out;
    std::vector<std::thread> threads;
    const bool design_only = argc > 3;
    for (const auto& m : modes) if (!design_only || m.bug == Bug::None) threads.emplace_back([&out, &status, m, runs, first] {
        std::map<std::string, int> why;
        int bad = 0;
        uint64_t example = 0;
        long long purged = 0, restored = 0, reconciled = 0, deferred = 0, conflicts = 0, useless = 0, copied = 0, late = 0;
        for (int r = 0; r < runs; ++r) {
            Sim sim(first + uint64_t(r), m.bug, m.backups);
            const std::string e = sim.run();
            purged += sim.purged; restored += sim.restored; reconciled += sim.reconciled;
            deferred += sim.deferred; conflicts += sim.conflicts; useless += sim.useless; copied += sim.copied; late += sim.late;
            if (!e.empty()) { if (!bad++) example = first + uint64_t(r); ++why[e]; }
        }
        std::lock_guard<std::mutex> lk(out);
        const bool expected = (m.bug == Bug::None) == (bad == 0);
        if (m.bug == Bug::None && bad) status = 1; // the rare mistakes need more runs than these to show up
        std::printf("%-44s %6d/%d fallos  %s\n", m.name, bad, runs, expected ? "como se esperaba" : m.bug == Bug::None ? "<<< FALLA" : "sin detectar: hacen falta mas corridas");
        if (m.bug == Bug::None) {
            std::printf("    purgas=%lld restauraciones=%lld conciliaciones=%lld aplazadas=%lld entre-nodos=%lld inutiles=%lld copias=%lld llegadas-tarde=%lld\n",
                        purged, restored, reconciled, deferred, conflicts, useless, copied, late);
        }
        for (auto& w : why) std::printf("    %6d  %s\n", w.second, w.first.c_str());
        if (bad) std::printf("    primera semilla: %llu\n", (unsigned long long)example);
    });
    for (auto& t : threads) t.join();
    return status;
}
