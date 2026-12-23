/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Copyright 2026 Pedro Maló
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 *  WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 *  MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 *  ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 *  WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 *  ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 *  OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *
 */

// The critical path's connections routed again one at a time, the slowest first (pmnmalo/Silinx#2982; Silinx's own
// router did the same, #662, #651): on free wires, else on less critical nets' wires, those nets then routed again
// around it, else the connection's whole net; when none gains, a lookahead: one connection made faster though another
// path gets longer, then the changes that gain from there. The timing analysis runs after each change, which is kept
// only when the worst clock ends faster, or as fast with that connection faster, and no other constraint is lost;
// otherwise every net goes back as it was. Each step leaves a legal routing. No random numbers: the same routing in,
// the same out.

#include "polish.h"

#include <algorithm>
#include <chrono>
#include <queue>

#include "log.h"
#include "timing.h"
#include "util.h"

NEXTPNR_NAMESPACE_BEGIN

namespace {

struct Conn
{
    NetInfo *net;
    store_index<PortRef> user;
};

struct Score
{
    float worst = 0;                // the worst clock's achieved frequency over its constraint
    dict<IdString, float> clocks;   // each clock's
    delay_t cross = 0;              // the longest path between clocks
    std::vector<CellPortKey> path;  // the worst clock's critical path: its routed connections' sinks
};

struct SavedNet
{
    NetInfo *net;
    std::vector<std::pair<WireId, PipMap>> wires;
};

struct Polish
{
    Context *ctx;
    const PolishCfg &cfg;
    TimingAnalyser tmg;
    dict<CellPortKey, Conn> conns;
    dict<CellPortKey, delay_t> delays; // of the routing as it is
    dict<CellPortKey, float> crits;    // of the last routing kept
    int64_t visits = 0;
    int analyses = 0;

    Polish(Context *ctx, const PolishCfg &cfg) : ctx(ctx), cfg(cfg), tmg(ctx) {}

    // Silinx's delay per extra branch a net takes off a wire
    delay_t branch_delay(const NetInfo *net, WireId w) const
    {
        bool at_source;
        return cfg.load(net, w, at_source);
    }

    // ------------------------------------------------------------------ a net's tree
    struct TreeWire
    {
        delay_t delay = -1; // from the source, the loads on the way counted
        int kids = 0;
        float below = 0; // the most critical load at or below it
    };
    typedef dict<WireId, TreeWire> Tree;

    delay_t tree_delay(const NetInfo *net, Tree &tree, WireId w) const
    {
        std::vector<WireId> up;
        WireId c = w;
        while (tree.at(c).delay < 0 && net->wires.at(c).pip != PipId()) {
            up.push_back(c);
            c = ctx->getPipSrcWire(net->wires.at(c).pip);
        }
        if (tree.at(c).delay < 0)
            tree.at(c).delay = 0;
        for (auto it = up.rbegin(); it != up.rend(); ++it) {
            const TreeWire &p = tree.at(c);
            delay_t d = p.delay + branch_delay(net, c) * std::max(0, p.kids - 1) +
                        ctx->getPipDelay(net->wires.at(*it).pip).maxDelay() + ctx->getWireDelay(*it).maxDelay();
            tree.at(*it).delay = d;
            c = *it;
        }
        return tree.at(w).delay;
    }

    Tree tree_of(const NetInfo *net, bool with_crit) const
    {
        Tree tree;
        for (auto &w : net->wires) {
            tree[w.first];
            if (w.second.pip == PipId())
                continue;
            WireId from = ctx->getPipSrcWire(w.second.pip);
            bool at_source = false;
            if (net->wires.count(from))
                cfg.load(net, from, at_source);
            if (cfg.is_branch(w.second.pip, at_source))
                tree[from].kids++;
        }
        if (with_crit)
            for (auto &usr : net->users) {
                float c = crit(CellPortKey(usr));
                for (WireId w : ctx->getNetinfoSinkWires(net, usr))
                    while (net->wires.count(w)) {
                        auto &t = tree.at(w);
                        t.below = std::max(t.below, c);
                        PipId pip = net->wires.at(w).pip;
                        if (pip == PipId())
                            break;
                        w = ctx->getPipSrcWire(pip);
                    }
            }
        return tree;
    }

    float crit(const CellPortKey &k) const
    {
        auto it = crits.find(k);
        return it == crits.end() ? 0.0f : std::min(it->second, 0.99f);
    }

    void time_net(NetInfo *net)
    {
        Tree tree = tree_of(net, false);
        for (auto &usr : net->users) {
            CellPortKey key(usr);
            if (!conns.count(key))
                continue;
            delay_t d = 0;
            for (WireId w : ctx->getNetinfoSinkWires(net, usr))
                if (net->wires.count(w))
                    d = std::max(d, tree_delay(net, tree, w));
            delays[key] = d;
            tmg.set_route_delay(key, DelayPair(d));
        }
    }

