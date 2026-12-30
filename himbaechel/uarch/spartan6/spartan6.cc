/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Copyright (C) 2026  Pedro Maló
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

// Spartan-6: places and routes a design of whole sites: SLICEX / SLICEL / SLICEM, IOB, BUFGMUX, RAMB16BWER / RAMB8BWER,
// DSP48A1 and TIEOFF cells, whose ports are the sites' pins. Yosys's netlist is packed into them here (pack.cc, as
// Silinx's Map packs it), its pads and global buffers placed by Silinx's rules (pads.cc); a netlist of sites is Silinx's
// own Map's. Silinx writes the sites' settings once they are placed and routed (its fpga/s6/xdl.js). The chip database
// has one BEL per site (gen/s6_gen.py).
//
// A cell's parameters, from Silinx:
//   TMG: its timing arcs, ';' between them: 'c from to ps' (combinational), 's pin clock ps' (setup), 'q pin clock ps'
//     (clock to out), 'k clock r|f' (a clock pin and its active edge);
//   CHAIN_NEXT: the cell above it in a chain (a carry chain: COUT -> CIN; a DSP48A1 cascade: PCOUT0 -> PCIN0);
//   GENERAL_OK: a pad's buffer whose clock may leave the dedicated paths (a pad no dedicated path leaves).
// Its attribute BEL fixes it there; with --no-place, all of them do.

#include <regex>
#include <sstream>

#include "log.h"
#include "nextpnr.h"
#include "util.h"

#include "himbaechel_helpers.h"
#include "placer_heap.h"
#include "crossings.h"
#include "pack.h"
#include "pads.h"

#define GEN_INIT_CONSTIDS
#define HIMBAECHEL_CONSTIDS "uarch/spartan6/constids.inc"
#define HIMBAECHEL_UARCH spartan6
#include "himbaechel_constids.h"

NEXTPNR_NAMESPACE_BEGIN

namespace {

// a PIP's flags (gen/s6_gen.py)
constexpr uint32_t FLAG_GENERAL = 1, FLAG_RT_FREE = 2, FLAG_RT_OWN = 4;
constexpr int FLAG_SITE_SHIFT = 8;

struct CellTiming
{
    dict<std::pair<IdString, IdString>, delay_t> comb;
    dict<IdString, std::pair<IdString, delay_t>> setup, clock_out;
    dict<IdString, bool> clocks;   // the clock pins: rising?
    pool<IdString> comb_in, comb_out;
};

struct Spartan6Impl : HimbaechelAPI
{
    std::string device;
    HimbaechelHelpers h;
    dict<IdString, CellTiming> timing;
    dict<IdString, std::vector<CellInfo *>> chains;   // by the cluster's root, bottom first
    mutable dict<BelId, BelId> next_cache;
    pool<IdString> restricted;                        // the nets kept off the general interconnect
    dict<std::tuple<int, int, int>, std::pair<NetInfo *, int>> rt_use;   // a route-through's site -> its net, its PIPs
    s6::Pads pads;
    s6::Crossings crossings;   // where the general interconnect crosses (router 2's bounding boxes)
    bool packed = false;   // Yosys's netlist, packed here

    Spartan6Impl(const std::string &device) : device(device) {}
    ~Spartan6Impl() {};

    po::options_description getUArchOptions() override
    {
        po::options_description specific("Spartan-6 specific options");
        specific.add_options()("refine-temp", po::value<float>(),
                               "the annealing refinement after HeAP: its temperature (default 0.01)");
        specific.add_options()("refine-diameter", po::value<int>(),
                               "the annealing refinement after HeAP: its moves' reach, in tiles (default 40)");
        specific.add_options()("refine-passes", po::value<int>(),
                               "the annealing refinement after HeAP: its passes per temperature (default 60)");
        specific.add_options()("refine-critexp", po::value<float>(),
                               "the annealing refinement after HeAP: its criticality exponent (default 4)");
        return specific;
    }

    void init_database(Arch *arch) override
    {
        init_uarch_constids(arch);
        // xc6slx16csg324-3: the part's database, its package, its speed grade
        std::smatch m;
        if (!std::regex_match(device, m, std::regex("(xc6slx[0-9]+)([a-z]+[0-9]+)(?:-([0-9][a-zA-Z]?))?")))
            log_error("Unknown Spartan-6 device '%s' (e.g. xc6slx16csg324-3).\n", device.c_str());
        arch->load_chipdb(stringf("spartan6/chipdb-%s.bin", m[1].str().c_str()));
        std::string pkg = m[2].str();
        for (auto &c : pkg)
            c = toupper(c);
        arch->set_package(pkg);
        std::string grade = "3";
        if (m[3].matched) {
            std::string req = m[3].str();
            IdString req_id = arch->id(req);
            for (const auto &sg : arch->chip_info->speed_grades) {
                if (IdString(sg.name) == req_id) {
                    grade = req;
                    break;
                }
            }
        }
        arch->set_speed_grade(grade);
    }

    void init(Context *ctx) override
    {
        h.init(ctx);
        HimbaechelAPI::init(ctx);
        pads.init(ctx);
    }

    // ------------------------------------------------------------------ the design
    void read_timing(CellInfo *ci)
    {
        auto it = ci->params.find(id_TMG);
        if (it == ci->params.end())
            return;
        std::istringstream arcs(it->second.as_string());
        std::string arc;
        CellTiming &t = timing[ci->name];
        while (std::getline(arcs, arc, ';')) {
            std::istringstream f(arc);
            std::string kind, a, b;
            int d = 0;
            f >> kind >> a >> b >> d;
            if (kind == "c") {
                t.comb[std::make_pair(ctx->id(a), ctx->id(b))] = d;
                t.comb_in.insert(ctx->id(a));
                t.comb_out.insert(ctx->id(b));
            } else if (kind == "s")
                t.setup[ctx->id(a)] = std::make_pair(ctx->id(b), delay_t(d));
            else if (kind == "q")
                t.clock_out[ctx->id(a)] = std::make_pair(ctx->id(b), delay_t(d));
            else if (kind == "k")
                t.clocks[ctx->id(a)] = b == "r";
            else if (!kind.empty())
                log_error("%s: the timing arc '%s'\n", ctx->nameOf(ci), arc.c_str());
        }
    }

    // the cell a chain's CHAIN_NEXT names (a string parameter: its trailing space kept)
    IdString chain_next(const Property &p) const
    {
        std::string s = p.as_string();
        if (!s.empty() && s.back() == ' ')
            s.pop_back();
        return ctx->id(s);
    }