    // ------------------------------------------------------------------ the analysis
    Score analyse()
    {
        analyses++;
        tmg.run(false, false, false, true);
        Score s;
        auto &r = tmg.get_timing_result();
        s.worst = std::numeric_limits<float>::max();
        IdString worst;
        for (auto &c : r.clock_fmax) {
            float q = c.second.achieved / c.second.constraint;
            s.clocks[c.first] = q;
            if (q < s.worst) {
                s.worst = q;
                worst = c.first;
            }
        }
        for (auto &p : r.xclock_paths) {
            delay_t d = 0;
            for (auto &seg : p.segments)
                d += seg.delay;
            s.cross = std::max(s.cross, d);
        }
        if (worst != IdString())
            for (auto &seg : r.clock_paths.at(worst).segments)
                if (seg.type == CriticalPath::Segment::Type::ROUTING) {
                    CellPortKey key(seg.to.first, seg.to.second);
                    if (conns.count(key))
                        s.path.push_back(key);
                }
        std::stable_sort(s.path.begin(), s.path.end(),
                         [&](const CellPortKey &a, const CellPortKey &b) { return delays.at(a) > delays.at(b); });
        return s;
    }

    void keep_crits()
    {
        for (auto &c : conns)
            crits[c.first] = tmg.get_criticality(c.first);
    }

    static bool faster(const Score &a, const Score &b) { return a.worst > b.worst * 1.000001f; }

    // a clock that met its constraint loses it, or the longest path between clocks gets longer
    static bool breaks(const Score &a, const Score &b)
    {
        if (a.cross > b.cross)
            return true;
        for (auto &c : b.clocks)
            if (c.second >= 1.0f && a.clocks.at(c.first) < 1.0f)
                return true;
        return false;
    }

    // ------------------------------------------------------------------ changes, and back
    SavedNet save(NetInfo *net) const
    {
        SavedNet s{net, {}};
        for (auto &w : net->wires)
            s.wires.emplace_back(w.first, w.second);
        return s;
    }
    void unbind_all(NetInfo *net)
    {
        std::vector<WireId> ws;
        for (auto &w : net->wires)
            ws.push_back(w.first);
        for (WireId w : ws)
            ctx->unbindWire(w);
    }
    void restore(const std::vector<SavedNet> &saved)
    {
        for (auto &s : saved)
            unbind_all(s.net);
        for (auto &s : saved) {
            for (auto &w : s.wires)
                if (w.second.pip == PipId())
                    ctx->bindWire(w.first, s.net, w.second.strength);
                else
                    ctx->bindPip(w.second.pip, s.net, w.second.strength);
        }
        for (auto &s : saved)
            time_net(s.net);
    }

    bool movable(const NetInfo *net) const
    {
        return net->constant_value == IdString() && net->driver.cell != nullptr && fixed.count(net->name) == 0;
    }
    pool<IdString> fixed; // the nets with wires bound before the router (the global clocks)

    // the wires of a net no load needs any more, from its ends up
    void trim(NetInfo *net)
    {
        pool<WireId> needed;
        for (auto &usr : net->users)
            for (WireId w : ctx->getNetinfoSinkWires(net, usr))
                while (net->wires.count(w) && needed.insert(w).second) {
                    PipId pip = net->wires.at(w).pip;
                    if (pip == PipId())
                        break;
                    w = ctx->getPipSrcWire(pip);
                }
        needed.insert(ctx->getNetinfoSourceWire(net));
        std::vector<WireId> drop;
        for (auto &w : net->wires)
            if (!needed.count(w.first))
                drop.push_back(w.first);
        for (WireId w : drop)
            ctx->unbindWire(w);
    }

    // a load whose way to the source is cut
    bool cut(const NetInfo *net, WireId w) const
    {
        WireId src = ctx->getNetinfoSourceWire(net);
        while (w != src) {
            auto it = net->wires.find(w);
            if (it == net->wires.end() || it->second.pip == PipId())
                return true;
            w = ctx->getPipSrcWire(it->second.pip);
        }
        return !net->wires.count(src);
    }

    // the wires left hanging below a cut unbound
    void drop_cut(NetInfo *net)
    {
        std::vector<WireId> drop;
        for (auto &w : net->wires)
            if (cut(net, w.first))
                drop.push_back(w.first);
        for (WireId w : drop)
            ctx->unbindWire(w);
    }

    // ------------------------------------------------------------------ the search
    struct Visit
    {
        delay_t cost;
        PipId pip;
        bool done;
    };
    struct Queued
    {
        delay_t total, cost;
        int order;
        WireId wire;
        bool operator<(const Queued &o) const { return total != o.total ? total > o.total : order > o.order; }
    };

    // the way from a net's tree to one of its loads, on free wires, or with `victims` on other nets' too, which it
    // fills: the cost c x the delay, the loads of a new branch counted, and (1 - c) x 0.3 ns a wire (Silinx's)
    bool route(NetInfo *net, WireId dst, float c, std::vector<NetInfo *> *victims)
    {
        Tree tree = tree_of(net, true);
        dict<WireId, Visit> seen;
        std::priority_queue<Queued> queue;
        int order = 0;
        const delay_t per_wire = delay_t((1.0f - c) * 300);
        auto togo = [&](WireId w) { return delay_t(c * ctx->estimateDelay(w, dst)); };
        for (auto &t : tree) {
            delay_t d = tree_delay(net, tree, t.first), br = branch_delay(net, t.first);
            delay_t cost = delay_t(c * (d + br * t.second.kids)) + (t.second.kids ? delay_t(br * t.second.below) : 0);
            seen[t.first] = Visit{cost, PipId(), false};
            queue.push(Queued{cost + togo(t.first), cost, order++, t.first});
        }
        int64_t cap = visits + 40000;
        bool found = false;
        while (!queue.empty() && visits < cap) {
            Queued q = queue.top();
            queue.pop();
            auto &v = seen.at(q.wire);
            if (v.done || v.cost != q.cost)
                continue;
            v.done = true;
            visits++;
            if (q.wire == dst) {
                found = true;
                break;
            }
            for (PipId pip : ctx->getPipsDownhill(q.wire)) {
                WireId next = ctx->getPipDstWire(pip);
                if (tree.count(next))
                    continue;
                delay_t extra = 0;
                NetInfo *owner = ctx->getBoundWireNet(next);
                if (owner == nullptr) {
                    if (!ctx->checkWireAvail(next) || !ctx->checkPipAvail(pip))
                        continue;
                } else {
                    if (victims == nullptr || owner == net || !movable(owner) || !cfg.pip_ok(pip) ||
                        owner->wires.at(next).strength > STRENGTH_STRONG || owner->wires.at(next).pip == PipId())
                        continue;
                    extra = cfg.steal;
                }
                delay_t cost = q.cost + per_wire + extra +
                               delay_t(c * (ctx->getPipDelay(pip).maxDelay() + ctx->getWireDelay(next).maxDelay()));
                auto it = seen.find(next);
                if (it != seen.end() && (it->second.done || it->second.cost <= cost))
                    continue;
                seen[next] = Visit{cost, pip, false};
                queue.push(Queued{cost + togo(next), cost, order++, next});
            }
        }
        if (!found)
            return false;
        std::vector<PipId> way;
        for (WireId w = dst; seen.at(w).pip != PipId(); w = ctx->getPipSrcWire(seen.at(w).pip)) {
            way.push_back(seen.at(w).pip);
            if (victims != nullptr) {
                NetInfo *owner = ctx->getBoundWireNet(w);
                if (owner != nullptr && std::find(victims->begin(), victims->end(), owner) == victims->end())
                    victims->push_back(owner);
            }
        }
        std::reverse(way.begin(), way.end());
        if (victims != nullptr) {
            if (int(victims->size()) > cfg.steal_nets)
                return false;
            for (NetInfo *v : *victims)
                stolen.push_back(save(v));
            for (PipId pip : way)
                if (ctx->getBoundWireNet(ctx->getPipDstWire(pip)) != nullptr)
                    ctx->unbindWire(ctx->getPipDstWire(pip));
        }
        for (PipId pip : way)
            ctx->bindPip(pip, net, STRENGTH_WEAK);
        return true;
    }
    std::vector<SavedNet> stolen;