    void pack() override
    {
        // Yosys's netlist: packed into sites here (pack.cc); a netlist of sites: Silinx's Map's
        // (and its pads and global buffers placed, as Silinx placed them: pads.cc)
        if (!s6::is_site_netlist(ctx)) {
            s6::pack_netlist(ctx);
            s6::place_pads(ctx, pads);
            packed = true;
        }
        dict<IdString, CellInfo *> below;
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            read_timing(ci);
            auto bel = ci->attrs.find(id_BEL);
            if (bel != ci->attrs.end()) {
                BelId b = ctx->getBelByNameStr(bel->second.as_string());
                if (b == BelId() || !isValidBelForCellType(ci->type, b))
                    log_error("%s (%s): cannot be on '%s'.\n", ctx->nameOf(ci), ci->type.c_str(ctx), bel->second.as_string().c_str());
                ctx->bindBel(b, ci, STRENGTH_USER);
                ci->attrs.erase(id_BEL);
            }
            auto next = ci->params.find(id_CHAIN_NEXT);
            if (next != ci->params.end())
                below[chain_next(next->second)] = ci;
        }
        // the chains: clusters whose places follow the dedicated wires (getClusterPlacement)
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            if (!ci->params.count(id_CHAIN_NEXT) || below.count(ci->name))
                continue;
            std::vector<CellInfo *> chain;
            for (CellInfo *c = ci; c;) {
                chain.push_back(c);
                auto next = c->params.find(id_CHAIN_NEXT);
                c = next == c->params.end() ? nullptr : ctx->cells.at(chain_next(next->second)).get();
            }
            ci->cluster = ci->name;
            ci->constr_abs_z = false;
            for (size_t k = 1; k < chain.size(); k++) {
                CellInfo *c = chain[k];
                ci->constr_children.push_back(c);
                c->cluster = ci->name;
                // (an estimate for the placer's spreading: one a tile up the column)
                c->constr_x = 0;
                c->constr_y = -int(k);
                c->constr_z = 0;
                c->constr_abs_z = false;
            }
            chains[ci->name] = chain;
        }
        if (!chains.empty())
            log_info("%d chain(s) of sites.\n", int(chains.size()));
    }

    // ------------------------------------------------------------------ the sites a cell fits
    // a SLICEX cell fits any slice, a SLICEL one a SLICEL or a SLICEM, a SLICEM one a SLICEM
    bool isValidBelForCellType(IdString cell_type, BelId bel) const override
    {
        IdString b = ctx->getBelType(bel);
        if (cell_type == id_SLICEX)
            return b.in(id_SLICEX, id_SLICEL, id_SLICEM);
        if (cell_type == id_SLICEL)
            return b.in(id_SLICEL, id_SLICEM);
        // (an IOB of a packed netlist on a bonded pad; Silinx's own Map fixes its IOBs there, and HeAP's spreading counts
        // the BELs a cell fits: its placements as before)
        if (cell_type == id_IOB)
            return b == id_IOB && (!packed || pads.bonded(bel));
        return b == cell_type;
    }

    BelBucketId getBelBucketForBel(BelId bel) const override
    {
        IdString b = ctx->getBelType(bel);
        return b.in(id_SLICEX, id_SLICEL, id_SLICEM) ? id_SLICE : b;
    }

    BelBucketId getBelBucketForCellType(IdString cell_type) const override
    {
        return cell_type.in(id_SLICEX, id_SLICEL, id_SLICEM) ? id_SLICE : cell_type;
    }

    // an IOB: the other I/Os of its bank of one VCCO (their I/O standards')
    bool bank_ok(BelId bel, const CellInfo *ci, bool explain_invalid) const
    {
        int v = s6::vcco_of(s6::iostandard(ctx, ci)), bank = pads.bank.at(bel);
        if (v == 0)
            return true;
        for (BelId other : pads.pads) {
            const CellInfo *oc = other == bel || pads.bank.at(other) != bank ? nullptr : ctx->getBoundBelCell(other);
            int ov = oc ? s6::vcco_of(s6::iostandard(ctx, oc)) : 0;
            if (ov && ov != v) {
                if (explain_invalid)
                    log_nonfatal_error("%s: bank %d's other I/Os need another VCCO\n", ctx->nameOf(ci), bank);
                return false;
            }
        }
        return true;
    }

    // a slice cell on a slice its type fits (the bucket SLICE holds all three: HeAP's legaliser tries a bucket's BELs
    // with this check only, and left a SLICEM cell on a SLICEL, where the annealing refinement then looked for ever for a
    // SLICEM near it: Silinx's micro80 on the Atlys, its block RAMs placed by nextpnr, #3137); a block RAM tile: one
    // RAMB16BWER or two RAMB8BWER
    bool isBelLocationValid(BelId bel, bool explain_invalid) const override
    {
        IdString type = ctx->getBelType(bel);
        CellInfo *bound = ctx->getBoundBelCell(bel);
        if (bound && !isValidBelForCellType(bound->type, bel)) {
            if (explain_invalid)
                log_nonfatal_error("%s (%s) cannot be on a %s\n", ctx->nameOf(bound), bound->type.c_str(ctx), type.c_str(ctx));
            return false;
        }
        if (type == id_IOB) {
            const CellInfo *ci = ctx->getBoundBelCell(bel);
            return !ci || !packed || !pads.bonded(bel) || bank_ok(bel, ci, explain_invalid);
        }
        if (!type.in(id_RAMB16BWER, id_RAMB8BWER) || !bound)
            return true;
        Loc l = ctx->getBelLocation(bel);
        for (BelId other : ctx->getBelsByTile(l.x, l.y))
            if (ctx->getBelType(other).in(id_RAMB16BWER, id_RAMB8BWER) && ctx->getBelType(other) != type && ctx->getBoundBelCell(other)) {
                if (explain_invalid)
                    log_nonfatal_error("%s: a block RAM tile takes a RAMB16BWER or RAMB8BWERs\n", ctx->nameOf(ctx->getBoundBelCell(bel)));
                return false;
            }
        return true;
    }

    // the site a chain's next stage is on: the BEL of the same type family whose `in` pin `out` reaches
    BelId next_in_chain(BelId bel, IdString out, IdString in) const
    {
        auto it = next_cache.find(bel);
        if (it != next_cache.end())
            return it->second;
        BelId found;
        auto pin_at = [&](WireId w) {
            for (auto bp : ctx->getWireBelPins(w))
                if (bp.pin == in)
                    found = bp.bel;
        };
        WireId o = ctx->getBelPinWire(bel, out);
        if (o != WireId()) {
            pin_at(o);
            for (PipId p : ctx->getPipsDownhill(o))
                if (found == BelId())
                    pin_at(ctx->getPipDstWire(p));
        }
        next_cache[bel] = found;
        return found;
    }

    bool getClusterPlacement(ClusterId cluster, BelId root_bel, std::vector<std::pair<CellInfo *, BelId>> &placement) const override
    {
        auto it = chains.find(cluster);
        if (it == chains.end())
            return HimbaechelAPI::getClusterPlacement(cluster, root_bel, placement);
        placement.clear();
        BelId b = root_bel;
        for (CellInfo *c : it->second) {
            if (b == BelId() || !isValidBelForCellType(c->type, b))
                return false;
            placement.emplace_back(c, b);
            b = c->type == id_DSP48A1 ? next_in_chain(b, id_PCOUT0, id_PCIN0) : next_in_chain(b, id_COUT, id_CIN);
        }
        return true;
    }

    // ------------------------------------------------------------------ routing
    // The global clocks run on the global network and a pad into its global buffer on its dedicated path, unless a sink
    // is on the general interconnect (a clock read by a LUT) or Silinx says the pad has none.
    bool on_general(WireId w) const
    {
        for (PipId p : ctx->getPipsUphill(w))
            if (chip_pip_info(ctx->chip_info, p).flags & FLAG_GENERAL)
                return true;
        return false;
    }

    void preRoute() override
    {
        // Split undriven $s6_gnd / $s6_vcc constant nets onto per-tile TIEOFF drivers
        // so router2 routes constant pins alongside signal nets and avoids bounce-wire starvation.
        dict<std::pair<int, int>, std::pair<BelId, CellInfo *>> tieoffs;
        for (BelId b : ctx->getBels()) {
            if (ctx->getBelType(b) != id_TIEOFF)
                continue;
            Loc l = ctx->getBelLocation(b);
            tieoffs[{l.x, l.y}] = {b, ctx->getBoundBelCell(b)};
        }

        auto find_tieoff_tile = [&](WireId w, int &tx, int &ty) -> bool {
            for (PipId p : ctx->getPipsUphill(w)) {
                Loc l = ctx->getPipLocation(p);
                if (tieoffs.count({l.x, l.y})) {
                    tx = l.x;
                    ty = l.y;
                    return true;
                }
            }
            int wx = 0, wy = 0;
            tile_xy(ctx->chip_info, w.tile, wx, wy);
            if (tieoffs.count({wx, wy})) {
                tx = wx;
                ty = wy;
                return true;
            }
            for (PipId p : ctx->getPipsUphill(w)) {
                WireId src = ctx->getPipSrcWire(p);
                for (PipId p2 : ctx->getPipsUphill(src)) {
                    Loc l = ctx->getPipLocation(p2);
                    if (tieoffs.count({l.x, l.y})) {
                        tx = l.x;
                        ty = l.y;
                        return true;
                    }
                }
            }
            return false;
        };

        dict<std::tuple<int, int, bool>, pool<WireId>> tie_reach_cache;
        auto tie_reaches_local = [&](BelId tie_bel, IdString tie_pin, int tx, int ty, bool is_vcc, WireId target) -> bool {
            auto ckey = std::make_tuple(tx, ty, is_vcc);
            auto it = tie_reach_cache.find(ckey);
            if (it == tie_reach_cache.end()) {
                pool<WireId> &reach = tie_reach_cache[ckey];
                WireId src = ctx->getBelPinWire(tie_bel, tie_pin);
                if (src != WireId()) {
                    std::vector<std::pair<WireId, int>> q;
                    q.emplace_back(src, 0);
                    reach.insert(src);
                    for (size_t qi = 0; qi < q.size(); qi++) {
                        auto [u, d] = q[qi];
                        if (d >= 5)
                            continue;
                        for (PipId p : ctx->getPipsDownhill(u)) {
                            Loc l = ctx->getPipLocation(p);
                            if (l.x != tx || l.y != ty)
                                continue;
                            WireId dst = ctx->getPipDstWire(p);
                            if (dst != WireId() && reach.insert(dst).second)
                                q.emplace_back(dst, d + 1);
                        }
                    }
                }
                it = tie_reach_cache.find(ckey);
            }
            return it->second.count(target) != 0;
        };

        auto find_nearest_slice = [&](int cx, int cy) -> BelId {
            BelId best;
            int best_dist = std::numeric_limits<int>::max();
            for (BelId b : ctx->getBels()) {
                if (!ctx->getBelType(b).in(id_SLICEX, id_SLICEL, id_SLICEM) || ctx->getBoundBelCell(b))
                    continue;
                Loc l = ctx->getBelLocation(b);
                int d = std::abs(l.x - cx) + std::abs(l.y - cy);
                if (d < best_dist) {
                    best_dist = d;
                    best = b;
                    if (d == 0)
                        break;
                }
            }
            return best;
        };

        IdString id_s6_gnd = ctx->id("$s6_gnd"), id_s6_vcc = ctx->id("$s6_vcc");
        IdString id_hard0 = ctx->id("HARD0"), id_hard1 = ctx->id("HARD1");
        IdString id_a = ctx->id("A"), id_silinx_pack = ctx->id("SILINX_PACK");
        std::vector<IdString> empty_const_nets;
        for (bool is_vcc : {false, true}) {
            IdString cname = is_vcc ? id_s6_vcc : id_s6_gnd;
            auto nit = ctx->nets.find(cname);
            if (nit == ctx->nets.end())
                continue;
            NetInfo *ni = nit->second.get();
            if (ni->driver.cell)
                continue;

            std::vector<std::pair<CellInfo *, IdString>> sinks;
            for (auto &usr : ni->users)
                sinks.emplace_back(usr.cell, usr.port);

            dict<std::pair<int, int>, NetInfo *> local_nets;
            dict<std::pair<int, int>, NetInfo *> lut_const_nets;
            IdString tie_pin = is_vcc ? id_hard1 : id_hard0;
            for (auto &[ucell, uport] : sinks) {
                if (ucell->bel == BelId())
                    continue;
                WireId sw = ctx->getBelPinWire(ucell->bel, uport);
                if (sw == WireId())
                    continue;
                int tx = 0, ty = 0;
                bool has_tile = find_tieoff_tile(sw, tx, ty);
                bool can_tie = has_tile && tie_reaches_local(tieoffs.at({tx, ty}).first, tie_pin, tx, ty, is_vcc, sw);

                NetInfo *target_net = nullptr;
                if (can_tie) {
                    auto key = std::make_pair(tx, ty);
                    NetInfo *&lni = local_nets[key];
                    if (!lni) {
                        IdString lname = ctx->id(stringf("%s_X%dY%d", is_vcc ? "$s6_vcc" : "$s6_gnd", tx, ty));
                        auto lit = ctx->nets.find(lname);
                        lni = lit != ctx->nets.end() ? lit->second.get() : ctx->createNet(lname);
                        auto &entry = tieoffs.at(key);
                        if (!entry.second) {
                            entry.second = ctx->createCell(ctx->id(stringf("$s6_tieoff_X%dY%d", tx, ty)), id_TIEOFF);
                            ctx->bindBel(entry.first, entry.second, STRENGTH_FIXED);
                        }
                        if (!entry.second->ports.count(tie_pin))
                            entry.second->addOutput(tie_pin);
                        if (entry.second->getPort(tie_pin) != lni) {
                            if (entry.second->getPort(tie_pin))
                                entry.second->disconnectPort(tie_pin);
                            entry.second->connectPort(tie_pin, lni);
                        }
                    }
                    target_net = lni;
                } else {
                    int cx = tx, cy = ty;
                    if (!has_tile) {
                        Loc bl = ctx->getBelLocation(ucell->bel);
                        cx = bl.x;
                        cy = bl.y;
                    }
                    auto key = std::make_pair(cx, cy);
                    NetInfo *&lni = lut_const_nets[key];
                    if (!lni) {
                        BelId sb = find_nearest_slice(cx, cy);
                        if (sb == BelId())
                            log_error("No free SLICE available near X%dY%d for constant-%d LUT.\n", cx, cy, is_vcc ? 1 : 0);
                        IdString lname = ctx->id(stringf("$s6_const%d_X%dY%d", is_vcc ? 1 : 0, cx, cy));
                        auto lit = ctx->nets.find(lname);
                        lni = lit != ctx->nets.end() ? lit->second.get() : ctx->createNet(lname);
                        CellInfo *sc = ctx->createCell(ctx->id(stringf("$s6_const%d_lut_X%dY%d", is_vcc ? 1 : 0, cx, cy)), id_SLICEX);
                        sc->attrs[id_silinx_pack] = std::string(is_vcc ? "o6:A=const:1" : "o6:A=const:0");
                        sc->addOutput(id_a);
                        sc->connectPort(id_a, lni);
                        ctx->bindBel(sb, sc, STRENGTH_FIXED);
                    }
                    target_net = lni;
                }
                ucell->disconnectPort(uport);
                ucell->connectPort(uport, target_net);
            }
            if (!ni->driver.cell && ni->users.entries() == 0)
                empty_const_nets.push_back(cname);
        }
        for (IdString n : empty_const_nets)
            ctx->nets.erase(n);
        ctx->assignArchInfo();

        for (auto &n : ctx->nets) {
            NetInfo *ni = n.second.get();
            CellInfo *d = ni->driver.cell;
            if (!d || ni->users.entries() == 0)
                continue;
            bool pad = d->type == id_IOB && !d->params.count(id_GENERAL_OK) && !(d->bel != BelId() && pads.bonded(d->bel) && pads.bufgs.at(d->bel).empty());
            if (d->type != id_BUFGMUX && !pad)
                continue;
            bool keep = true;
            for (auto &usr : ni->users) {
                if (pad && usr.cell->type != id_BUFGMUX)
                    keep = false;
                for (WireId w : ctx->getNetinfoSinkWires(ni, usr))
                    if (d->type == id_BUFGMUX && on_general(w))
                        keep = false;
            }
            if (keep)
                restricted.insert(ni->name);
        }
        log_info("%d net(s) on the global network or dedicated paths only.\n", int(restricted.size()));
        crossings.init(ctx, FLAG_GENERAL);
    }

    // an arc's box round a part of the die no general wire crosses (crossings.h: the XC6SLX45's hole)
    BoundingBox getRouteBoundingBox(WireId src, WireId dst) const override
    {
        return crossings.widen(HimbaechelAPI::getRouteBoundingBox(src, dst));
    }

    std::tuple<int, int, int> rt_site(PipId pip) const
    {
        Loc l = ctx->getPipLocation(pip);
        return std::make_tuple(l.x, l.y, int(chip_pip_info(ctx->chip_info, pip).flags >> FLAG_SITE_SHIFT));
    }

    bool checkPipAvailForNet(PipId pip, const NetInfo *net) const override
    {
        uint32_t flags = chip_pip_info(ctx->chip_info, pip).flags;
        if ((flags & FLAG_GENERAL) && restricted.count(net->name)) {
            // (but the sinks' own wires)
            WireId dst = ctx->getPipDstWire(pip);
            bool sink = false;
            for (auto &usr : net->users)
                for (WireId w : ctx->getNetinfoSinkWires(net, usr))
                    sink |= w == dst;
            if (!sink)
                return false;
        }
        if (!(flags & (FLAG_RT_FREE | FLAG_RT_OWN)))
            return true;
        auto [x, y, s] = rt_site(pip);
        BelId bel = ctx->getBelByLocation(Loc(x, y, s));
        CellInfo *on_site = bel == BelId() ? nullptr : ctx->getBoundBelCell(bel);
        if (flags & FLAG_RT_OWN)
            return on_site && on_site == net->driver.cell && net->driver.port == id_COUT && !on_site->getPort(id_DMUX);
        if (on_site)
            return false;
        auto it = rt_use.find(std::make_tuple(x, y, s));
        return it == rt_use.end() || it->second.first == net || it->second.second == 0;
    }

    // (router2 asks for each net: router1 asks only checkPipAvail, and would ignore the rules above)
    std::string getDefaultRouter() const override { return "router2"; }

    void notifyPipChange(PipId pip, NetInfo *net) override
    {
        if (!(chip_pip_info(ctx->chip_info, pip).flags & FLAG_RT_FREE))
            return;
        auto &use = rt_use[rt_site(pip)];
        if (net) {
            use.first = net;
            use.second++;
        } else if (--use.second == 0)
            use.first = nullptr;
    }

    // ------------------------------------------------------------------ timing: each cell's own arcs (TMG)
    bool getCellDelay(const CellInfo *cell, IdString fromPort, IdString toPort, DelayQuad &delay) const override
    {
        auto t = timing.find(cell->name);
        if (t == timing.end())
            return false;
        auto it = t->second.comb.find(std::make_pair(fromPort, toPort));
        if (it == t->second.comb.end())
            return false;
        delay = DelayQuad(it->second);
        return true;
    }

    TimingPortClass getPortTimingClass(const CellInfo *cell, IdString port, int &clockInfoCount) const override
    {
        clockInfoCount = 0;
        auto it = timing.find(cell->name);
        if (it == timing.end())
            return TMG_IGNORE;
        const CellTiming &t = it->second;
        if (t.clocks.count(port))
            return TMG_CLOCK_INPUT;
        if (t.setup.count(port)) {
            clockInfoCount = 1;
            return TMG_REGISTER_INPUT;
        }
        if (t.clock_out.count(port)) {
            clockInfoCount = 1;
            return TMG_REGISTER_OUTPUT;
        }
        if (t.comb_in.count(port))
            return TMG_COMB_INPUT;
        if (t.comb_out.count(port))
            return TMG_COMB_OUTPUT;
        return TMG_IGNORE;
    }

    TimingClockingInfo getPortClockingInfo(const CellInfo *cell, IdString port, int index) const override
    {
        const CellTiming &t = timing.at(cell->name);
        TimingClockingInfo info;
        auto s = t.setup.find(port);
        if (s != t.setup.end()) {
            info.clock_port = s->second.first;
            info.setup = DelayPair(s->second.second);
            info.hold = DelayPair(0);
            info.clockToQ = DelayQuad(0);
        } else {
            auto &q = t.clock_out.at(port);
            info.clock_port = q.first;
            info.setup = DelayPair(0);
            info.hold = DelayPair(0);
            info.clockToQ = DelayQuad(q.second);
        }
        auto k = t.clocks.find(info.clock_port);
        info.edge = k != t.clocks.end() && !k->second ? FALLING_EDGE : RISING_EDGE;
        return info;
    }

    // The annealing refinement after HeAP (Silinx #3137): a block RAM or DSP48A1 one of its sparse columns from another,
    // so its moves reach 40 tiles (the default 3 kept each where HeAP's legaliser left it, columns from its logic: the
    // stopwatch on the Atlys missed its 10 ns on every seed), at a temperature that accepts some worse moves, 60 passes,
    // the criticality's exponent 4 (the Spartan-3E's settings, the reach and passes further). Silinx's examples with
    // block RAMs and DSP48A1s (the stopwatch, micro80) on the Nexys3 and the Atlys, by Silinx's timing analysis, the best
    // of 3 seeds in 3 runs: their periods 3 to 8 % shorter than with Silinx's own placement of those blocks, 1 to 13 %
    // shorter than with the default refinement, at about 15 % more run time.
    void configurePlacerHeap(PlacerHeapCfg &cfg) override
    {
        const auto &opts = ctx->args.options;
        cfg.refineTemp = opts.count("refine-temp") ? opts["refine-temp"].as<float>() : 1e-2;
        cfg.refineDiameter = opts.count("refine-diameter") ? opts["refine-diameter"].as<int>() : 40;
        cfg.refinePasses = opts.count("refine-passes") ? opts["refine-passes"].as<int>() : 60;
        cfg.refineCritExp = opts.count("refine-critexp") ? opts["refine-critexp"].as<float>() : 4;
    }

    // An unrouted connection's delay from the Manhattan distance in tiles (Silinx's fpga/s6/place-timing.js S6_ESTIMATE)
    static delay_t distance_delay(int d) { return 450 + 60 * d; }

    delay_t estimateDelay(WireId src, WireId dst) const override
    {
        int sx, sy, dx, dy;
        tile_xy(ctx->chip_info, src.tile, sx, sy);
        tile_xy(ctx->chip_info, dst.tile, dx, dy);
        return distance_delay(std::abs(dx - sx) + std::abs(dy - sy));
    }

    delay_t predictDelay(BelId src_bel, IdString src_pin, BelId dst_bel, IdString dst_pin) const override
    {
        Loc s = ctx->getBelLocation(src_bel), d = ctx->getBelLocation(dst_bel);
        return distance_delay(std::abs(d.x - s.x) + std::abs(d.y - s.y));
    }
};

struct Spartan6Arch : HimbaechelArch
{
    Spartan6Arch() : HimbaechelArch("spartan6") {};
    bool match_device(const std::string &device) override { return device.rfind("xc6s", 0) == 0; }
    std::unique_ptr<HimbaechelAPI> create(const std::string &device) override
    {
        return std::make_unique<Spartan6Impl>(device);
    }
} spartan6Arch;

} // namespace

NEXTPNR_NAMESPACE_END