    // a net's loads left unrouted, the most critical first, on free wires
    bool complete(NetInfo *net)
    {
        WireId src = ctx->getNetinfoSourceWire(net);
        if (!net->wires.count(src))
            ctx->bindWire(src, net, STRENGTH_WEAK);
        std::vector<std::pair<float, WireId>> left;
        for (auto &usr : net->users)
            for (WireId w : ctx->getNetinfoSinkWires(net, usr))
                if (!net->wires.count(w))
                    left.emplace_back(crit(CellPortKey(usr)), w);
        std::stable_sort(left.begin(), left.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
        for (auto &l : left)
            if (!net->wires.count(l.second) && !route(net, l.second, l.first, nullptr))
                return false;
        return true;
    }

    // ------------------------------------------------------------------ the moves
    bool keeps(const Score &now, const Score &was, delay_t d, delay_t was_d, bool force) const
    {
        if (force)
            return d < was_d;
        if (breaks(now, was))
            return false;
        return faster(now, was) || (!faster(was, now) && d < was_d);
    }

    enum Move
    {
        FREE,
        STEAL,
        NET
    };

    bool attempt(Move move, const CellPortKey &key, Score &score, bool force = false)
    {
        const Conn &conn = conns.at(key);
        NetInfo *net = conn.net;
        const PortRef &usr = net->users.at(conn.user);
        if (!movable(net) || visits > cfg.max_visits)
            return false;
        auto sinks = ctx->getNetinfoSinkWires(net, usr);
        std::vector<WireId> dsts;
        for (WireId w : sinks)
            dsts.push_back(w);
        if (dsts.size() != 1)
            return false;
        delay_t was = delays.at(key);
        std::vector<SavedNet> saved{save(net)};
        stolen.clear();
        bool ok;
        if (move == NET) {
            unbind_all(net);
            ok = complete(net);
        } else {
            // (its own branch only: a load of the net below this one's pin stays, the pin then not moved)
            for (auto &w : net->wires)
                if (w.second.pip != PipId() && ctx->getPipSrcWire(w.second.pip) == dsts[0])
                    return false;
            ctx->unbindWire(dsts[0]);
            trim(net);
            std::vector<NetInfo *> victims;
            ok = route(net, dsts[0], 0.99f, move == STEAL ? &victims : nullptr);
            if (ok && move == STEAL && victims.empty())
                ok = false; // (the free wires' move was that one)
            for (NetInfo *v : victims) {
                if (!ok)
                    break;
                drop_cut(v);
                ok = complete(v);
                trim(v);
            }
        }
        for (auto &s : stolen)
            saved.push_back(s);
        if (ok) {
            for (auto &s : saved)
                time_net(s.net);
            // (one connection of its net faster is the point of the first two moves: no analysis without it)
            if (move == NET || delays.at(key) < was) {
                Score now = analyse();
                if (keeps(now, score, delays.at(key), was, force)) {
                    keep_crits();
                    score = now;
                    return true;
                }
            }
        }
        restore(saved);
        return false;
    }

    bool step(Score &score)
    {
        const std::vector<CellPortKey> path = score.path;
        for (Move m : {FREE, STEAL, NET})
            for (auto &key : path)
                if (attempt(m, key, score))
                    return true;
        return false;
    }

    bool lookahead(Score &score)
    {
        const Score was = score;
        for (size_t i = 0; i < std::min<size_t>(3, was.path.size()); i++) {
            std::vector<SavedNet> all;
            for (auto &n : ctx->nets)
                if (movable(n.second.get()))
                    all.push_back(save(n.second.get()));
            Score now = was;
            bool on = attempt(FREE, was.path[i], now, true) || attempt(STEAL, was.path[i], now, true);
            for (int j = 0; on && j < cfg.lookahead && (!faster(now, was) || breaks(now, was)); j++)
                on = step(now);
            if (faster(now, was) && !breaks(now, was)) {
                score = now;
                return true;
            }
            restore(all);
            analyse();
            keep_crits();
        }
        return false;
    }

    void run()
    {
        auto start = std::chrono::high_resolution_clock::now();
        for (auto &n : ctx->nets) {
            NetInfo *net = n.second.get();
            for (auto &w : net->wires)
                if (w.second.strength > STRENGTH_STRONG)
                    fixed.insert(net->name);
            if (net->driver.cell == nullptr || net->wires.empty() || !movable(net))
                continue;
            for (auto usr : net->users.enumerate())
                conns[CellPortKey(usr.value)] = Conn{net, usr.index};
        }
        tmg.setup_only = false;
        tmg.with_clock_skew = true;
        tmg.setup();
        for (auto &n : ctx->nets)
            if (movable(n.second.get()) && !n.second->wires.empty())
                time_net(n.second.get());
        Score score = analyse();
        if (score.clocks.empty()) {
            log_info("Critical path polish: no clock.\n");
            return;
        }
        keep_crits();
        const float before = score.worst;
        // (a change that leaves the period as it is makes room for the next: at most `stale` of them in a row)
        int kept = 0, stale = 0;
        float best = score.worst;
        while (kept < cfg.changes && stale < cfg.stale && visits < cfg.max_visits &&
               (step(score) || (cfg.lookahead > 0 && lookahead(score)))) {
            kept++;
            stale = score.worst > best * 1.000001f ? 0 : stale + 1;
            best = std::max(best, score.worst);
        }
        log_info("Critical path polish: %d changes, the worst clock %.2f %% faster, %d timing analyses, %lld wires "
                 "visited, %.02fs.\n",
                 kept, 100.0f * (score.worst / before - 1.0f), analyses, (long long)visits,
                 std::chrono::duration<float>(std::chrono::high_resolution_clock::now() - start).count());
    }
};

} // namespace

void polish_critical_path(Context *ctx, const PolishCfg &cfg)
{
    Polish polish(ctx, cfg);
    polish.run();
}

NEXTPNR_NAMESPACE_END
