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

// Spartan-3E: LUT4s, flip-flops, carry chains, F5 to F8 multiplexers, IOBs with their registers and BUFGMUXes, from the netlist of
// Yosys's synth_xilinx -family xc3se (Silinx's synthesis). The chip database is built from
// Silinx's device graph (gen/s3e_gen.py).

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <fstream>
#include <set>
#include <functional>
#include <map>
#include <queue>
#include <regex>
#include <unordered_map>

#include "log.h"
#include "nextpnr.h"
#include "util.h"

#include "himbaechel_helpers.h"
#include "placer_heap.h"
#include "polish.h"
#include "timing.h"

#define GEN_INIT_CONSTIDS
#define HIMBAECHEL_CONSTIDS "uarch/spartan3e/constids.inc"
#define HIMBAECHEL_UARCH spartan3e
#include "himbaechel_constids.h"

NEXTPNR_NAMESPACE_BEGIN

namespace {

// BELs of a site: z = site index * Z_STRIDE + offset (gen/s3e_gen.py)
constexpr int Z_STRIDE = 16;
constexpr int Z_FLUT = 0, Z_GLUT = 1, Z_FFX = 2, Z_FFY = 3, Z_CYMUXF = 4, Z_CYMUXG = 5, Z_XORF = 6, Z_XORG = 7;
constexpr int Z_F5MUX = 8, Z_FXMUX = 9, Z_FMEM = 10, Z_GMEM = 11, Z_GND = 15;
constexpr int Z_IFF1 = 1, Z_IFF2 = 2, Z_OFF1 = 3, Z_OFF2 = 4, Z_TFF1 = 5;

struct Spartan3EImpl : HimbaechelAPI
{
    std::string device;
    HimbaechelHelpers h;

    Spartan3EImpl(const std::string &device) : device(device) {}
    ~Spartan3EImpl() {};

    po::options_description getUArchOptions() override
    {
        po::options_description specific("Spartan-3E specific options");
        specific.add_options()("max-visits-per-arc", po::value<int64_t>(),
                               "router 1's effort: the wires its searches may visit, per arc (0: no limit; default "
                               "30000); past it router 2 routes the design");
        specific.add_options()("max-visits", po::value<int64_t>(),
                               "router 1's effort, at most: the wires its searches may visit in all (0: no limit; "
                               "default 200000000); past it router 2 routes the design");
        specific.add_options()("router2-max-iter", po::value<int64_t>(),
                               "router 2's iterations at most, past which routing fails with an error (0: no limit; "
                               "default 500)");
        specific.add_options()("router2-stall-iter", po::value<int64_t>(),
                               "router 2's iterations with no lower overuse, past which its congestion weight grows "
                               "(0: never; default 20)");
        specific.add_options()("router2-grow-iter", po::value<int64_t>(),
                               "router 2's iteration from which its congestion weight grows, stalled or not (0: never; "
                               "default 200)");
        specific.add_options()("polish", po::value<int>(),
                               "the changes the polish of the critical path may make after routing (0: none; default 300)");
        specific.add_options()("branch-loads", po::value<int>(),
                               "the timing analysis counts Silinx's delay per extra branch of a net (0: no; default 1)");
        specific.add_options()("slicem-delays", po::value<int>(),
                               "the timing analysis takes a SLICEM's own delays on one (0: no; default 1)");
        return specific;
    }

    void init_database(Arch *arch) override
    {
        init_uarch_constids(arch);
        // xc3s250ecp132-4: the part's database, its package, its speed grade
        std::smatch m;
        if (!std::regex_match(device, m, std::regex("(xc3s[0-9]+e)([a-z]+[0-9]+)(?:-([0-9]))?")))
            log_error("Unknown Spartan-3E device '%s' (e.g. xc3s250ecp132-4).\n", device.c_str());
        arch->load_chipdb(stringf("spartan3e/chipdb-%s.bin", m[1].str().c_str()));
        std::string pkg = m[2].str();
        for (auto &c : pkg)
            c = toupper(c);
        arch->set_package(pkg);
        arch->set_speed_grade("4");
    }

    void init(Context *ctx) override
    {
        // router 1's critical arcs first, the short ones too: a CLB's direct connections (X / Y to its LUTs' pins)
        // are the fastest, and only some pins of a LUT have one
        if (!ctx->settings.count(ctx->id("router1/crit_first")))
            ctx->settings[ctx->id("router1/crit_first")] = true;
        // router 1's effort (Silinx #2912): past 30000 wires visited per arc, or 200 million in all (router1/
        // maxVisitsPerArc, router1/maxVisits), router 2 routes the design. On a congested design (vtr-diffeq1: 13 of
        // the XC3S500E's 20 multipliers, their outputs far from their loads) router 1 rips up for minutes to an hour,
        // each search flooding the device before it takes another net's wire; on a large one (secworks-aes: 93 % of
        // the XC3S500E's LUTs) it converges slowly; router 2 routes either in seconds. The designs router 1 finishes
        // in a few minutes visit at most about 20000 wires per arc, 110 million in all (the test netlists, Silinx's
        // corpus: neorv32); router 2 makes their periods 5 to 20 % longer.
        const auto &opts = ctx->args.options;
        auto effort = [&](const char *setting, const char *option, int64_t def) {
            if (!ctx->settings.count(ctx->id(setting)))
                ctx->settings[ctx->id(setting)] =
                        std::to_string(opts.count(option) ? opts[option].as<int64_t>() : def);
        };
        auto flag = [&](const char *option) { return !opts.count(option) || opts[option].as<int>() != 0; };
        count_loads = flag("branch-loads");
        count_slicem = flag("slicem-delays");
        effort("router1/maxVisitsPerArc", "max-visits-per-arc", 30000);
        effort("router1/maxVisits", "max-visits", 200000000);
        // router 2's iterations at most (router2/maxIter, Silinx #2977): a design it cannot route fails with an error
        // naming the overused wires and their nets, not routed for ever. The designs it routes converge in under 350
        // iterations (Silinx's corpus: itc99-b21 325, b22 310; the vga test netlist's fallback 9).
        effort("router2/maxIter", "router2-max-iter", 500);
        // past 20 iterations with no lower overuse, its congestion weight grows (router2/stallIter, Silinx #2977): with
        // the alternate weights (arch.cc) it does not, and a congested wire costs a critical arc little more than a free
        // one. Two critical nets of itc99-b20 shared a LUT's pin G3 in WebAssembly from about the 400th iteration to the
        // 500th, its pin G1 free; the ram_const_addr test netlist kept one wire overused for 51 iterations.
        effort("router2/stallIter", "router2-stall-iter", 20);
        // and from the 200th iteration on, stalled or not (router2/growIter): with the alternate weights a large
        // congested design's overuse goes down slowly (epfl-multiplier natively: 4 wires overused at the 500th)
        effort("router2/growIter", "router2-grow-iter", 200);
        h.init(ctx);
        HimbaechelAPI::init(ctx);
        // the CLBs' tiles (predictDelay's table)
        clb_tile.assign(ctx->chip_info->tile_insts.ssize(), false);
        for (auto bel : ctx->getBels())
            if (ctx->getBelType(bel) == id_LUT4)
                clb_tile[bel.tile] = true;
    }

    // ------------------------------------------------------------------ packing
    void rename_port(CellInfo *ci, const char *from, IdString to)
    {
        IdString f = ctx->id(from);
        if (ci->ports.count(f))
            ci->renamePort(f, to);
    }

    // a port tied to a constant: true if tied to `value` ('0' / '1'), and then disconnected
    bool drop_constant(CellInfo *ci, IdString port, IdString value)
    {
        NetInfo *n = ci->getPort(port);
        if (!n || !n->driver.cell || n->driver.cell->type != value)
            return false;
        ci->disconnectPort(port);
        return true;
    }

    void pack_ios()
    {
        // a top port's LOC (its attribute in the netlist) goes to the IBUF / OBUF on it
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            if (!ci->type.in(ctx->id("$nextpnr_ibuf"), ctx->id("$nextpnr_obuf")) || !ci->attrs.count(id_LOC))
                continue;
            NetInfo *n = ci->getPort(ci->type == ctx->id("$nextpnr_ibuf") ? id_O : id_I);
            if (n && n->driver.cell && n->driver.cell->type.in(id_OBUF, id_OBUFT))
                n->driver.cell->attrs[id_LOC] = ci->attrs.at(id_LOC);
            if (n)
                for (auto &usr : n->users)
                    if (usr.cell->type.in(id_IBUF, id_IBUFG))
                        usr.cell->attrs[id_LOC] = ci->attrs.at(id_LOC);
        }
        h.remove_nextpnr_iobs({CellTypePort(id_IBUF, id_I), CellTypePort(id_IBUFG, id_I), CellTypePort(id_OBUF, id_O),
                               CellTypePort(id_OBUFT, id_O), CellTypePort(id_IOBUF, id_IO)});
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            if (ci->type.in(id_IBUF, id_IBUFG)) {
                ci->renamePort(id_I, id_PAD);
                ci->renamePort(id_O, id_I);
            } else if (ci->type.in(id_OBUF, id_OBUFT)) {
                ci->renamePort(id_O, id_PAD);
                ci->renamePort(id_I, id_O);
            } else if (ci->type == id_IOBUF) {   // (its I and O: the fabric's; the IOB's I comes from the pad)
                ci->renamePort(id_IO, id_PAD);
                ci->renamePort(id_O, id_D);
                ci->renamePort(id_I, id_O);
                ci->renamePort(id_D, id_I);
            } else
                continue;
            // an output-enable tied to 0: always driving, T1 not used
            drop_constant(ci, id_T, id_GND);
            ci->type = id_IOB;
            // its pad, from its LOC
            if (ci->attrs.count(id_LOC)) {
                std::string pin = ci->attrs.at(id_LOC).as_string();
                BelId bel = ctx->get_package_pin_bel(ctx->id(pin));
                if (bel == BelId())
                    log_error("IO '%s': no pad '%s' in this package.\n", ctx->nameOf(ci), pin.c_str());
                ci->attrs[id_BEL] = std::string(ctx->nameOfBel(bel));
            }
        }
    }

    void pack_luts_ffs()
    {
        static const std::regex lut_re("LUT([1-4])"), ff_re("(FD|LD)([RSCP]?E?)(_1)?");
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            std::string type = ci->type.str(ctx);
            std::smatch m;
            if (ci->type == id_INV) {               // a LUT1 with INIT 01
                ci->renamePort(id_I, id_I0);
                ci->params[id_INIT] = Property(0x5555, 16);
                ci->type = id_LUT4;
            } else if (std::regex_match(type, m, lut_re)) {
                int k = std::stoi(m[1]);
                // the INIT of k inputs repeated over the 16 entries of the LUT4 (the unused inputs don't matter)
                Property init = get_or_default(ci->params, id_INIT, Property(0, 1 << k));
                uint64_t v = init.as_int64() & ((1ULL << (1 << k)) - 1), w = 0;
                for (int i = 0; i < 16; i++)
                    w |= ((v >> (i % (1 << k))) & 1ULL) << i;
                ci->params[id_INIT] = Property(w, 16);
                ci->type = id_LUT4;
            } else if (std::regex_match(type, m, ff_re)) {
                // FD[R|S|C|P][E]: synchronous reset / set, asynchronous clear / preset, clock enable; the latches LD[C|P][E],
                // their gate on CLK and its enable on CE; _1, the falling edge (a gate active low). The slice's CLKINV, as
                // Silinx's packer writes it (pack-slices.js): a flip-flop captures on the rising edge after it, a latch is
                // transparent while its output is low, so a latch with an active-high gate takes CLK_B
                bool latch = m[1] == "LD";
                int inv = (m[3].matched ? 1 : 0) ^ int(param_bits(ci, ctx->id(latch ? "IS_G_INVERTED" : "IS_C_INVERTED")) & 1) ^ (latch ? 1 : 0);
                ci->params[id_CLKINV] = Property(inv, 1);
                ci->params[id_LATCH] = Property(latch ? 1 : 0, 1);
                if (latch) {
                    rename_port(ci, "G", id_CLK);
                    rename_port(ci, "GE", id_CE);
                }
                if (inv && ctx->speed_grade)
                    ci->timing_index = ctx->get_cell_timing_idx(ctx->id("FFN"));
                std::string sr = "NONE";
                const char *srp = nullptr;
                if (type.find('R') != std::string::npos)
                    sr = "SYNC_RESET", srp = "R";
                else if (type.find('S') != std::string::npos)
                    sr = "SYNC_SET", srp = "S";
                else if (type.find('C') != std::string::npos)
                    sr = "ASYNC_RESET", srp = "CLR";
                else if (type.find('P') != std::string::npos)
                    sr = "ASYNC_SET", srp = "PRE";
                rename_port(ci, "C", id_CLK);
                if (srp)
                    rename_port(ci, srp, id_SR);
                ci->params[id_SRMODE] = std::string(sr);
                // the enable and the set / reset active low (IS_CE_INVERTED, IS_R_INVERTED…: Silinx's nextpnrNetlist
                // writes an inverter on them so, as its packer does, pack-prep.js): the slice's CEINV / SRINV
                int ceinv = int(param_bits(ci, ctx->id(latch ? "IS_GE_INVERTED" : "IS_CE_INVERTED")) & 1);
                int srinv = srp ? int(param_bits(ci, ctx->idf("IS_%s_INVERTED", srp)) & 1) : 0;
                if (drop_constant(ci, id_CE, ceinv ? id_GND : id_VCC) || !ci->getPort(id_CE)) {
                    ci->disconnectPort(id_CE);
                    ceinv = 0;
                }
                if (drop_constant(ci, id_SR, srinv ? id_VCC : id_GND))
                    ci->params[id_SRMODE] = std::string("NONE");
                if (!ci->getPort(id_SR))
                    srinv = 0;
                ci->params[id_CEINV] = Property(ceinv, 1);
                ci->params[id_SRINV] = Property(srinv, 1);
                ci->type = id_FF;
            } else if (ci->type == id_BUFG) {
                ci->renamePort(id_I, id_I0);
                ci->type = id_BUFGMUX;
            } else if (ci->type.in(id_BUFGMUX, ctx->id("BUFGMUX_1"))) {
                // a clock switch (#2457): I0 while S is 0, I1 while it is 1; BUFGMUX_1's output high while it switches
                ci->params[ctx->id("DISABLE_ATTR")] = std::string(ci->type == id_BUFGMUX ? "LOW" : "HIGH");
                ci->type = id_BUFGMUX;
            }
        }
    }

    void pack() override
    {
        pack_ios();
        pack_luts_ffs();
        place_free_pads();
        pack_iob_ddr();
        pack_iob_regs();
        pairs_on_second();
        pack_clock_pads();
        pack_dcms();
        place_buffers();
        pack_muxes();
        pack_hard();
        pack_mult_chains();
        pack_mems();
        fold_constants();
        pack_carry();
        constants_to_luts();
        pack_slices();
    }

    // ------------------------------------------------------------------ registers in the IOBs
    // As Silinx's packer (fpga/pack-iobregs.js), so as ISE's map: a flip-flop goes into its pad's IOB when asked (the
    // attribute IOB on it or on the pad's buffer: Silinx's nextpnrNetlist writes the UCF's IOB = TRUE / FALSE there), its
    // clock on a global buffer; an input register's D is the pad's input, an output (output-enable) register's Q drives
    // only O (T), the two sharing the clock and the set / reset. An IDDR2 / ODDR2 is always in its IOB, as two flip-flops.
    static bool asked_true(const Property &p)
    {
        std::string v = p.is_string ? p.as_string() : std::to_string(p.as_int64());
        for (auto &c : v)
            c = toupper(c);
        return v == "TRUE" || v == "FORCE" || v == "1";
    }

    static bool on_global(const NetInfo *n) { return n && n->driver.cell && n->driver.cell->type == id_BUFGMUX; }

    // a flip-flop's 1-bit setting (CLKINV, LATCH), 0 when it has none
    static int flag(const CellInfo *c, IdString p)
    {
        auto f = c->params.find(p);
        return f != c->params.end() && f->second.as_int64() ? 1 : 0;
    }

    // (a latch stays in the fabric, as in Silinx's packer, pack-iobregs.js)
    bool wants_iob(CellInfo *ff, CellInfo *iob, bool quiet = false)
    {
        if (flag(ff, id_LATCH))
            return false;
        auto a = ff->attrs.find(id_IOB);
        bool want = false;
        if (a != ff->attrs.end())
            want = asked_true(a->second);
        else if (iob->attrs.count(id_IOB))
            want = asked_true(iob->attrs.at(id_IOB));
        if (want && !on_global(ff->getPort(id_CLK))) {
            if (!quiet)
                log_warning("flip-flop %s kept out of the IOB of %s: its clock is not on a global clock buffer\n", ctx->nameOf(ff), ctx->nameOf(iob));
            return false;
        }
        return want;
    }

    // a register at its place in its IOB's site (the IOB placed by its LOC)
    void place_in_iob(CellInfo *ff, CellInfo *iob, IdString type, int dz)
    {
        if (!iob->attrs.count(id_BEL))
            log_error("%s: a register in the IOB of '%s', which has no LOC.\n", ctx->nameOf(ff), ctx->nameOf(iob));
        Loc l = ctx->getBelLocation(ctx->getBelByNameStr(iob->attrs.at(id_BEL).as_string()));
        ff->type = type;
        ff->attrs[id_BEL] = std::string(ctx->nameOfBel(ctx->getBelByLocation(Loc(l.x, l.y, l.z + dz))));
        // (a flip-flop on the inverse of its clock net: the falling edge's timing)
        bool falling = ff->params.count(id_CLKINV) && ff->params.at(id_CLKINV).as_int64();
        if (falling)
            ff->timing_index = ctx->get_cell_timing_idx(ctx->idf("%sN", type.c_str(ctx)));
    }

    CellInfo *sole_ff(NetInfo *n)
    {
        CellInfo *d = n ? n->driver.cell : nullptr;
        return d && d->type == id_FF && n->users.entries() == 1 ? d : nullptr;
    }

    void pack_iob_regs()
    {
        int n = 0;
        std::vector<CellInfo *> iobs;
        for (auto &cell : ctx->cells)
            if (cell.second->type == id_IOB)
                iobs.push_back(cell.second.get());
        for (CellInfo *iob : iobs) {
            if (NetInfo *i = iob->getPort(id_I)) {
                for (auto &usr : i->users)
                    if (usr.cell->type == id_FF && usr.port == id_D && wants_iob(usr.cell, iob)) {
                        place_in_iob(usr.cell, iob, id_IFF, Z_IFF1);
                        n++;
                        break;
                    }
            }
            CellInfo *o = sole_ff(iob->getPort(id_O)), *t = sole_ff(iob->getPort(id_T));
            if (o && !wants_iob(o, iob))
                o = nullptr;
            if (t && !wants_iob(t, iob))
                t = nullptr;
            // (one clock, its edge, and one set / reset for the two, of one polarity)
            if (o && t && (o->getPort(id_CLK) != t->getPort(id_CLK) || flag(o, id_CLKINV) != flag(t, id_CLKINV) || o->getPort(id_SR) != t->getPort(id_SR) ||
                           flag(o, id_SRINV) != flag(t, id_SRINV) ||
                           (o->params.at(id_SRMODE).as_string().find("ASYNC") == std::string::npos) !=
                                   (t->params.at(id_SRMODE).as_string().find("ASYNC") == std::string::npos)))
                t = nullptr;
            if (o) {
                place_in_iob(o, iob, id_OFF, Z_OFF1);
                n++;
            }
            if (t) {
                place_in_iob(t, iob, id_TFF, Z_TFF1);
                n++;
            }
        }
        if (n)
            log_info("Packed %d flip-flop(s) into IOBs.\n", n);
    }

    // The two IOBs of a differential pair (DIFFM, DIFFS) share their tile's clock wires: two registers of one kind (input,
    // output) on different clocks there take the DIFFM's second flip-flop (IFF2 on ICLK2, OFF2 on OTCLK2), as ISE's map
    // puts it (Silinx's placer, place.js, #749, #2766). Not beside a DDR register (both flip-flops taken), nor with an
    // output-enable register on the DIFFM (the IOB has no TFF2): those left to the router.
    void pairs_on_second()
    {
        dict<std::string, CellInfo *> at;   // (the cells by the BEL their attribute gives)
        for (auto &cell : ctx->cells)
            if (cell.second->type.in(id_IFF, id_OFF, id_TFF) && cell.second->attrs.count(id_BEL))
                at[cell.second->attrs.at(id_BEL).as_string()] = cell.second.get();
        auto bel_at = [&](BelId iob, int dz) {
            Loc l = ctx->getBelLocation(iob);
            return ctx->getBelByLocation(Loc(l.x, l.y, l.z + dz));
        };
        auto cell_at = [&](BelId iob, int dz) -> CellInfo * {
            BelId b = bel_at(iob, dz);
            auto f = b == BelId() ? at.end() : at.find(ctx->nameOfBel(b));
            return f == at.end() ? nullptr : f->second;
        };
        auto clock = [&](const CellInfo *f) { return std::make_pair(f->getPort(id_CLK), flag(f, id_CLKINV)); };
        int n = 0;
        for (const auto &mp : ctx->package_info->pads) {
            if (IdString(mp.pad_function).str(ctx).rfind("DIFFM", 0) != 0)
                continue;
            BelId mb = ctx->get_package_pin_bel(IdString(mp.package_pin)), sb;
            for (const auto &sp : ctx->package_info->pads)
                if (sp.tile == mp.tile && IdString(sp.pad_function).str(ctx).rfind("DIFFS", 0) == 0)
                    sb = ctx->get_package_pin_bel(IdString(sp.package_pin));
            if (mb == BelId() || sb == BelId())
                continue;
            for (auto [z1, z2] : {std::make_pair(Z_IFF1, Z_IFF2), std::make_pair(Z_OFF1, Z_OFF2)}) {
                CellInfo *m = cell_at(mb, z1), *o = cell_at(sb, z1);
                if (!m || !o || clock(m) == clock(o) || cell_at(mb, z2) || cell_at(sb, z2) || (z1 == Z_OFF1 && cell_at(mb, Z_TFF1)))
                    continue;
                m->attrs[id_BEL] = std::string(ctx->nameOfBel(bel_at(mb, z2)));
                n++;
            }
        }
        if (n)
            log_info("%d register(s) on their IOB's second flip-flop: a differential pair's two registers of one kind on different clocks.\n", n);
    }

    // a clock of a DDR register: an inverter on a global buffer's net is the net itself, inverted (ICLK2INV = ICLK2_B)
    void ddr_clock(CellInfo *ddr, IdString port, CellInfo *ff0, const char *inverted, std::vector<IdString> &dead)
    {
        NetInfo *n = ddr->getPort(port);
        bool inv = ddr->params.count(ctx->id(inverted)) && ddr->params.at(ctx->id(inverted)).as_int64();
        CellInfo *d = n ? n->driver.cell : nullptr;
        if (d && d->type == id_LUT4 && d->params.at(id_INIT).as_int64() == 0x5555 && on_global(d->getPort(id_I0))) {
            NetInfo *in = d->getPort(id_I0);
            ddr->disconnectPort(port);
            if (n->users.entries() == 0)
                dead.push_back(d->name);
            n = in;
            inv = !inv;
        }
        if (!on_global(n))
            log_error("%s %s: its clock %s is not on a global clock buffer (BUFG).\n", ddr->type.c_str(ctx), ctx->nameOf(ddr), port.c_str(ctx));
        ff0->connectPort(id_CLK, n);
        ff0->params[id_CLKINV] = Property(inv ? 1 : 0, 1);
    }

    // a constant's net, for a pin ISE's map ties to it (an unconnected enable or set / reset)
    NetInfo *constant_net(IdString name, IdString type)
    {
        CellInfo *c = ctx->createCell(name, type);
        c->addOutput(id_O);
        NetInfo *n = ctx->createNet(ctx->idf("%s$o", name.c_str(ctx)));
        c->connectPort(id_O, n);
        return n;
    }

    void pack_iob_ddr()
    {
        std::vector<CellInfo *> ddrs;
        for (auto &cell : ctx->cells)
            if (cell.second->type.in(id_IDDR2, id_ODDR2))
                ddrs.push_back(cell.second.get());
        std::vector<IdString> dead;
        for (CellInfo *c : ddrs) {
            bool in = c->type == id_IDDR2;
            std::string align = c->params.count(ctx->id("DDR_ALIGNMENT")) ? c->params.at(ctx->id("DDR_ALIGNMENT")).as_string() : "NONE";
            if (align != "NONE")
                log_error("%s %s: DDR_ALIGNMENT = %s is not supported (only NONE).\n", c->type.c_str(ctx), ctx->nameOf(c), align.c_str());
            NetInfo *pad_net = c->getPort(in ? id_D : ctx->id("Q"));
            CellInfo *iob = nullptr;
            if (in && pad_net && pad_net->driver.cell && pad_net->driver.cell->type == id_IOB)
                iob = pad_net->driver.cell;
            if (!in && pad_net && pad_net->users.entries() == 1 && (*pad_net->users.begin()).cell->type == id_IOB && (*pad_net->users.begin()).port == id_O)
                iob = (*pad_net->users.begin()).cell;
            if (!iob)
                log_error("%s %s: %s (the DDR registers are in the IOBs).\n", c->type.c_str(ctx), ctx->nameOf(c),
                          in ? "its D must come straight from an input port" : "its Q must drive an output port and nothing else");
            auto used = [&](IdString p) { NetInfo *n = c->getPort(p); return n && !is_constant(n, id_GND); };
            if (!in && used(id_R) && used(id_S))
                log_error("ODDR2 %s: both R and S used (the IOB has one set / reset for its output registers).\n", ctx->nameOf(c));
            std::string srtype = c->params.count(ctx->id("SRTYPE")) ? c->params.at(ctx->id("SRTYPE")).as_string() : "SYNC";
            for (auto &ch : srtype)
                ch = toupper(ch);
            NetInfo *ce = c->getPort(id_CE), *r = c->getPort(id_R), *s = c->getPort(id_S), *d0 = c->getPort(in ? id_D : id_D0), *d1 = c->getPort(in ? id_D : id_D1);
            NetInfo *q0 = c->getPort(ctx->id("Q0")), *q1 = c->getPort(ctx->id("Q1"));
            // the enable and the set / reset: their nets or the constants ISE's map ties them to
            std::string base = c->name.str(ctx);
            if (!ce)
                ce = constant_net(ctx->id(base + "$ce"), id_VCC);
            NetInfo *sr = !in && used(id_S) ? s : r;
            if (!sr)
                sr = constant_net(ctx->id(base + "$sr"), id_GND);
            NetInfo *rev = in ? s : nullptr;
            if (in && !rev)
                rev = constant_net(ctx->id(base + "$rev"), id_GND);
            std::string mode = srtype + (!in && used(id_S) ? "_SET" : "_RESET");
            for (int k = 0; k < 2; k++) {
                CellInfo *f = ctx->createCell(ctx->idf("%s/FF%d", base.c_str(), k), id_FF);
                for (IdString p : {id_D, id_CLK, id_CE, id_SR})
                    f->addInput(p);
                f->addOutput(id_Q);
                f->connectPort(id_D, k ? d1 : d0);
                f->connectPort(id_CE, ce);
                f->connectPort(id_SR, sr);
                if (in) {
                    f->addInput(id_REV);
                    f->connectPort(id_REV, rev);
                }
                const char *init = in ? (k ? "INIT_Q1" : "INIT_Q0") : "INIT";
                f->params[id_INIT] = c->params.count(ctx->id(init)) ? c->params.at(ctx->id(init)) : Property(0, 1);
                f->params[id_SRMODE] = mode;
                ddr_clock(c, k ? id_C1 : id_C0, f, k ? "IS_C1_INVERTED" : "IS_C0_INVERTED", dead);
                NetInfo *q = in ? (k ? q1 : q0) : (k ? nullptr : pad_net);
                c->disconnectPort(in ? ctx->idf("Q%d", k) : ctx->id("Q"));
                if (q)
                    f->connectPort(id_Q, q);
                place_in_iob(f, iob, in ? id_IFF : id_OFF, in ? (k ? Z_IFF2 : Z_IFF1) : (k ? Z_OFF2 : Z_OFF1));
            }
            for (auto &port : c->ports)
                if (port.second.net)
                    c->disconnectPort(port.first);
            dead.push_back(c->name);
        }
        for (IdString name : dead) {
            CellInfo *d = ctx->cells.at(name).get();
            NetInfo *o = d->getPort(id_O);
            for (auto &port : d->ports)
                if (port.second.net)
                    d->disconnectPort(port.first);
            if (o)
                ctx->nets.erase(o->name);
            ctx->cells.erase(name);
        }
    }

    // ------------------------------------------------------------------ the pads of the ports with no LOC
    // A port the constraints give no pad goes on a free bonded pad, as Silinx's placer chose them (place-pads.js,
    // place-iobs.js): an input-only pad (IBUF, DIFFMI, DIFFSI) for an input only; a bank whose VCCO its I/O standard
    // needs, as the I/Os in that bank set it (LVCMOS25 if none given); a clock input first, on a pad whose dedicated path
    // reaches its DCM's CLKIN or a free global buffer (a clock switch's two pads: one buffer's I0 and I1), the buffer then
    // taken; an I/O with registers kept out of a differential pair (DIFFM / DIFFS) whose other IOB has registers of that
    // kind on another clock, the pair sharing its tile's clock wires (#749). The pads in the package's order.
    static int vcco_of(const std::string &std)
    {
        static const std::vector<std::pair<int, std::regex>> table = {
                {33, std::regex("LVTTL|LVCMOS33|PCI33_3|PCI66_3")},
                {25, std::regex("LVCMOS25|LVDS_25|BLVDS_25|LVPECL_25|RSDS_25|MINI_LVDS_25|SSTL2_I|SSTL2_II|DIFF_SSTL2_I|DIFF_SSTL2_II")},
                {18, std::regex("LVCMOS18|SSTL18_I|DIFF_SSTL18_I|HSTL_I_18|HSTL_III_18|DIFF_HSTL_I_18|DIFF_HSTL_III_18")},
                {15, std::regex("LVCMOS15|HSTL_I|HSTL_III")},
                {12, std::regex("LVCMOS12")}};
        std::string u = std;
        for (auto &ch : u)
            ch = toupper(ch);
        for (auto &e : table)
            if (std::regex_match(u, e.second))
                return e.first;
        return 0;   // (unknown: no constraint)
    }

    std::string iostandard(const CellInfo *iob) const
    {
        auto a = iob->attrs.find(ctx->id("IOSTANDARD"));
        return a == iob->attrs.end() ? "LVCMOS25" : a->second.as_string();
    }

    // a clock net as a register sees it: through an inverter (a LUT4 of INIT 5555, as ddr_clock folds it)
    static NetInfo *clock_of(NetInfo *n)
    {
        CellInfo *d = n ? n->driver.cell : nullptr;
        return d && d->type == id_LUT4 && d->params.at(id_INIT).as_int64() == 0x5555 ? d->getPort(id_I0) : n;
    }

    // the clocks of the registers an IOB will take (pack_iob_regs, pack_iob_ddr): its input registers', its output and
    // output-enable registers'
    std::array<NetInfo *, 2> iob_clocks(CellInfo *iob)
    {
        std::array<NetInfo *, 2> k{nullptr, nullptr};
        if (NetInfo *i = iob->getPort(id_I))
            for (auto &usr : i->users) {
                if (usr.cell->type == id_FF && usr.port == id_D && wants_iob(usr.cell, iob, true))
                    k[0] = usr.cell->getPort(id_CLK);
                if (usr.cell->type == id_IDDR2 && usr.port == id_D)
                    k[0] = clock_of(usr.cell->getPort(id_C0));
            }
        for (IdString p : {id_O, id_T}) {
            NetInfo *n = iob->getPort(p);
            CellInfo *d = n ? n->driver.cell : nullptr;
            if (CellInfo *ff = sole_ff(n); ff && wants_iob(ff, iob, true))
                k[1] = ff->getPort(id_CLK);
            else if (d && d->type == id_ODDR2)
                k[1] = clock_of(d->getPort(id_C0));
        }
        return k;
    }

    void place_free_pads()
    {
        std::vector<CellInfo *> free;
        dict<BelId, CellInfo *> on;   // pad BEL -> its IOB
        dict<int, int> bank_v;         // bank -> the VCCO its I/Os set
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            if (ci->type != id_IOB)
                continue;
            if (!ci->attrs.count(id_BEL)) {
                free.push_back(ci);
                continue;
            }
            BelId b = ctx->getBelByNameStr(ci->attrs.at(id_BEL).as_string());
            on[b] = ci;
            const PadInfoPOD *pad = ctx->get_bel_package_pin(b);
            if (int v = vcco_of(iostandard(ci)); pad && v && !bank_v.count(pad->pad_bank))
                bank_v[pad->pad_bank] = v;
        }
        if (free.empty())
            return;
        std::sort(free.begin(), free.end(), [](const CellInfo *a, const CellInfo *b) { return a->name < b->name; });
        auto fn = [&](const PadInfoPOD &p) { return IdString(p.pad_function).str(ctx); };
        auto pairs = [&](const PadInfoPOD &p) { std::string f = fn(p); return f.rfind("DIFF", 0) == 0; };
        // the bonded pads, and each pair's partner
        std::vector<const PadInfoPOD *> pads;
        for (const auto &p : ctx->package_info->pads)
            pads.push_back(&p);
        auto bel_of = [&](const PadInfoPOD *p) { return ctx->get_package_pin_bel(IdString(p->package_pin)); };
        auto partner = [&](const PadInfoPOD *p) -> const PadInfoPOD * {
            if (!pairs(*p))
                return nullptr;
            for (auto *q : pads)
                if (q != p && q->tile == p->tile && pairs(*q))
                    return q;
            return nullptr;
        };
        auto in_only = [&](const PadInfoPOD *p) { std::string f = fn(*p); return f == "IBUF" || f == "DIFFMI" || f == "DIFFSI"; };
        auto drives = [](const CellInfo *ci) { return ci->getPort(id_O) || ci->getPort(id_T); };
        auto fits = [&](CellInfo *ci, const PadInfoPOD *p) {
            if (on.count(bel_of(p)) || (in_only(p) && drives(ci)))
                return false;
            int v = vcco_of(iostandard(ci));
            return !v || !bank_v.count(p->pad_bank) || bank_v.at(p->pad_bank) == v;
        };
        auto clash = [&](CellInfo *ci, const PadInfoPOD *p) {
            const PadInfoPOD *q = partner(p);
            auto o = q ? on.find(bel_of(q)) : on.end();
            if (o == on.end())
                return false;
            auto a = iob_clocks(ci), b = iob_clocks(o->second);
            for (int g = 0; g < 2; g++)
                if (a[g] && b[g] && a[g] != b[g])
                    return true;
            return false;
        };
        auto take = [&](CellInfo *ci, const PadInfoPOD *p, const char *why) {
            BelId b = bel_of(p);
            ci->attrs[id_BEL] = std::string(ctx->nameOfBel(b));
            on[b] = ci;
            if (int v = vcco_of(iostandard(ci)); v && !bank_v.count(p->pad_bank))
                bank_v[p->pad_bank] = v;
            log_info("IO %s: on pad %s%s (no LOC).\n", ctx->nameOf(ci), IdString(p->package_pin).c_str(ctx), why);
        };
        auto placed = [&](CellInfo *ci) { return ci->attrs.count(id_BEL) > 0; };
        // a clock input of a DCM: a pad whose dedicated path reaches the CLKIN of its DCM's site (given by its LOC), or of
        // a DCM no other takes
        pool<BelId> dcm_taken;
        for (auto &cell : ctx->cells)
            if (cell.second->type.in(id_DCM, id_DCM_SP) && cell.second->attrs.count(id_BEL))
                dcm_taken.insert(ctx->getBelByNameStr(cell.second->attrs.at(id_BEL).as_string()));
        for (CellInfo *ci : free) {
            NetInfo *i = ci->getPort(id_I);
            CellInfo *dcm = nullptr;
            if (i)
                for (auto &usr : i->users)
                    if (usr.cell->type.in(id_DCM, id_DCM_SP) && usr.port == id_CLKIN)
                        dcm = usr.cell;
            if (!dcm)
                continue;
            BelId want = dcm->attrs.count(id_BEL) ? ctx->getBelByNameStr(dcm->attrs.at(id_BEL).as_string()) : BelId();
            for (auto *p : pads) {
                if (!fits(ci, p))
                    continue;
                BelId got;
                for (BelId d : dedicated_reach(ctx->getBelPinWire(bel_of(p), id_I), id_DCM, id_CLKIN))
                    if (want != BelId() ? d == want : !dcm_taken.count(d)) {
                        got = d;
                        break;
                    }
                if (got == BelId())
                    continue;
                if (want == BelId())
                    dcm_taken.insert(got);
                take(ci, p, ", on its dedicated path to a DCM's CLKIN");
                break;
            }
        }
        // a clock input of a global buffer (or a clock switch): a pad from which dedicated_buffer finds a free buffer,
        // which it takes (as pack_clock_pads does with the pads given a LOC)
        auto pad_of = [&](NetInfo *n) -> CellInfo * {
            CellInfo *d = n ? n->driver.cell : nullptr;
            return d && d->type == id_IOB ? d : nullptr;
        };
        auto bind_buffer = [&](CellInfo *buf, BelId b) {
            taken_buffers.insert(b);
            buffer_cells[b] = buf;
            buf->attrs[id_BEL] = std::string(ctx->nameOfBel(b));
            log_info("Clock pad %s: on its dedicated path to %s.\n", ctx->nameOf(pad_of(buf->getPort(id_I0))), ctx->nameOfBel(b));
        };
        std::vector<CellInfo *> bufs;
        for (auto &cell : ctx->cells)
            if (cell.second->type == id_BUFGMUX && !cell.second->attrs.count(id_BEL))
                bufs.push_back(cell.second.get());
        // (the clock switches first: a buffer that reaches both their pads)
        std::sort(bufs.begin(), bufs.end(), [](const CellInfo *a, const CellInfo *b) {
            bool sa = a->getPort(id_I1), sb = b->getPort(id_I1);
            return sa != sb ? sa : a->name < b->name;
        });
        for (CellInfo *buf : bufs) {
            CellInfo *d0 = pad_of(buf->getPort(id_I0)), *d1 = pad_of(buf->getPort(id_I1));
            if (!d0 || (d1 && d1 == d0) || (placed(d0) && (!d1 || placed(d1))))
                continue;
            bool done = false;
            if (placed(d0)) {
                // (its first pad given: a pad for the second that reaches the I1 of a buffer the first reaches at I0)
                BelId p0 = ctx->getBelByNameStr(d0->attrs.at(id_BEL).as_string());
                for (auto *q : pads) {
                    if (!fits(d1, q))
                        continue;
                    BelId b = dedicated_buffer(buf, p0, bel_of(q));
                    if (b == BelId())
                        continue;
                    take(d1, q, ", on its dedicated path to a global buffer");
                    bind_buffer(buf, b);
                    break;
                }
                continue;
            }
            // (a buffer whose line reaches the DCM inputs it drives first, #2770)
            for (int pass = 0; pass < 2; pass++)
            for (auto *p : pads) {
                if (done || !fits(d0, p))
                    continue;
                BelId pb = bel_of(p);
                if (d1 && !placed(d1)) {
                    // (both pads free: a pair of pads that reach one buffer's I0 and I1)
                    for (auto *q : pads) {
                        if (q == p || !fits(d1, q))
                            continue;
                        BelId b = dedicated_buffer(buf, pb, bel_of(q));
                        if (b == BelId())
                            continue;
                        take(d0, p, ", on its dedicated path to a global buffer");
                        take(d1, q, ", on its dedicated path to a global buffer");
                        bind_buffer(buf, b);
                        done = true;
                        break;
                    }
                    continue;
                }
                BelId b = d1 ? dedicated_buffer(buf, pb, ctx->getBelByNameStr(d1->attrs.at(id_BEL).as_string())) : BelId();
                if (b == BelId())
                    b = dedicated_buffer(buf, pb, BelId(), pass == 0);
                if (b == BelId())
                    continue;
                take(d0, p, ", on its dedicated path to a global buffer");
                bind_buffer(buf, b);
                done = true;
            }
        }
        // the other I/Os: the first free pad that fits, out of a pair's clash if one is
        for (CellInfo *ci : free) {
            if (placed(ci))
                continue;
            const PadInfoPOD *best = nullptr;
            for (auto *p : pads)
                if (fits(ci, p) && (!best || (clash(ci, best) && !clash(ci, p)))) {
                    best = p;
                    if (!clash(ci, p))
                        break;
                }
            if (!best) {
                std::string std = iostandard(ci);
                int v = vcco_of(std);
                bool any = false;
                for (auto *p : pads)
                    any = any || (!on.count(bel_of(p)) && !(in_only(p) && drives(ci)));
                if (!any)
                    log_error("IO %s: no free pad left in this package.\n", ctx->nameOf(ci));
                log_error("IO %s: no free pad in a bank of VCCO %d.%d V (its I/O standard %s): the banks with free pads have "
                          "I/Os of another VCCO. Give it the I/O standard of a bank in the constraints (UCF), or a LOC.\n",
                          ctx->nameOf(ci), v / 10, v % 10, std.c_str());
            }
            take(ci, best, "");
        }
    }

    // ------------------------------------------------------------------ clock pads
    // A global buffer driven by a pad goes where the pad's dedicated path reaches it (the pad's I, the clock tile's own
    // wires, none of the general routing: Silinx's bufgReach in fpga/route.js), the router then taking that path.
    static bool general_wire(const std::string &w)
    {
        // (a hex line that turns at the top or bottom edge has the edge tile's name in the chip databases since 1.7.0,
        // TBTERM_N6BEG4: from a pad it is no dedicated path to a DCM's CLKIN / CLKFB, pmnmalo/Silinx#11224)
        static const std::regex re("^(TBTERM_)?([NSEW](2|6)(BEG|MID|END|[A-D])[0-9]|L[HV][0-9]).*");
        return std::regex_match(w, re);
    }

    // the BELs of `type` whose `pin` a wire reaches by dedicated paths, the nearest first
    std::vector<BelId> dedicated_reach(WireId start, IdString type, IdString pin) const
    {
        std::vector<BelId> found;
        std::vector<WireId> queue{start};
        pool<WireId> seen{start};
        for (size_t i = 0; i < queue.size() && i < 20000; i++) {
            for (auto bp : ctx->getWireBelPins(queue[i]))
                if (bp.pin == pin && ctx->getBelType(bp.bel) == type && std::find(found.begin(), found.end(), bp.bel) == found.end())
                    found.push_back(bp.bel);
            for (PipId p : ctx->getPipsDownhill(queue[i])) {
                WireId d = ctx->getPipDstWire(p);
                if (!seen.count(d) && !general_wire(ctx->getPipName(p)[1].str(ctx))) {
                    seen.insert(d);
                    queue.push_back(d);
                }
            }
        }
        return found;
    }

    pool<BelId> taken_buffers;

    // a free buffer the pad reaches on its dedicated path to I0 (and a clock switch's second pad to I1, if it has one),
    // its pair's rule kept with the buffers placed so far
    dict<BelId, CellInfo *> buffer_cells;
    // (buffer c on b keeps the pair's rule with the buffers placed so far)
    bool pair_fits(const CellInfo *c, BelId b) const
    {
        auto q = buffer_cells.find(partner(b));
        if (q == buffer_cells.end())
            return true;
        const CellInfo *o = q->second;
        return (!c->getPort(id_I1) || c->getPort(id_I1) == o->getPort(id_I0)) && (!o->getPort(id_I1) || o->getPort(id_I1) == c->getPort(id_I0));
    }

    // (of the buffers, the first whose line reaches the DCM inputs it drives, then the first; `dcms`: only one such)
    BelId dedicated_buffer(const CellInfo *c, BelId pad, BelId pad1 = BelId(), bool dcms = false) const
    {
        std::vector<BelId> at1;
        if (pad1 != BelId())
            at1 = dedicated_reach(ctx->getBelPinWire(pad1, id_I), id_BUFGMUX, id_I1);
        BelId first;
        for (BelId b : dedicated_reach(ctx->getBelPinWire(pad, id_I), id_BUFGMUX, id_I0))
            if (!taken_buffers.count(b) && (pad1 == BelId() || std::find(at1.begin(), at1.end(), b) != at1.end()) && pair_fits(c, b)) {
                if (serves_dcms(c, b))
                    return b;
                if (first == BelId())
                    first = b;
            }
        return dcms ? BelId() : first;
    }

    // a buffer on `b` reaches by dedicated paths the DCM clock inputs (CLKIN, CLKFB) its output drives (#2770): on their
    // DCMs' sites, or on a DCM site of the device if not given yet
    bool serves_dcms(const CellInfo *buf, BelId b) const
    {
        const NetInfo *o = buf->getPort(id_O);
        if (!o)
            return true;
        for (auto &usr : o->users) {
            if (!usr.cell->type.in(id_DCM, id_DCM_SP) || !usr.port.in(id_CLKIN, id_CLKFB))
                continue;
            bool any = false;
            for (BelId d : ctx->getBels())
                if (ctx->getBelType(d) == id_DCM && (!usr.cell->attrs.count(id_BEL) || ctx->nameOfBel(d) == usr.cell->attrs.at(id_BEL).as_string()))
                    any = any || dedicated_from(ctx->getBelPinWire(b, id_O), d, usr.port);
            if (!any)
                return false;
        }
        return true;
    }

    CellInfo *placed_pad(NetInfo *n) const
    {
        CellInfo *d = n ? n->driver.cell : nullptr;
        return d && d->type == id_IOB && d->attrs.count(id_BEL) ? d : nullptr;
    }

    void pack_clock_pads()
    {
        // (the clock switches first, as place_free_pads takes them: a pad that reaches one buffer only gives it to the
        // switch, its other buffers then on the global lines through a CLKDUB, as Silinx's placer, #2770)
        std::vector<CellInfo *> bufs;
        for (auto &cell : ctx->cells)
            if (cell.second->type == id_BUFGMUX)
                bufs.push_back(cell.second.get());
        std::sort(bufs.begin(), bufs.end(), [](const CellInfo *a, const CellInfo *b) {
            bool sa = a->getPort(id_I1), sb = b->getPort(id_I1);
            return sa != sb ? sa : a->name < b->name;
        });
        for (CellInfo *ci : bufs) {
            CellInfo *d = placed_pad(ci->getPort(id_I0));
            if (!d || ci->attrs.count(id_BEL))
                continue;
            BelId pad = ctx->getBelByNameStr(d->attrs.at(id_BEL).as_string()), b = BelId();
            // (a clock switch: both its pads on their dedicated paths if a buffer has them, else its first's)
            if (CellInfo *d1 = placed_pad(ci->getPort(id_I1)))
                b = dedicated_buffer(ci, pad, ctx->getBelByNameStr(d1->attrs.at(id_BEL).as_string()));
            if (b == BelId())
                b = dedicated_buffer(ci, pad);
            if (b == BelId())
                continue;
            taken_buffers.insert(b);
            buffer_cells[b] = ci;
            ci->attrs[id_BEL] = std::string(ctx->nameOfBel(b));
            log_info("Clock pad %s: on its dedicated path to %s.\n", ctx->nameOf(d), ctx->nameOfBel(b));
        }
    }

    // ------------------------------------------------------------------ DCMs
    // The DCMs / DCM_SPs on sites chosen together (Silinx's place-dcms.js): the most clock outputs on global buffers of
    // their own reached by dedicated paths, then the most clock inputs (CLKIN, CLKFB) on dedicated paths, from a pad or
    // from a global buffer's line (#2770: a DCM's input from another DCM's buffer, or a pad's buffer, only on the
    // buffers whose lines reach its site); each output's buffer the one that serves the most of those inputs. A site
    // given by the UCF's INST LOC (the attribute BEL, from Silinx's nextpnrNetlist) is kept. The buffers go there too.
    // Placed here, not by the placer: the buffers' places depend on it. A constant on DSSEN is left open, as ISE's map does.

    // a BEL's pin reached from the wire `src` by dedicated paths (from the pin uphill, as dedicated_reach downhill)
    mutable dict<std::pair<WireId, WireId>, bool> dedicated_memo;
    bool dedicated_from(WireId src, BelId bel, IdString pin) const
    {
        WireId sink = ctx->getBelPinWire(bel, pin);
        auto key = std::make_pair(src, sink);
        auto memo = dedicated_memo.find(key);
        if (memo != dedicated_memo.end())
            return memo->second;
        std::vector<WireId> queue{sink};
        pool<WireId> seen{sink};
        bool found = false;
        for (size_t i = 0; i < queue.size() && i < 20000 && !found; i++) {
            found = queue[i] == src;
            for (PipId p : ctx->getPipsUphill(queue[i])) {
                WireId u = ctx->getPipSrcWire(p);
                if (!seen.count(u) && !general_wire(ctx->getWireName(u)[1].str(ctx))) {
                    seen.insert(u);
                    queue.push_back(u);
                }
            }
        }
        return dedicated_memo[key] = found;
    }

    // A DCM's CLKIN from a pad that does not reach it on a dedicated path (its LOC, CLOCK_DEDICATED_ROUTE = FALSE): said,
    // with the pads that do, as Silinx's placer did (#2768): the clock then comes through general routing, with more
    // delay and skew
    void warn_clkin_from_pad(const CellInfo *c, BelId site) const
    {
        const NetInfo *in = c->getPort(id_CLKIN);
        const CellInfo *d = in ? in->driver.cell : nullptr;
        if (!d || d->type != id_IOB || !d->attrs.count(id_BEL))
            return;
        BelId pad = ctx->getBelByNameStr(d->attrs.at(id_BEL).as_string());
        if (dedicated_from(ctx->getBelPinWire(pad, id_I), site, id_CLKIN))
            return;
        std::vector<std::string> others;
        for (const auto &p : ctx->package_info->pads) {
            BelId b = ctx->get_package_pin_bel(IdString(p.package_pin));
            if (b != BelId() && dedicated_from(ctx->getBelPinWire(b, id_I), site, id_CLKIN))
                others.push_back(IdString(p.package_pin).str(ctx));
        }
        std::string list;
        for (auto &o : others)
            list += (list.empty() ? "" : ", ") + o;
        const PadInfoPOD *at = ctx->get_bel_package_pin(pad);
        log_warning("DCM %s: its CLKIN comes from the pad %s through general routing: %s on a dedicated path.\n", ctx->nameOf(c),
                    at ? IdString(at->package_pin).c_str(ctx) : ctx->nameOfBel(pad),
                    others.empty() ? "no pad reaches its CLKIN" : ("only " + list + (others.size() == 1 ? " reaches" : " reach") + " its CLKIN").c_str());
    }

    void pack_dcms()
    {
        static const std::regex status_re("STATUS\\[(\\d+)\\]");
        static const std::set<std::string> pins = {"CLKIN", "CLKFB", "RST", "DSSEN", "PSCLK", "PSEN", "PSINCDEC", "CLK0", "CLK90", "CLK180", "CLK270",
                                                   "CLK2X", "CLK2X180", "CLKDV", "CLKFX", "CLKFX180", "LOCKED", "PSDONE"};
        std::vector<CellInfo *> dcms;
        for (auto &cell : ctx->cells)
            if (cell.second->type.in(id_DCM, id_DCM_SP))
                dcms.push_back(cell.second.get());
        if (dcms.empty())
            return;
        std::sort(dcms.begin(), dcms.end(), [](const CellInfo *a, const CellInfo *b) { return a->name < b->name; });
        pool<BelId> locked;
        for (CellInfo *c : dcms)
            if (c->attrs.count(id_BEL))
                locked.insert(ctx->getBelByNameStr(c->attrs.at(id_BEL).as_string()));
        // each DCM's sites, the buffers on its clock outputs
        std::vector<std::vector<BelId>> sites(dcms.size());
        std::vector<std::vector<std::pair<IdString, CellInfo *>>> buffers(dcms.size());
        for (size_t k = 0; k < dcms.size(); k++) {
            CellInfo *c = dcms[k];
            for (auto &port : c->ports)
                if (port.second.type == PORT_OUT && port.second.net)
                    for (auto &usr : port.second.net->users)
                        if (usr.cell->type == id_BUFGMUX && usr.port == id_I0 && !usr.cell->attrs.count(id_BEL))
                            buffers[k].emplace_back(port.first, usr.cell);
            if (c->attrs.count(id_BEL))
                sites[k].push_back(ctx->getBelByNameStr(c->attrs.at(id_BEL).as_string()));
            else
                for (BelId b : ctx->getBels())
                    if (ctx->getBelType(b) == id_DCM && !locked.count(b))
                        sites[k].push_back(b);
            if (sites[k].empty())
                log_error("DCM %s: no free DCM site.\n", ctx->nameOf(c));
        }
        dict<std::pair<BelId, IdString>, std::vector<BelId>> reach_memo;
        auto reach = [&](BelId site, IdString port) -> const std::vector<BelId> & {
            auto key = std::make_pair(site, port);
            if (!reach_memo.count(key))
                reach_memo[key] = dedicated_reach(ctx->getBelPinWire(site, port), id_BUFGMUX, id_I0);
            return reach_memo.at(key);
        };
        // a clock input of a DCM on `site` on a dedicated path from its driver: a placed pad, or a buffer (placed, or
        // given a BEL in `pick`)
        auto dedicated_input = [&](NetInfo *n, BelId site, IdString pin, const dict<IdString, BelId> &pick) {
            CellInfo *d = n ? n->driver.cell : nullptr;
            if (!d)
                return false;
            BelId from;
            IdString out;
            if (d->type == id_IOB && d->attrs.count(id_BEL))
                from = ctx->getBelByNameStr(d->attrs.at(id_BEL).as_string()), out = id_I;
            else if (d->type == id_BUFGMUX && pick.count(d->name))
                from = pick.at(d->name), out = id_O;
            else if (d->type == id_BUFGMUX && d->attrs.count(id_BEL))
                from = ctx->getBelByNameStr(d->attrs.at(id_BEL).as_string()), out = id_O;
            return from != BelId() && dedicated_from(ctx->getBelPinWire(from, out), site, pin);
        };
        std::vector<BelId> assign(dcms.size()), best;
        dict<IdString, BelId> best_pick;
        std::vector<int> best_matched(dcms.size());
        std::pair<int, int> best_score(-1, -1);
        pool<BelId> used;
        int budget = 200000;
        auto evaluate = [&]() {
            dict<IdString, BelId> pick;
            std::vector<int> matched(dcms.size());
            dict<IdString, BelId> at;   // (each DCM's site, by name)
            for (size_t k = 0; k < dcms.size(); k++)
                at[dcms[k]->name] = assign[k];
            // the DCM clock inputs a buffer would serve from `b`
            auto serves = [&](CellInfo *buf, BelId b) {
                int n = 0;
                if (NetInfo *o = buf->getPort(id_O))
                    for (auto &usr : o->users)
                        if (usr.cell->type.in(id_DCM, id_DCM_SP) && usr.port.in(id_CLKIN, id_CLKFB) && at.count(usr.cell->name) &&
                            dedicated_from(ctx->getBelPinWire(b, id_O), at.at(usr.cell->name), usr.port))
                            n++;
                return n;
            };
            // the most outputs matched to buffers (augmenting paths), each output trying first the buffers that serve
            // the most DCM inputs
            std::vector<std::pair<CellInfo *, std::vector<BelId>>> options;
            std::vector<size_t> owner;
            for (size_t k = 0; k < dcms.size(); k++)
                for (auto &b : buffers[k]) {
                    std::vector<BelId> list;
                    for (BelId x : reach(assign[k], b.first))
                        if (!taken_buffers.count(x))
                            list.push_back(x);
                    std::stable_sort(list.begin(), list.end(), [&](BelId x, BelId y) { return serves(b.second, x) > serves(b.second, y); });
                    options.emplace_back(b.second, list);
                    owner.push_back(k);
                }
            dict<BelId, size_t> holder;
            std::function<bool(size_t, pool<BelId> &)> augment = [&](size_t i, pool<BelId> &seen) {
                for (BelId b : options[i].second) {
                    if (seen.count(b))
                        continue;
                    seen.insert(b);
                    if (!holder.count(b) || augment(holder.at(b), seen)) {
                        holder[b] = i;
                        return true;
                    }
                }
                return false;
            };
            for (size_t i = 0; i < options.size(); i++) {
                pool<BelId> seen;
                augment(i, seen);
            }
            for (auto &h : holder) {
                pick[options[h.second].first->name] = h.first;
                matched[owner[h.second]]++;
            }
            int outs = 0, ins = 0;
            for (size_t k = 0; k < dcms.size(); k++) {
                outs += matched[k];
                for (IdString pin : {id_CLKIN, id_CLKFB})
                    ins += dedicated_input(dcms[k]->getPort(pin), assign[k], pin, pick) ? 1 : 0;
            }
            if (std::make_pair(outs, ins) > best_score)
                best_score = std::make_pair(outs, ins), best = assign, best_pick = pick, best_matched = matched;
        };
        std::function<void(size_t)> search = [&](size_t k) {
            if (k == dcms.size()) {
                budget--;
                evaluate();
                return;
            }
            for (BelId s : sites[k]) {
                if (used.count(s) || (budget < 0 && !best.empty()))
                    continue;
                used.insert(s);
                assign[k] = s;
                search(k + 1);
                used.erase(s);
            }
        };
        search(0);
        if (best.empty())
            log_error("DCM %s: no free DCM site.\n", ctx->nameOf(dcms.back()));
        for (size_t k = 0; k < dcms.size(); k++) {
            CellInfo *c = dcms[k];
            c->attrs[id_BEL] = std::string(ctx->nameOfBel(best[k]));
            for (auto &b : buffers[k])
                if (best_pick.count(b.second->name)) {
                    b.second->attrs[id_BEL] = std::string(ctx->nameOfBel(best_pick.at(b.second->name)));
                    taken_buffers.insert(best_pick.at(b.second->name));
                }
            log_info("DCM %s on %s: %d of %d clock output(s) on their dedicated paths to global buffers.\n", ctx->nameOf(c), ctx->nameOfBel(best[k]),
                     best_matched[k], int(buffers[k].size()));
            warn_clkin_from_pad(c, best[k]);
            NetInfo *dssen = c->getPort(ctx->id("DSSEN"));
            if (dssen && dssen->driver.cell && dssen->driver.cell->type.in(id_GND, id_VCC))
                c->disconnectPort(ctx->id("DSSEN"));
            c->type = id_DCM;
            hard_ports(c, [&](const std::string &name) -> std::vector<std::string> {
                std::smatch q;
                if (std::regex_match(name, q, status_re))
                    return {"STATUS" + q[1].str()};
                return pins.count(name) ? std::vector<std::string>{name} : std::vector<std::string>{};
            });
        }
    }

    // ------------------------------------------------------------------ the other global buffers
    // The buffers left after the clock pads and the DCMs: on the free top / bottom buffers in Silinx's BUFG_ORDER (place.js:
    // X2Y11, X2Y10, X1Y11, X1Y10, X2Y1, X2Y0, X1Y1, X1Y0, the lines 4 to 7 and 0 to 3), which reach the whole chip, then on
    // the side buffers. Placed here, not by the placer: their loads' places depend on them (clocks_reach).
    void place_buffers()
    {
        std::vector<CellInfo *> left;
        for (auto &cell : ctx->cells)
            if (cell.second->type == id_BUFGMUX && !cell.second->attrs.count(id_BEL))
                left.push_back(cell.second.get());
        std::sort(left.begin(), left.end(), [](const CellInfo *a, const CellInfo *b) { return a->name < b->name; });
        std::vector<BelId> order;
        for (int k : {4, 5, 6, 7, 0, 1, 2, 3})
            order.push_back(line_buffer(0, k));
        for (int half : {-1, 1})
            for (int k = 0; k < 8; k++)
                order.push_back(line_buffer(half, k));
        for (CellInfo *c : left) {
            BelId got;
            for (BelId b : order)
                if (b != BelId() && !taken_buffers.count(b) && pair_fits(c, b)) {
                    got = b;
                    break;
                }
            if (got == BelId())
                log_error("%s: no free global buffer (BUFGMUX) left.\n", ctx->nameOf(c));
            taken_buffers.insert(got);
            buffer_cells[got] = c;
            c->attrs[id_BEL] = std::string(ctx->nameOfBel(got));
        }
    }

    // ------------------------------------------------------------------ block RAMs and multipliers
    // A RAMB16_S<w>[_S<w>] becomes a RAMB16, its pins as ISE's map writes them (Silinx's pack-bram.js): a port of w bits
    // on ADDR<P>(14 - n)..ADDR<P>13 (n address bits), DI<P>0.., DIP<P>0.. (port A alone: no letter in the cell's names).
    // A MULT18X18 / MULT18X18S / MULT18X18SIO becomes a MULT18X18SIO (Silinx's pack-dcm-mult.js): MULT18X18S's C on CLK,
    // CE on CEA / CEB / CEP, R on RSTA / RSTB / RSTP; a MULT18X18's enables and clock at 0, its resets at 1; its timing
    // variant by its registers. A constant on a pin: a GND source (a slice of its own) per cell, a VCC site per pin. The
    // undriven inputs (x) are left unconnected. The cascade (B_INPUT = CASCADE): B from BCIN, the BCOUT of the multiplier
    // below; its B pins left unconnected (ISE's DRC warns of them, PhysDesignRules:1135), a BCIN without CASCADE too.
    // A BSCAN_SPARTAN3 becomes the BSCAN site's BEL (Silinx #3176), its pins as they are.
    dict<std::pair<IdString, int>, NetInfo *> hard_consts;

    // Where the VCC site that reaches a pin of a block (`type`: RAMB16 / MULT18X18SIO) is, from the block's own BEL: the
    // BRAM<k>_SMALL tile beside the pin's row, whose BRAM_VCC_WIRE drives the pin's wire (the same at every block)
    dict<std::pair<IdString, IdString>, Loc> vcc_offsets;

    Loc vcc_offset(IdString type, IdString port)
    {
        auto key = std::make_pair(type, port);
        auto found = vcc_offsets.find(key);
        if (found != vcc_offsets.end())
            return found->second;
        BelId bel;
        for (BelId b : ctx->getBels())
            if (ctx->getBelType(b) == type) {
                bel = b;
                break;
            }
        Loc at = ctx->getBelLocation(bel), v = ctx->getBelLocation(vcc_near(bel, port));
        return vcc_offsets[key] = Loc(v.x - at.x, v.y - at.y, v.z);
    }

    // the VCC site that reaches a pin of a BEL
    BelId vcc_near(BelId bel, IdString port) const
    {
        BelId vcc = vcc_reaching(bel, port);
        if (vcc == BelId())
            log_error("%s pin %s: no VCC site reaches it\n", ctx->nameOfBel(bel), port.c_str(ctx));
        return vcc;
    }

    // the VCC site that reaches a pin of a BEL in at most three PIPs, none if no one does
    BelId vcc_reaching(BelId bel, IdString port) const
    {
        std::vector<WireId> wires = {ctx->getBelPinWire(bel, port)};
        for (int hop = 0; hop < 3; hop++) {
            std::vector<WireId> up;
            for (WireId w : wires)
                for (PipId pip : ctx->getPipsUphill(w)) {
                    WireId src = ctx->getPipSrcWire(pip);
                    for (BelPin bp : ctx->getWireBelPins(src))
                        if (ctx->getBelType(bp.bel) == ctx->id("VCCSRC"))
                            return bp.bel;
                    up.push_back(src);
                }
            wires = up;
        }
        return BelId();
    }

    NetInfo *hard_const(CellInfo *ci, int v, IdString port)
    {
        // (a DCM is placed by now, and the sites differ in shape: its 1s from the VCC site of its own tile, fixed there)
        if (v && ci->type == id_DCM) {
            BelId vcc = vcc_near(ctx->getBelByNameStr(ci->attrs.at(id_BEL).as_string()), port);
            Loc l = ctx->getBelLocation(vcc);
            auto key = std::make_pair(ci->name, 1 + l.x * 4096 + l.y * 64 + l.z);
            auto found = hard_consts.find(key);
            if (found != hard_consts.end())
                return found->second;
            IdString name = ctx->id(ci->name.str(ctx) + "$vcc");
            CellInfo *src = ctx->createCell(name, ctx->id("VCCSRC"));
            src->addOutput(id_O);
            src->attrs[id_BEL] = std::string(ctx->nameOfBel(vcc));
            NetInfo *n = ctx->createNet(ctx->idf("%s$o", name.c_str(ctx)));
            src->connectPort(id_O, n);
            return hard_consts[key] = n;
        }
        // (a slice's Y alone, for the cell's 0s; for its 1s the VCC site beside each pin, which reaches nothing else, in
        // the cell's cluster: XDL's gnd / vcc nets, which ISE takes for constants)
        Loc off = v ? vcc_offset(ci->type, port) : Loc();
        auto key = std::make_pair(ci->name, v ? 1 + off.x * 4096 + off.y * 64 + off.z : 0);
        auto found = hard_consts.find(key);
        if (found != hard_consts.end())
            return found->second;
        IdString name = v ? ctx->idf("%s$vcc_%d_%d", ci->name.c_str(ctx), off.y, off.z) : ctx->id(ci->name.str(ctx) + "$gnd");
        CellInfo *src = ctx->createCell(name, ctx->id(v ? "VCCSRC" : "GNDSRC"));
        src->addOutput(id_O);
        NetInfo *n = ctx->createNet(ctx->idf("%s$o", name.c_str(ctx)));
        src->connectPort(id_O, n);
        if (v) {
            ci->cluster = ci->name;
            ci->constr_children.push_back(src);
            src->cluster = ci->name;
            src->constr_x = off.x;
            src->constr_y = off.y;
            src->constr_z = off.z;
            src->constr_abs_z = true;
        }
        hard_consts[key] = n;
        return n;
    }

    // the cell's ports renamed (`to`: the new name of a port, empty to drop it); a constant input on its shared LUT
    void hard_ports(CellInfo *ci, std::function<std::vector<std::string>(const std::string &)> to)
    {
        std::vector<std::tuple<IdString, PortType, NetInfo *>> old;
        for (auto &port : ci->ports)
            old.emplace_back(port.first, port.second.type, port.second.net);
        for (auto &o : old) {
            ci->disconnectPort(std::get<0>(o));
            ci->ports.erase(std::get<0>(o));
        }
        for (auto &o : old) {
            auto [name, type, net] = o;
            for (auto &n : to(name.str(ctx))) {
                IdString port = ctx->id(n);
                if (type == PORT_IN) {
                    if (!net || !net->driver.cell)
                        continue;   // (undriven: x)
                    if (net->driver.cell->type.in(id_GND, id_VCC))
                        net = hard_const(ci, net->driver.cell->type == id_VCC, port);
                    ci->addInput(port);
                } else {
                    if (!net || net->users.entries() == 0)
                        continue;
                    ci->addOutput(port);
                }
                ci->connectPort(port, net);
            }
        }
    }

    void tie_hard(CellInfo *ci, const char *port, int v)
    {
        IdString p = ctx->id(port);
        ci->addInput(p);
        ci->connectPort(p, hard_const(ci, v, p));
    }

    void pack_hard()
    {
        static const std::regex bram_re("RAMB16_S(1|2|4|9|18|36)(_S(1|2|4|9|18|36))?");
        static const std::regex mult_re("MULT18X18(S|SIO)?");
        static const std::regex pin_re("([A-Z]+?)([AB])?(\\[(\\d+)\\])?");
        static const std::regex mpin_re("(A|B|P|BCIN|BCOUT)(\\[(\\d+)\\])?");
        static const std::map<int, int> addr_bits = {{1, 14}, {2, 13}, {4, 12}, {9, 11}, {18, 10}, {36, 9}};
        std::vector<CellInfo *> cells;
        for (auto &cell : ctx->cells)
            cells.push_back(cell.second.get());
        for (CellInfo *ci : cells) {
            std::string type = ci->type.str(ctx);
            std::smatch m;
            if (std::regex_match(type, m, bram_re)) {
                bool single = !m[2].matched;
                std::map<char, int> width = {{'A', std::stoi(m[1])}};
                if (!single)
                    width['B'] = std::stoi(m[3]);
                ci->type = ctx->id("RAMB16");   // (first: the VCC sites of its pins, vcc_offset)
                hard_ports(ci, [&](const std::string &name) -> std::vector<std::string> {
                    std::smatch q;
                    if (!std::regex_match(name, q, pin_re))
                        return {};
                    std::string base = q[1], idx = q[4];
                    static const std::set<std::string> known = {"DOP", "DIP", "DO", "DI", "ADDR", "CLK", "EN", "SSR", "WE"};
                    if (!known.count(base))
                        return {};
                    char port = single ? 'A' : (q[2].matched ? q[2].str()[0] : 0);
                    if (!width.count(port) || (single && q[2].matched))
                        return {};
                    int i = idx.empty() ? 0 : std::stoi(idx);
                    if (base == "ADDR")
                        return {stringf("ADDR%c%d", port, 14 - addr_bits.at(width[port]) + i)};
                    if (base == "DO" || base == "DI" || base == "DOP" || base == "DIP")
                        return {stringf("%s%c%d", base.c_str(), port, i)};
                    return {stringf("%s%c", base.c_str(), port)};
                });
                for (auto &w : width)
                    ci->params[ctx->idf("PORT%c_WIDTH", w.first)] = Property(w.second, 32);
                ci->params[ctx->id("SILINX_TYPE")] = std::string(type);
            } else if (std::regex_match(type, mult_re)) {
                auto param = [&](const char *k, int dflt) {
                    auto f = ci->params.find(ctx->id(k));
                    return f == ci->params.end() ? dflt : (f->second.is_string ? std::stoi(f->second.as_string()) : f->second.as_int64());
                };
                auto b_input = ci->params.find(ctx->id("B_INPUT"));
                bool sio = type == "MULT18X18SIO", s = type == "MULT18X18S";
                bool casc = sio && b_input != ci->params.end() && b_input->second.is_string &&
                            b_input->second.as_string().rfind("CASCADE", 0) == 0;
                ci->type = ctx->id("MULT18X18SIO");
                hard_ports(ci, [&](const std::string &name) -> std::vector<std::string> {
                    std::smatch q;
                    if (std::regex_match(name, q, mpin_re)) {
                        if ((q[1] == "BCIN" && !casc) || (q[1] == "B" && casc))
                            return {};
                        return {q[1].str() + (q[3].matched ? q[3].str() : "0")};
                    }
                    if (s) {
                        if (name == "C")
                            return {"CLK"};
                        if (name == "CE")
                            return {"CEA", "CEB", "CEP"};
                        if (name == "R")
                            return {"RSTA", "RSTB", "RSTP"};
                        return {};
                    }
                    static const std::set<std::string> ctl = {"CLK", "CEA", "CEB", "CEP", "RSTA", "RSTB", "RSTP"};
                    return sio && ctl.count(name) ? std::vector<std::string>{name} : std::vector<std::string>{};
                });
                if (type == "MULT18X18") {
                    for (const char *p : {"CEA", "CEB", "CEP", "CLK"})
                        tie_hard(ci, p, 0);
                    for (const char *p : {"RSTA", "RSTB", "RSTP"})
                        tie_hard(ci, p, 1);
                }
                int areg = sio ? param("AREG", 1) : 0, breg = sio ? param("BREG", 1) : 0, preg = sio ? param("PREG", 1) : s ? 1 : 0;
                ci->params[ctx->id("AREG")] = Property(areg, 32);
                ci->params[ctx->id("BREG")] = Property(breg, 32);
                ci->params[ctx->id("PREG")] = Property(preg, 32);
                ci->params[ctx->id("B_INPUT")] = std::string(casc ? "CASCADE" : "DIRECT");
                ci->params[ctx->id("SILINX_TYPE")] = std::string(type);
                IdString variant = ctx->id(areg || breg ? "MULT_IREG" : preg ? "MULT_PREG" : "MULT_COMB");
                if (ctx->speed_grade)
                    ci->timing_index = ctx->get_cell_timing_idx(variant);
            } else if (type == "BSCAN_SPARTAN3") {
                // the JTAG's user access (Silinx #3176: the logic analyzer's link): the BSCAN site's BEL, its pins as
                // the primitive's; an output nothing reads left off, a constant TDO on a GND source (ISE's: a slice's Y)
                static const std::set<std::string> bscan_pins = {"CAPTURE", "DRCK1", "DRCK2", "RESET", "SEL1", "SEL2",
                                                                 "SHIFT", "TDI", "UPDATE", "TDO1", "TDO2"};
                ci->type = ctx->id("BSCAN");
                hard_ports(ci, [&](const std::string &name) -> std::vector<std::string> {
                    return bscan_pins.count(name) ? std::vector<std::string>{name} : std::vector<std::string>{};
                });
                ci->params[ctx->id("SILINX_TYPE")] = std::string(type);
            }
        }
    }

    // ------------------------------------------------------------------ wide multiplexers
    // A MUXF5 takes its slice's two LUTs (I1 on F, I0 on G) and BX. A tree of MUXF5 .. MUXF8 takes the dedicated F5 / FX
    // wires, as Silinx's packer (fpga/pack-muxes.js, its WIDE_MUX): each input of a MUXF6 / F7 / F8 the output of the
    // level below, nothing else claiming it. A slice is (column, row) in a CLB's four: a MUXF6 at (c, 0) reads (I1) the F5
    // at (c, 0) and (I0) at (c, 1); a MUXF7 at (0, 1) the F6s at (0, 0) and (1, 0); a MUXF8 at (1, 1) the F7s at (0, 1) and
    // (0, 3), the CLB above. One cluster, from the tree's top; any other multiplexer becomes a LUT, O = S ? I1 : I0.

    // a multiplexer as a LUT4: I0, I1, S on I2
    void mux_to_lut(CellInfo *m)
    {
        m->renamePort(id_S, id_I2);
        m->params[id_INIT] = Property(0xCACA, 16);
        m->type = id_LUT4;
    }

    // the LUT on a MUXF5's input: the net's driver when a LUT4 feeding only this input, a copy of it when it feeds others,
    // else a LUT passing the net through
    CellInfo *input_lut(CellInfo *m, IdString port)
    {
        NetInfo *n = m->getPort(port);
        CellInfo *d = n ? n->driver.cell : nullptr;
        if (d && d->type == id_LUT4 && d->cluster == ClusterId() && n->users.entries() == 1)
            return d;
        CellInfo *lut;
        IdString name = ctx->idf("%s$%s", m->name.c_str(ctx), port.c_str(ctx));
        NetInfo *o = d && d->type == id_LUT4 ? copy_lut(d, name, &lut) : pass_lut(n, name, &lut);
        if (!n)
            lut->params[id_INIT] = Property(0, 16);
        m->disconnectPort(port);
        m->connectPort(port, o);
        return lut;
    }

    // the flip-flop a multiplexer's output feeds (D), when not in a cluster yet
    CellInfo *output_ff(CellInfo *m)
    {
        if (NetInfo *o = m->getPort(id_O))
            for (auto &usr : o->users)
                if (usr.cell->type == id_FF && usr.port == id_D && usr.cell->cluster == ClusterId())
                    return usr.cell;
        return nullptr;
    }

    // a cluster rooted at `root`, its other cells at z relative to it
    void make_cluster(CellInfo *root, const std::vector<std::pair<CellInfo *, int>> &cells)
    {
        root->cluster = root->name;
        root->constr_abs_z = false;
        for (auto [c, dz] : cells) {
            root->constr_children.push_back(c);
            c->cluster = root->name;
            c->constr_x = 0;
            c->constr_y = 0;
            c->constr_z = dz;
            c->constr_abs_z = false;
        }
    }

    // a MUXF5's cells at z relative to its F LUT: (its F LUT, then the others)
    std::vector<std::pair<CellInfo *, int>> f5_cells(CellInfo *m)
    {
        CellInfo *f = input_lut(m, id_I1), *g = input_lut(m, id_I0);
        return {{f, 0}, {g, Z_GLUT - Z_FLUT}, {m, Z_F5MUX - Z_FLUT}};
    }

    static int mux_level(const CellInfo *m)
    {
        return m->type == id_MUXF5 ? 5 : m->type == id_MUXF6 ? 6 : m->type == id_MUXF7 ? 7 : m->type == id_MUXF8 ? 8 : 0;
    }

    // the tree under m, or false (nothing claimed): its multiplexers, I1's side first
    bool mux_tree(CellInfo *m, const pool<IdString> &claimed, std::vector<CellInfo *> &tree)
    {
        tree.push_back(m);
        if (mux_level(m) == 5)
            return true;
        for (IdString port : {id_I1, id_I0}) {
            NetInfo *n = m->getPort(port);
            CellInfo *d = n ? n->driver.cell : nullptr;
            if (!d || mux_level(d) != mux_level(m) - 1 || claimed.count(d->name) ||
                std::find(tree.begin(), tree.end(), d) != tree.end() || !mux_tree(d, claimed, tree))
                return false;
        }
        return true;
    }

    // a tree's cells from the multiplexer m in slice (col, row): each at z and y relative to the top one's FXMUX
    void place_mux(CellInfo *m, int col, int row, int top_col, int top_row, std::vector<std::tuple<CellInfo *, int, int>> &out)
    {
        int y = -(row >> 1) + (top_row >> 1);   // (a slice's row up: the tile's y down)
        auto site = [](int c, int r) { return 2 * c + (r & 1); };
        int dz = (site(col, row) - site(top_col, top_row)) * Z_STRIDE - Z_FXMUX;
        if (mux_level(m) == 5) {
            for (auto [c, z] : f5_cells(m))
                out.emplace_back(c, y, dz + Z_FLUT + z);
            return;
        }
        if (col != top_col || row != top_row)   // (not the top itself: the cluster's root)
            out.emplace_back(m, y, dz + Z_FXMUX);
        int l = mux_level(m);
        CellInfo *a = m->getPort(id_I1)->driver.cell, *b = m->getPort(id_I0)->driver.cell;
        if (l == 6) {
            place_mux(a, col, row, top_col, top_row, out);
            place_mux(b, col, row + 1, top_col, top_row, out);
        } else if (l == 7) {
            place_mux(a, col, row - 1, top_col, top_row, out);
            place_mux(b, col + 1, row - 1, top_col, top_row, out);
        } else {
            place_mux(a, col - 1, row, top_col, top_row, out);
            place_mux(b, col - 1, row + 2, top_col, top_row, out);
        }
    }

    // The slices of the wide multiplexers' clusters, for the flip-flops alone (ffs_into_chains): each slice's flip-flops,
    // BX (its F5MUX's select) and BY (its FiMUX's select, if it has one), where its FFX is from the cluster's root.
    struct MuxSlice
    {
        IdString root;
        int dy, dz;
        std::vector<CellInfo *> cells;
        CellInfo *ff[2] = {nullptr, nullptr};
        NetInfo *b[2] = {nullptr, nullptr};
    };
    std::vector<MuxSlice> mux_slices;

    // root at `root_z` in its slice; cells: (cell, y, z) from the root
    void record_mux_slices(CellInfo *root, int root_z, const std::vector<std::tuple<CellInfo *, int, int>> &cells)
    {
        std::map<std::pair<int, int>, MuxSlice> by_slice;   // by (y, the slice's z from the root's slice)
        auto add = [&](CellInfo *c, int y, int dz) {
            int z = dz + root_z, k = ((z % Z_STRIDE) + Z_STRIDE) % Z_STRIDE, slice = (z - k) / Z_STRIDE;
            MuxSlice &s = by_slice[{y, slice}];
            s.root = root->name;
            s.dy = y;
            s.dz = slice * Z_STRIDE + Z_FFX - root_z;
            s.cells.push_back(c);
            if (k == Z_FFX || k == Z_FFY)
                s.ff[k - Z_FFX] = c;
            else if (k == Z_F5MUX)
                s.b[0] = c->getPort(id_S);
            else if (k == Z_FXMUX)
                s.b[1] = c->getPort(id_S);
        };
        add(root, 0, 0);
        for (auto [c, y, dz] : cells)
            add(c, y, dz);
        for (auto &s : by_slice)
            mux_slices.push_back(s.second);
    }

    void pack_muxes()
    {
        std::vector<CellInfo *> levels[9];
        for (auto &cell : ctx->cells)
            if (int l = mux_level(cell.second.get()))
                levels[l].push_back(cell.second.get());
        pool<IdString> claimed;
        int trees[9] = {0}, luts = 0;
        for (int l : {8, 7, 6}) {
            for (CellInfo *m : levels[l]) {
                if (claimed.count(m->name))
                    continue;
                std::vector<CellInfo *> tree;
                if (!mux_tree(m, claimed, tree)) {
                    mux_to_lut(m);
                    luts++;
                    continue;
                }
                for (CellInfo *t : tree)
                    claimed.insert(t->name);
                // the top's place: an F6 at (0, 0), an F7 at (0, 1), an F8 at (1, 1)
                int col = l == 8, row = l != 6;
                std::vector<std::tuple<CellInfo *, int, int>> cells;
                place_mux(m, col, row, col, row, cells);
                if (CellInfo *ff = output_ff(m))
                    cells.emplace_back(ff, 0, Z_FFY - Z_FXMUX);
                m->cluster = m->name;
                m->constr_abs_z = false;
                for (auto [c, y, dz] : cells) {
                    m->constr_children.push_back(c);
                    c->cluster = m->name;
                    c->constr_x = 0;
                    c->constr_y = y;
                    c->constr_z = dz;
                    c->constr_abs_z = false;
                }
                record_mux_slices(m, Z_FXMUX, cells);
                trees[l]++;
            }
        }
        for (CellInfo *m : levels[5]) {
            if (claimed.count(m->name))
                continue;
            auto cells = f5_cells(m);
            if (CellInfo *ff = output_ff(m))
                cells.emplace_back(ff, Z_FFX - Z_FLUT);
            CellInfo *root = cells.front().first;
            cells.erase(cells.begin());
            make_cluster(root, cells);
            std::vector<std::tuple<CellInfo *, int, int>> placed;
            for (auto [c, dz] : cells)
                placed.emplace_back(c, 0, dz);
            record_mux_slices(root, Z_FLUT, placed);
            trees[5]++;
        }
        if (trees[5] + trees[6] + trees[7] + trees[8] + luts)
            log_info("Packed %d MUXF8, %d MUXF7, %d MUXF6 and %d MUXF5 cluster(s), %d wide multiplexer(s) as LUTs.\n", trees[8], trees[7],
                     trees[6], trees[5], luts);
    }

    // ------------------------------------------------------------------ distributed RAMs and shift registers
    // On a SLICEM, as Silinx's packer (fpga/pack-mems.js), so as ISE's map. Each LUT used is a MEM16: its address on the
    // site's pins, the write clock on CLK, the write or shift enable on SR (none: tied to 1), the data on BX / BY, or the
    // stage before through SHIFTIN.
    //   RAM16X1S, SRL16*: G, then F for another of the same controls (a RAM: and the same address);
    //   RAM16X1D: G the write port and SPO, F read at DPRA (DPO), written at G's address;
    //   RAM32X1S: G addresses 0-15, F 16-31, A4 on BX, O an F5 of the two;
    //   a shift register read at its last stage into another's D: G then F, on SHIFTIN;
    //   SRLC16E chained through Q15: up to four, G and F of X0Y1 of a CLB, then of X0Y0 (SHIFTOUT -> SHIFTIN).
    // A slice is one cluster, from its first G. A flip-flop of the same clock, with no enable and no set / reset, joins its
    // shift register's side when the shift is always enabled.
    static uint64_t param_bits(const CellInfo *c, IdString p)
    {
        auto it = c->params.find(p);
        return it == c->params.end() ? 0 : uint64_t(it->second.as_int64());
    }

    struct MemCell
    {
        CellInfo *c;
        NetInfo *clk, *en;
        bool inv, srl;
    };

    bool is_mem_type(IdString t) const
    {
        static const std::regex re("(RAM16X1S|RAM16X1D|RAM32X1S|SRLC?16E?(_1)?)");
        return std::regex_match(t.str(ctx), re);
    }

    // a MEM16 of `from`'s controls: its address nets, data, output, contents
    CellInfo *new_mem(const std::string &name, CellInfo *from, const char *addr, NetInfo *d, NetInfo *o, uint64_t init, const char *mode)
    {
        CellInfo *m = ctx->createCell(ctx->id(name), id_MEM16);
        for (int k = 0; k < 4; k++) {
            m->addInput(ctx->idf("A%d", k));
            if (NetInfo *a = from->getPort(ctx->idf("%s%d", addr, k)))
                m->connectPort(ctx->idf("A%d", k), a);
        }
        for (IdString p : {id_D, id_CLK, id_SR})
            m->addInput(p);
        m->addOutput(id_O);
        if (d)
            m->connectPort(id_D, d);
        m->connectPort(id_CLK, from->getPort(id_CLK));
        m->connectPort(id_SR, from->getPort(id_SR));
        if (o)
            m->connectPort(id_O, o);
        m->params[id_INIT] = Property(init & 0xFFFF, 16);
        m->params[id_MODE] = std::string(mode);
        m->params[id_CLKINV] = from->params.at(id_CLKINV);
        return m;
    }

    void pack_mems()
    {
        std::vector<MemCell> mems;
        dict<IdString, int> index;
        for (auto &cell : ctx->cells) {
            CellInfo *c = cell.second.get();
            if (!is_mem_type(c->type))
                continue;
            std::string t = c->type.str(ctx);
            bool srl = t[0] == 'S';
            const char *pin = srl ? "CLK" : "WCLK";
            bool inv = (t.size() > 2 && t.substr(t.size() - 2) == "_1") != (param_bits(c, ctx->idf("IS_%s_INVERTED", pin)) & 1);
            if (!srl)
                rename_port(c, "WCLK", id_CLK);
            rename_port(c, srl ? "CE" : "WE", id_SR);
            if (srl)
                rename_port(c, "Q", id_O);
            c->params[id_CLKINV] = Property(inv ? 1 : 0, 1);
            NetInfo *en = c->getPort(id_SR);
            if (en && is_constant(en, id_VCC)) {
                c->disconnectPort(id_SR);
                en = nullptr;
            }
            index[c->name] = mems.size();
            mems.push_back(MemCell{c, c->getPort(id_CLK), en, inv, srl});
        }
        if (mems.empty())
            return;
        auto same_key = [](const MemCell &a, const MemCell &b) { return a.clk == b.clk && a.en == b.en && a.inv == b.inv && a.srl == b.srl; };
        // the slice's enable when it has none (one constant for the slice's two sides, which share SR: `shared`, the
        // other side's), and the address bits a cell leaves out
        auto tie = [&](CellInfo *m, NetInfo *shared = nullptr) {
            if (!m->ports.count(id_SR))
                m->addInput(id_SR);
            if (!m->getPort(id_SR))
                m->connectPort(id_SR, shared ? shared : constant_net(ctx->idf("%s$en", m->name.c_str(ctx)), id_VCC));
        };
        auto as_mem = [&](CellInfo *c, const char *mode) {
            c->type = id_MEM16;
            c->params[id_MODE] = std::string(mode);
            c->params[id_INIT] = Property(param_bits(c, id_INIT) & 0xFFFF, 16);
            if (mode[0] == 'S')
                c->timing_index = ctx->get_cell_timing_idx(ctx->id("MEM16S"));
            for (int k = 0; k < 4; k++)
                if (!c->ports.count(ctx->idf("A%d", k)))
                    c->addInput(ctx->idf("A%d", k));
        };
        // the next shift register through Q15, if any
        auto q15_next = [&](const MemCell &m) -> int {
            NetInfo *n = m.c->getPort(ctx->id("Q15"));
            if (!n || n->users.entries() == 0)
                return -1;
            PortRef u = *n->users.begin();
            auto it = index.find(u.cell->name);
            if (n->users.entries() != 1 || u.port != id_D || it == index.end() || !same_key(m, mems[it->second]))
                log_error("%s: the cascade output Q15 into anything but the D of one shift register of the same clock and enable is not supported.\n", ctx->nameOf(m.c));
            return it->second;
        };
        std::vector<bool> used(mems.size(), false), has_prev(mems.size(), false);
        std::vector<int> next(mems.size(), -1);
        for (int i = 0; i < int(mems.size()); i++)
            if (mems[i].srl && (next[i] = q15_next(mems[i])) >= 0)
                has_prev[next[i]] = true;
        std::vector<CellInfo *> dead;
        // the flip-flop an always shifting side's output feeds
        auto side_ff = [&](const MemCell &m, CellInfo *c) -> CellInfo * {
            NetInfo *o = c->getPort(id_O);
            if (!o || !m.srl || m.en || m.inv)
                return nullptr;
            for (auto &usr : o->users)
                if (usr.cell->type == id_FF && usr.port == id_D && usr.cell->cluster == ClusterId() && usr.cell->getPort(id_CLK) == m.clk &&
                    !usr.cell->getPort(id_CE) && !usr.cell->getPort(id_SR) && !flag(usr.cell, id_CLKINV) && !flag(usr.cell, id_LATCH))
                    return usr.cell;
            return nullptr;
        };
        int slices = 0;
        // one slice: its G and F (either side's flip-flop with it), `dz` from the cluster's root
        auto slice = [&](std::vector<std::pair<CellInfo *, int>> &cells, const MemCell &m, CellInfo *g, CellInfo *f, int dz) {
            NetInfo *en = nullptr;
            for (auto [c, zm, zf] : {std::make_tuple(g, Z_GMEM, Z_FFY), std::make_tuple(f, Z_FMEM, Z_FFX)}) {
                if (!c)
                    continue;
                tie(c, en);
                en = c->getPort(id_SR);
                // (a side's own BEL type: a slice's first memory on G, as the data's multiplexers want it)
                if (c->timing_index == -1)
                    c->timing_index = ctx->get_cell_timing_idx(id_MEM16);
                c->type = zm == Z_GMEM ? id_MEM16G : id_MEM16F;
                cells.emplace_back(c, dz + zm - Z_GMEM);
                if (CellInfo *ff = side_ff(m, c)) {
                    ff->cluster = g->name;   // (taken: not another side's)
                    cells.emplace_back(ff, dz + zf - Z_GMEM);
                }
            }
            slices++;
        };
        auto cluster = [&](std::vector<std::pair<CellInfo *, int>> &cells) {
            CellInfo *root = cells.front().first;
            cells.erase(cells.begin());
            make_cluster(root, cells);
        };
        for (int i = 0; i < int(mems.size()); i++) {
            if (has_prev[i] || next[i] < 0)
                continue;
            std::vector<int> chain;
            for (int k = i; k >= 0 && chain.size() <= 4; k = next[k])
                chain.push_back(k);
            if (chain.size() > 4)
                log_error("%s: a chain of more than 4 shift registers through Q15 is not supported (the two SLICEMs of a CLB).\n", ctx->nameOf(mems[i].c));
            std::vector<CellInfo *> c;
            for (int k : chain) {
                used[k] = true;
                as_mem(mems[k].c, "SHIFT");
                c.push_back(mems[k].c);
            }
            std::vector<std::pair<CellInfo *, int>> cells;
            slice(cells, mems[i], c[0], c[1], 0);
            if (c.size() > 2)
                slice(cells, mems[i], c[2], c.size() > 3 ? c[3] : nullptr, -Z_STRIDE);
            cluster(cells);
        }
        for (int i = 0; i < int(mems.size()); i++)
            if (has_prev[i] && !used[i])
                log_error("%s: a ring of shift registers through Q15 is not supported.\n", ctx->nameOf(mems[i].c));
        auto all_vcc = [&](CellInfo *c) {
            for (int k = 0; k < 4; k++)
                if (!is_constant(c->getPort(ctx->idf("A%d", k)), id_VCC))
                    return false;
            return true;
        };
        for (int i = 0; i < int(mems.size()); i++) {
            if (used[i])
                continue;
            // (the second of a cascade: with the first)
            // (a head's output may feed several: only the first of them is its second, as the head below chooses it)
            bool second = false;
            NetInfo *d = mems[i].c->getPort(id_D);
            for (int h = 0; h < int(mems.size()); h++) {
                if (h == i || used[h] || !mems[h].srl || !mems[i].srl || !same_key(mems[h], mems[i]) || !d || mems[h].c->getPort(id_O) != d || !all_vcc(mems[h].c))
                    continue;
                int first = -1;
                for (int k = 0; k < int(mems.size()) && first < 0; k++)
                    if (k != h && !used[k] && mems[k].srl && same_key(mems[k], mems[h]) && mems[k].c->getPort(id_D) == d)
                        first = k;
                second = second || first == i;
            }
            if (second)
                continue;
            used[i] = true;
            MemCell &m = mems[i];
            CellInfo *c = m.c;
            std::string t = c->type.str(ctx), name = c->name.str(ctx);
            std::vector<std::pair<CellInfo *, int>> cells;
            if (t == "RAM16X1D") {
                tie(c);
                uint64_t init = param_bits(c, id_INIT);
                NetInfo *spo = c->getPort(ctx->id("SPO")), *dpo = c->getPort(ctx->id("DPO"));
                c->disconnectPort(ctx->id("SPO"));
                c->disconnectPort(ctx->id("DPO"));
                CellInfo *g = new_mem(name + ".SLICEM_G", c, "A", c->getPort(id_D), spo, init, "DUAL");
                CellInfo *f = new_mem(name + ".SLICEM_F", c, "DPRA", nullptr, dpo, init, "DUAL");   // (its data: G's, DIF_MUX = ALTDIF)
                f->params[ctx->id("WMATE")] = g->name.str(ctx);
                dead.push_back(c);
                slice(cells, m, g, f, 0);
            } else if (t == "RAM32X1S") {
                tie(c);
                uint64_t init = param_bits(c, id_INIT);
                NetInfo *a4 = c->getPort(ctx->id("A4")), *o = c->getPort(id_O);
                c->disconnectPort(id_O);
                NetInfo *ng = ctx->createNet(ctx->id(name + ".g")), *nf = ctx->createNet(ctx->id(name + ".f"));
                CellInfo *g = new_mem(name + ".SLICEM_G", c, "A", c->getPort(id_D), ng, init, "RAM32G");
                CellInfo *f = new_mem(name + ".SLICEM_F", c, "A", nullptr, nf, init >> 16, "RAM32F");
                f->params[ctx->id("WMATE")] = g->name.str(ctx);
                for (CellInfo *x : {g, f}) {
                    x->addInput(ctx->id("A4"));
                    if (a4)
                        x->connectPort(ctx->id("A4"), a4);
                }
                CellInfo *m5 = ctx->createCell(ctx->id(name + "_F5"), id_MUXF5);
                for (IdString p : {id_I0, id_I1, id_S})
                    m5->addInput(p);
                m5->addOutput(id_O);
                m5->connectPort(id_I0, ng);
                m5->connectPort(id_I1, nf);
                if (a4)
                    m5->connectPort(id_S, a4);
                dead.push_back(c);
                slice(cells, m, g, f, 0);
                cells.emplace_back(m5, Z_F5MUX - Z_GMEM);
                if (o)
                    m5->connectPort(id_O, o);
            } else {
                const char *mode = m.srl ? "SHIFT" : "RAM";
                as_mem(c, mode);
                CellInfo *mate = nullptr;
                // a cascade: this one read at its last stage into another's D, on SHIFTIN
                NetInfo *o = c->getPort(id_O);
                if (m.srl && o && all_vcc(c))
                    for (int k = 0; k < int(mems.size()) && !mate; k++)
                        if (k != i && !used[k] && mems[k].srl && same_key(mems[k], m) && mems[k].c->getPort(id_D) == o) {
                            used[k] = true;
                            mate = mems[k].c;
                            as_mem(mate, mode);
                            NetInfo *q = ctx->createNet(ctx->idf("%s$q15", c->name.c_str(ctx)));
                            if (!c->ports.count(ctx->id("Q15")))
                                c->addOutput(ctx->id("Q15"));
                            c->connectPort(ctx->id("Q15"), q);
                            mate->disconnectPort(id_D);
                            mate->connectPort(id_D, q);
                        }
                for (int k = 0; k < int(mems.size()) && !mate; k++) {
                    if (k == i || used[k] || !same_key(mems[k], m) || mems[k].c->type.str(ctx) != t)
                        continue;
                    bool same = true;
                    for (int a = 0; a < 4 && !m.srl; a++)
                        same = same && mems[k].c->getPort(ctx->idf("A%d", a)) == c->getPort(ctx->idf("A%d", a));
                    if (same) {
                        used[k] = true;
                        mate = mems[k].c;
                        as_mem(mate, mode);
                    }
                }
                slice(cells, m, c, mate, 0);
            }
            cluster(cells);
        }
        for (CellInfo *c : dead) {
            for (auto &port : c->ports)
                if (port.second.net)
                    c->disconnectPort(port.first);
            ctx->cells.erase(c->name);
        }
        log_info("Packed %d memories into %d SLICEMs.\n", int(mems.size()), slices);
    }

    // ------------------------------------------------------------------ constants
    static bool is_constant(const NetInfo *n, IdString value)
    {
        return n && n->driver.cell && n->driver.cell->type == value;
    }

    // Constants the slice takes without a net: a LUT's input (folded into its INIT), a MUXCY's DI (CY0F / CY0G: 0 or 1,
    // the cell's CY0). (A flip-flop's enable at 1, its set / reset at 0: pack_luts_ffs.)
    void fold_constants()
    {
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            if (ci->type == id_LUT4) {
                uint64_t w = ci->params.at(id_INIT).as_int64();
                for (int k = 0; k < 4; k++) {
                    IdString port = ctx->idf("I%d", k);
                    NetInfo *n = ci->getPort(port);
                    int v = is_constant(n, id_VCC) ? 1 : is_constant(n, id_GND) ? 0 : -1;
                    if (v < 0)
                        continue;
                    // input k fixed at v: each entry takes the one with that bit at v
                    uint64_t f = 0;
                    for (int i = 0; i < 16; i++)
                        f |= ((w >> ((i & ~(1 << k)) | (v << k))) & 1ULL) << i;
                    w = f;
                    ci->disconnectPort(port);
                }
                ci->params[id_INIT] = Property(w, 16);
            } else if (ci->type == id_MUXCY) {
                NetInfo *n = ci->getPort(id_DI);
                int v = is_constant(n, id_VCC) ? 1 : is_constant(n, id_GND) ? 0 : -1;
                // (a DI that is the select's own net: read only while S is 0, so a 0, the same function; Silinx's packer
                // routes the LUT's output back in on pin 1, which a slice's DI cannot take from its own LUT here)
                if (n && n == ci->getPort(id_S))
                    v = 0;
                if (v >= 0) {
                    ci->params[id_CY0] = std::string(v ? "1" : "0");
                    ci->disconnectPort(id_DI);
                }
            }
        }
    }

    // A chain's carry in at 1 (through BX): from the VCC site of the CLB, as Silinx's packer (XDL's vcc net), connected
    // once the chain is placed (vcc_carry_ins). By chain, its first stage's cells reading it. A carry in at 0: from a
    // slice's GND source (routed_consts), the chains in gnd_carry_in.
    dict<IdString, std::vector<CellInfo *>> vcc_carry_in;
    pool<IdString> gnd_carry_in;

    void carry_ins_at_constant()
    {
        for (auto &chain : chains)
            for (auto &c : chain.second) {
                NetInfo *ci = c.slice == 0 && (c.z == Z_CYMUXF || c.z == Z_XORF) ? c.cell->getPort(id_CI) : nullptr;
                if (ci && ci->driver.cell && ci->driver.cell->type == id_VCC) {
                    c.cell->disconnectPort(id_CI);
                    vcc_carry_in[chain.first].push_back(c.cell);
                } else if (ci && ci->driver.cell && ci->driver.cell->type == id_GND) {
                    c.cell->disconnectPort(id_CI);
                    routed_const[0].emplace_back(c.cell, id_CI);
                    gnd_carry_in.insert(chain.first);
                }
            }
    }

    // The constants on routing, as Silinx's router ties them (fpga/route.js tieConstants), not a LUT each: a chain's carry
    // in at 0 (above), a pad's output and a flip-flop's D (through BX / BY, as Silinx's packer) at 0 or 1, connected once
    // placed (route_constants): a 1 from the VCC site that reaches the pin, a 0 from the Y of the nearest slice that holds
    // nothing (XDL's gnd net: ISE's map counts no such slice as occupied). By value, the (cell, port) pairs.
    std::vector<std::pair<CellInfo *, IdString>> routed_const[2];

    // a SLICEM memory's address pin (A0-A4: a RAM's or a shift register's read address, a dual-port RAM's DPRA on its F
    // side). At 0 it is routed, as Silinx's packer ties it (fpga/pack-mems.js memLut: a constant 0 on the LUT's pin), not
    // given a LUT each: a 4-deep FIFO of 8 RAM16X1Ds took 32 LUTs for its address bits 2 and 3 (Silinx #2982)
    bool is_mem_address(const CellInfo *c, IdString port) const
    {
        return c->type.in(id_MEM16G, id_MEM16F) && port.in(ctx->id("A0"), ctx->id("A1"), ctx->id("A2"), ctx->id("A3"), ctx->id("A4"));
    }

    void routed_users(CellInfo *src)
    {
        int v = src->type == id_VCC ? 1 : 0;
        std::vector<PortRef> moved;
        for (auto &port : src->ports)
            if (port.second.net)
                for (auto &usr : port.second.net->users)
                    if ((usr.cell->type == id_IOB && usr.port == id_O && usr.cell->attrs.count(id_BEL)
                         && (!v || vcc_reaching(ctx->getBelByNameStr(usr.cell->attrs.at(id_BEL).as_string()), id_O) != BelId()))
                        || (usr.cell->type == id_FF && usr.port == id_D && usr.cell->cluster == ClusterId())
                        || (!v && is_mem_address(usr.cell, usr.port)))
                        moved.push_back(usr);
        for (auto &usr : moved) {
            usr.cell->disconnectPort(usr.port);
            routed_const[v].emplace_back(usr.cell, usr.port);
        }
    }

    void route_constants()
    {
        if (routed_const[0].empty() && routed_const[1].empty())
            return;
        // the slices that hold nothing, by their GND source
        std::vector<BelId> free;
        for (BelId g : ctx->getBels()) {
            if (ctx->getBelType(g) != ctx->id("GNDSRC"))
                continue;
            Loc l = ctx->getBelLocation(g);
            bool empty = true;
            for (int z = l.z - Z_GND; z < l.z && empty; z++) {
                BelId b = ctx->getBelByLocation(Loc(l.x, l.y, z));
                empty = b == BelId() || !ctx->getBoundBelCell(b);
            }
            if (empty)
                free.push_back(g);
        }
        dict<BelId, NetInfo *> source;
        for (int v : {0, 1})
            for (auto &[c, port] : routed_const[v]) {
                BelId src;
                if (v)
                    src = vcc_near(c->bel, port);
                else {
                    Loc at = ctx->getBelLocation(c->bel);
                    int best = -1;
                    for (BelId g : free) {
                        Loc l = ctx->getBelLocation(g);
                        int d = std::abs(l.x - at.x) + std::abs(l.y - at.y);
                        if (best < 0 || d < best)
                            best = d, src = g;
                    }
                    if (src == BelId())
                        log_error("%s pin %s: no free slice for its constant 0\n", ctx->nameOf(c), port.c_str(ctx));
                }
                if (!source.count(src)) {
                    CellInfo *s = ctx->getBoundBelCell(src);
                    if (!s) {
                        IdString name = ctx->idf("$const%d$%s", v, ctx->nameOfBel(src));
                        s = ctx->createCell(name, ctx->id(v ? "VCCSRC" : "GNDSRC"));
                        s->addOutput(id_O);
                        s->connectPort(id_O, ctx->createNet(ctx->idf("%s$o", name.c_str(ctx))));
                        ctx->bindBel(src, s, STRENGTH_LOCKED);
                    }
                    source[src] = s->getPort(id_O);
                }
                c->connectPort(port, source.at(src));
            }
        ctx->assignArchInfo();   // (the new sources' pins, the cells' and nets' indices)
    }

    void vcc_carry_ins()
    {
        dict<BelId, NetInfo *> source;
        for (auto &chain : vcc_carry_in) {
            BelId at = chain.second.front()->bel, vcc = vcc_near(at, id_CI);
            if (!source.count(vcc)) {
                CellInfo *src = ctx->getBoundBelCell(vcc);
                if (!src) {
                    src = ctx->createCell(ctx->idf("%s$vcc", chain.first.c_str(ctx)), ctx->id("VCCSRC"));
                    src->addOutput(id_O);
                    src->connectPort(id_O, ctx->createNet(ctx->idf("%s$vcc$o", chain.first.c_str(ctx))));
                    ctx->bindBel(vcc, src, STRENGTH_LOCKED);
                }
                source[vcc] = src->getPort(id_O);
            }
            for (CellInfo *c : chain.second)
                c->connectPort(id_CI, source.at(vcc));
        }
        if (!vcc_carry_in.empty())
            ctx->assignArchInfo();   // (the new sources' pins, the cells' and nets' indices)
    }

    // The other users of '0' and '1' (a chain's carry in at 0 through BX, a flip-flop's D, an output): a LUT giving 0 /
    // 1, placed and routed as any other. The constant cells left without users go.
    void constants_to_luts()
    {
        carry_ins_at_constant();
        std::vector<IdString> trim;
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            if (ci->type != id_GND && ci->type != id_VCC)
                continue;
            routed_users(ci);
            NetInfo *n = nullptr;
            IdString out;
            for (auto &port : ci->ports)
                if (port.second.net)
                    n = port.second.net, out = port.first;
            if (!n || n->users.entries() == 0) {
                trim.push_back(cell.first);
                continue;
            }
            bool one = ci->type == id_VCC;
            ci->renamePort(out, id_O);
            ci->params[id_INIT] = Property(one ? 0xFFFF : 0, 16);
            ci->type = id_LUT4;
        }
        for (auto c : trim) {
            CellInfo *ci = ctx->cells.at(c).get();
            for (auto &port : ci->ports)
                if (port.second.net)
                    ctx->nets.erase(port.second.net->name);
            ctx->cells.erase(c);
        }
    }

    // ------------------------------------------------------------------ carry chains
    // A chain: its stages (a MUXCY and the XORCY on the same carry in, or an XORCY alone at the end), two to a slice (F
    // then G), up a column of slices (COUT -> CIN). Each stage's S / LI is its own LUT's output (a LUT passing the net
    // through when it is not one); the sum's flip-flop goes with it. The chain is a cluster whose placement follows the
    // carry wiring (getClusterPlacement).
    struct ChainCell
    {
        CellInfo *cell;
        int slice, z;
    };
    dict<IdString, std::vector<ChainCell>> chains;   // by the cluster's root
    mutable dict<BelId, BelId> next_carry_cache;

    // a LUT4 passing `in` through (I0), its output a new net
    NetInfo *pass_lut(NetInfo *in, IdString name, CellInfo **lut)
    {
        CellInfo *l = ctx->createCell(name, id_LUT4);
        l->addInput(id_I0);
        l->addOutput(id_O);
        l->params[id_INIT] = Property(0xAAAA, 16);
        NetInfo *out = ctx->createNet(ctx->idf("%s$o", name.c_str(ctx)));
        if (in)
            l->connectPort(id_I0, in);
        l->connectPort(id_O, out);
        *lut = l;
        return out;
    }

    // a copy of a LUT4, on the same inputs, its output a new net
    NetInfo *copy_lut(const CellInfo *d, IdString name, CellInfo **lut)
    {
        CellInfo *l = ctx->createCell(name, id_LUT4);
        for (IdString p : {id_I0, id_I1, id_I2, id_I3})
            if (d->ports.count(p)) {
                l->addInput(p);
                if (NetInfo *n = d->ports.at(p).net)
                    l->connectPort(p, n);
            }
        l->addOutput(id_O);
        l->params[id_INIT] = d->params.at(id_INIT);
        NetInfo *out = ctx->createNet(ctx->idf("%s$o", name.c_str(ctx)));
        l->connectPort(id_O, out);
        *lut = l;
        return out;
    }

    // The LUT of a stage, as Silinx's packer (fpga/pack-slices.js lutFor): the S / LI net's driver when a LUT not in a
    // cluster yet, feeding only this stage or with X / Y free for its other loads (the sum not used); else a copy of
    // that LUT; else a pass-through LUT. (A copy, or the LUT itself, costs no level of logic more.) `taken`: the LUTs of
    // the chain's stages so far, not in its cluster yet: a LUT driving two stages' S is one stage's, the other's a copy
    // (taken twice, the placer bound it on two BELs: pmnmalo/Silinx-ISE#2818).
    CellInfo *stage_lut(CellInfo *mux, CellInfo *xr, const std::string &name, const pool<IdString> &taken)
    {
        NetInfo *s = mux ? mux->getPort(id_S) : xr->getPort(id_LI);
        CellInfo *d = s ? s->driver.cell : nullptr;
        bool is_lut = d && d->type == id_LUT4;
        bool others = false;
        if (s)
            for (auto &usr : s->users)
                if (usr.cell != mux && usr.cell != xr)
                    others = true;
        NetInfo *sum = xr ? xr->getPort(id_O) : nullptr;
        bool out_free = !sum || sum->users.empty();
        if (is_lut && d->cluster == ClusterId() && !taken.count(d->name) && (!others || out_free))
            return d;
        CellInfo *lut;
        bool constant = d && d->type.in(id_GND, id_VCC);
        NetInfo *o = is_lut ? copy_lut(d, ctx->id(name + "$copy"), &lut) : pass_lut(constant ? nullptr : s, ctx->id(name + "$s"), &lut);
        if (constant)   // (a LUT giving the constant, as Silinx's passLut)
            lut->params[id_INIT] = Property(d->type == id_VCC ? 0xFFFF : 0, 16);
        if (mux) {
            mux->disconnectPort(id_S);
            mux->connectPort(id_S, o);
        }
        if (xr) {
            xr->disconnectPort(id_LI);
            xr->connectPort(id_LI, o);
        }
        return lut;
    }

    // A stage bringing a chain's carry in (to `first` and its XORCY `xr`): a MUXCY whose S is a LUT giving 0, so that
    // it passes its DI, the carry in (a constant: its CY0; a net: on DI, through the LUT's pin 1). Returns the MUXCY.
    CellInfo *carry_in_stage(CellInfo *first, CellInfo *xr)
    {
        NetInfo *ci = first->getPort(id_CI);
        std::string name = first->name.str(ctx) + "$cin";
        CellInfo *m = ctx->createCell(ctx->id(name), id_MUXCY);
        m->addInput(id_CI);
        m->addInput(id_DI);
        m->addInput(id_S);
        m->addOutput(id_O);
        CellInfo *zero;
        NetInfo *s = pass_lut(nullptr, ctx->id(name + "$zero"), &zero);
        zero->params[id_INIT] = Property(0, 16);
        m->connectPort(id_S, s);
        IdString k = ci && ci->driver.cell && ci->driver.cell->type.in(id_GND, id_VCC) ? ci->driver.cell->type : IdString();
        if (k != IdString())
            m->params[id_CY0] = std::string(k == id_VCC ? "1" : "0");
        else if (ci) {
            m->connectPort(id_DI, ci);
            zero->connectPort(id_I0, ci);   // (DI through pin 1: the LUT reads it, its function still 0)
        }
        NetInfo *out = ctx->createNet(ctx->id(name + "$o"));
        m->connectPort(id_O, out);
        for (CellInfo *c : {first, xr})
            if (c) {
                c->disconnectPort(id_CI);
                c->connectPort(id_CI, out);
            }
        return m;
    }

    void pack_carry()
    {
        std::vector<CellInfo *> muxes, xors;
        for (auto &cell : ctx->cells) {
            if (cell.second->type == id_MUXCY)
                muxes.push_back(cell.second.get());
            if (cell.second->type == id_XORCY)
                xors.push_back(cell.second.get());
        }
        if (muxes.empty() && xors.empty())
            return;
        // A stage whose select is the constant 0 passes its DI (O = DI) and its sum is its carry in (O = CI ^ 0): both
        // left out, their loads read the DI and the carry in, when nets (Yosys leaves such stages, an adder of a constant
        // whose bits ABC took away: ITC'99 b07's register shifted through one, Silinx #2819). The sums first: a sum's
        // carry in may be such a stage's.
        auto is_gnd = [&](const NetInfo *n) { return n && n->driver.cell && n->driver.cell->type == id_GND; };
        auto is_net = [&](const NetInfo *n) { return n && n->driver.cell && !n->driver.cell->type.in(id_GND, id_VCC); };
        auto bypass = [&](CellInfo *c, NetInfo *to) {
            if (NetInfo *o = c->getPort(id_O)) {
                std::vector<PortRef> users(o->users.begin(), o->users.end());
                for (auto &usr : users) {
                    usr.cell->disconnectPort(usr.port);
                    usr.cell->connectPort(usr.port, to);
                }
            }
            for (IdString p : {id_S, id_CI, id_DI, id_LI, id_O})
                if (c->ports.count(p))
                    c->disconnectPort(p);
            ctx->cells.erase(c->name);
        };
        int bypassed = 0;
        std::vector<CellInfo *> sums, stays;
        for (CellInfo *x : xors) {
            if (is_gnd(x->getPort(id_LI)) && is_net(x->getPort(id_CI)))
                bypass(x, x->getPort(id_CI)), bypassed++;
            else
                sums.push_back(x);
        }
        xors = sums;
        for (CellInfo *m : muxes) {
            if (is_gnd(m->getPort(id_S)) && is_net(m->getPort(id_DI)))
                bypass(m, m->getPort(id_DI)), bypassed++;
            else
                stays.push_back(m);
        }
        muxes = stays;
        if (bypassed)
            log_info("Left out %d carry cell(s) of a select at 0 (wires).\n", bypassed);
        // A stage whose select is the constant 1 passes its carry in (O = CI) and no sum reads it: left out, its loads read
        // the carry in, as Silinx's packer (fpga/pack-prep.js): a stage of delay less, and a slice for every two.
        std::vector<CellInfo *> kept;
        for (CellInfo *m : muxes) {
            NetInfo *s = m->getPort(id_S), *ci = m->getPort(id_CI), *o = m->getPort(id_O);
            bool passes = s && s->driver.cell && s->driver.cell->type == id_VCC && ci && ci->driver.cell && !ci->driver.cell->type.in(id_GND, id_VCC);
            if (passes)
                for (auto &usr : ci->users)
                    if (usr.cell->type == id_XORCY && usr.port == id_CI)
                        passes = false;
            if (!passes) {
                kept.push_back(m);
                continue;
            }
            if (o) {
                std::vector<PortRef> users(o->users.begin(), o->users.end());
                for (auto &usr : users) {
                    usr.cell->disconnectPort(usr.port);
                    usr.cell->connectPort(usr.port, ci);
                }
            }
            for (IdString p : {id_S, id_CI, id_DI, id_O})
                m->disconnectPort(p);
            ctx->cells.erase(m->name);
        }
        muxes = kept;
        dict<IdString, CellInfo *> next;   // a MUXCY -> the MUXCY its O carries into
        pool<IdString> continued;
        for (CellInfo *m : muxes) {
            NetInfo *ci = m->getPort(id_CI);
            if (ci && ci->driver.cell && ci->driver.cell->type == id_MUXCY && !next.count(ci->driver.cell->name)) {
                next[ci->driver.cell->name] = m;
                continued.insert(m->name);
            }
        }
        pool<IdString> used_xor;
        // the XORCY on a stage's carry in (and its S, when given); a constant carry in (each '0' / '1' of the netlist a
        // net of its own): an XORCY on the same constant, with that S
        auto constant_of = [&](NetInfo *n) -> IdString {
            return n && n->driver.cell && n->driver.cell->type.in(id_GND, id_VCC) ? n->driver.cell->type : IdString();
        };
        auto take_xor = [&](NetInfo *ci, NetInfo *li) -> CellInfo * {
            if (!ci)
                return nullptr;
            // (a constant S and LI: each '0' / '1' a net of its own, the same select)
            auto same_li = [&](NetInfo *n) { return n == li || (constant_of(li) != IdString() && constant_of(n) == constant_of(li)); };
            auto ok = [&](CellInfo *x) { return !used_xor.count(x->name) && (!li || same_li(x->getPort(id_LI))); };
            for (auto &usr : ci->users)
                if (usr.cell->type == id_XORCY && usr.port == id_CI && ok(usr.cell)) {
                    used_xor.insert(usr.cell->name);
                    return usr.cell;
                }
            IdString k = constant_of(ci);
            if (k == IdString() || !li)
                return nullptr;
            std::vector<CellInfo *> candidates;
            for (auto &usr : li->users)
                if (usr.cell->type == id_XORCY && usr.port == id_LI)
                    candidates.push_back(usr.cell);
            if (constant_of(li) != IdString())   // (constants on both: any XORCY of the same two gives the same sum)
                candidates.insert(candidates.end(), xors.begin(), xors.end());
            for (CellInfo *x : candidates)
                if (ok(x) && constant_of(x->getPort(id_CI)) == k) {
                    used_xor.insert(x->name);
                    // (one net on the slice's carry in: the MUXCY's)
                    x->disconnectPort(id_CI);
                    x->connectPort(id_CI, ci);
                    return x;
                }
            return nullptr;
        };
        std::vector<std::vector<std::pair<CellInfo *, CellInfo *>>> all;   // stages: (MUXCY, XORCY)
        for (CellInfo *m : muxes) {
            if (continued.count(m->name))
                continue;
            std::vector<std::pair<CellInfo *, CellInfo *>> stages;
            for (CellInfo *c = m; c; c = next.count(c->name) ? next.at(c->name) : nullptr)
                stages.emplace_back(c, take_xor(c->getPort(id_CI), c->getPort(id_S)));
            // The first stage's DI on BX (its LUT reads four other nets, so not pin 1), where the carry in comes too: a
            // stage before it brings the carry in (its LUT gives 0, so its MUXCY passes its DI: the carry in's constant,
            // or its net on pin 1), as Silinx's packer does
            if (NetInfo *di = m->getPort(id_DI)) {
                NetInfo *s = m->getPort(id_S);
                CellInfo *d = s ? s->driver.cell : nullptr;
                int inputs = 0;
                bool reads_di = false;
                if (d && d->type == id_LUT4)
                    for (int k = 0; k < 4; k++)
                        if (NetInfo *in = d->getPort(ctx->idf("I%d", k)))
                            inputs++, reads_di |= in == di;
                if (inputs == 4 && !reads_di)
                    stages.insert(stages.begin(), {carry_in_stage(m, stages.front().second), nullptr});
            }
            CellInfo *last = stages.back().first;
            NetInfo *lo = last->getPort(id_O);
            // (the carry out read by logic leaves by the slice's XB / YB, as ISE's map and Silinx's packer)
            if (CellInfo *x = take_xor(lo, nullptr))
                stages.emplace_back(nullptr, x);
            // a stage's carry out read by logic mid-chain leaves the same way (F's carry by XB, G's COUT by YB, beside the
            // next stage's carry in), as ISE's map does: the router finds those PIPs (Silinx #3076)
            all.push_back(stages);
        }
        for (CellInfo *x : xors)
            if (!used_xor.count(x->name)) {
                used_xor.insert(x->name);
                all.push_back({{nullptr, x}});
            }
        int stages_n = 0;
        for (auto &stages : all) {
            std::vector<ChainCell> cells;
            pool<IdString> taken;   // the chain's stage LUTs so far
            for (int k = 0; k < int(stages.size()); k++) {
                auto [mux, xr] = stages[k];
                int slice = k / 2, side = k % 2;
                CellInfo *lut = stage_lut(mux, xr, (mux ? mux : xr)->name.str(ctx), taken);
                taken.insert(lut->name);
                cells.push_back({lut, slice, Z_FLUT + side});
                // the carry's delays are its side's (the chip database's MUXCYF / MUXCYG, XORCYF / XORCYG)
                auto by_side = [&](CellInfo *c) {
                    if (ctx->speed_grade)
                        c->timing_index = ctx->get_cell_timing_idx(ctx->idf("%s%s", c->type.c_str(ctx), side ? "G" : "F"));
                };
                if (mux) {
                    cells.push_back({mux, slice, Z_CYMUXF + side});
                    by_side(mux);
                }
                if (xr) {
                    cells.push_back({xr, slice, Z_XORF + side});
                    by_side(xr);
                    // the sum's flip-flop, beside it (when its control set suits the slice's other one)
                    NetInfo *sum = xr->getPort(id_O);
                    if (sum)
                        for (auto &usr : sum->users)
                            if (usr.cell->type == id_FF && usr.port == id_D && usr.cell->cluster == ClusterId()) {
                                const CellInfo *other = nullptr;
                                for (auto &c : cells)
                                    if (c.slice == slice && c.z == Z_FFX + (1 - side))
                                        other = c.cell;
                                if (!same_control(usr.cell, other))
                                    continue;
                                cells.push_back({usr.cell, slice, Z_FFX + side});
                                break;
                            }
                }
                stages_n++;
            }
            CellInfo *root = cells.front().cell;   // the first stage's LUT, on F
            root->cluster = root->name;
            root->constr_abs_z = false;
            for (size_t i = 1; i < cells.size(); i++) {
                CellInfo *c = cells[i].cell;
                root->constr_children.push_back(c);
                c->cluster = root->name;
                // (an estimate for the placer's spreading: the slices two to a CLB up the column; getClusterPlacement
                // gives the real places)
                c->constr_x = 0;
                c->constr_y = -(cells[i].slice / 2);
                c->constr_z = (cells[i].slice % 2) * Z_STRIDE + cells[i].z - Z_FLUT;
                c->constr_abs_z = false;
            }
            chains[root->name] = cells;
        }
        log_info("Packed %d carry chain(s) of %d stage(s).\n", int(all.size()), stages_n);
    }

    // The CYMUXF of the slice a slice's CYMUXG carries into: COUT -> CIN (a PIP), CIN -> the CYINIT (a PIP of the slice).
    BelId next_carry(BelId cymuxg) const
    {
        auto it = next_carry_cache.find(cymuxg);
        if (it != next_carry_cache.end())
            return it->second;
        BelId found;
        WireId cout = ctx->getBelPinWire(cymuxg, id_O);
        for (PipId p1 : ctx->getPipsDownhill(cout)) {
            for (PipId p2 : ctx->getPipsDownhill(ctx->getPipDstWire(p1)))
                for (auto bp : ctx->getWireBelPins(ctx->getPipDstWire(p2)))
                    if (ctx->getBelType(bp.bel) == id_MUXCY && bp.pin == id_CI && ctx->getBelLocation(bp.bel).z % Z_STRIDE == Z_CYMUXF)
                        found = bp.bel;
            if (found != BelId())
                break;
        }
        next_carry_cache[cymuxg] = found;
        return found;
    }

    bool getClusterPlacement(ClusterId cluster, BelId root_bel, std::vector<std::pair<CellInfo *, BelId>> &placement) const override
    {
        auto mc = mult_chains.find(cluster);
        if (mc != mult_chains.end())
            return mult_chain_placement(mc->second, root_bel, placement);
        auto it = chains.find(cluster);
        if (it == chains.end())
            return HimbaechelAPI::getClusterPlacement(cluster, root_bel, placement);
        Loc root = ctx->getBelLocation(root_bel);
        if (root.z % Z_STRIDE != Z_FLUT || ctx->getBelType(root_bel) != id_LUT4)
            return false;
        int n = 0;
        for (auto &c : it->second)
            n = std::max(n, c.slice + 1);
        std::vector<Loc> slices{Loc(root.x, root.y, root.z - Z_FLUT)};
        while (int(slices.size()) < n) {
            Loc l = slices.back();
            BelId g = ctx->getBelByLocation(Loc(l.x, l.y, l.z + Z_CYMUXG));
            BelId f = g == BelId() ? BelId() : next_carry(g);
            if (f == BelId())
                return false;
            Loc lf = ctx->getBelLocation(f);
            slices.push_back(Loc(lf.x, lf.y, lf.z - Z_CYMUXF));
        }
        placement.clear();
        for (auto &c : it->second) {
            Loc l = slices[c.slice];
            BelId b = ctx->getBelByLocation(Loc(l.x, l.y, l.z + c.z));
            if (b == BelId() || !ctx->isValidBelForCellType(c.cell->type, b))
                return false;
            placement.emplace_back(c.cell, b);
        }
        return true;
    }

    // ------------------------------------------------------------------ multiplier chains
    // As Silinx's packer (fpga/pack-dcm-mult.js multCascade, #2) and placer (fpga/place-hard.js): a MULT18X18SIO with
    // B_INPUT = CASCADE takes BCIN<k> from BCOUT<k> of one multiplier, which feeds nothing else; a chain, from its lowest
    // multiplier up, is a cluster on consecutive sites of a block RAM column (each BCOUT -> BCIN a PIP, mult_above), with
    // the VCC sites of each one's pins (hard_const: at their offset from it, z absolute).
    struct MultChainCell
    {
        CellInfo *cell;
        int member;   // the multiplier it is, or whose VCC site, in the chain
        Loc off;      // a VCC site's from its multiplier
        bool vcc;
    };
    dict<IdString, std::vector<MultChainCell>> mult_chains;   // by the cluster's root, the lowest
    mutable dict<BelId, BelId> mult_above_cache;

    void pack_mult_chains()
    {
        const IdString mult = ctx->id("MULT18X18SIO");
        dict<IdString, CellInfo *> below, above;
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            if (ci->type != mult)
                continue;
            for (auto &port : ci->ports) {
                std::string pn = port.first.str(ctx);
                NetInfo *n = port.second.net;
                if (!n || pn.rfind("BCOUT", 0) != 0)
                    continue;
                std::string k = pn.substr(5);
                for (auto &usr : n->users)
                    if (usr.cell->type != mult || usr.port != ctx->id("BCIN" + k) ||
                        usr.cell->params.at(ctx->id("B_INPUT")).as_string() != "CASCADE")
                        log_error("%s: the cascade output BCOUT<%s> into anything but BCIN<%s> of a multiplier with B_INPUT = "
                                  "CASCADE is not supported\n", ctx->nameOf(ci), k.c_str(), k.c_str());
            }
            if (ci->params.at(ctx->id("B_INPUT")).as_string() != "CASCADE")
                continue;
            CellInfo *from = nullptr;
            for (int k = 0; k < 18; k++) {
                NetInfo *n = ci->getPort(ctx->idf("BCIN%d", k));
                CellInfo *d = n ? n->driver.cell : nullptr;
                if (!d || d->type != mult || n->driver.port != ctx->idf("BCOUT%d", k))
                    log_error("%s: B_INPUT = CASCADE: BCIN<%d> is not the BCOUT<%d> of a multiplier\n", ctx->nameOf(ci), k, k);
                if (from && d != from)
                    log_error("%s: B_INPUT = CASCADE: BCIN from more than one multiplier\n", ctx->nameOf(ci));
                from = d;
            }
            if (above.count(from->name))
                log_error("%s: the cascade output BCOUT into more than one multiplier is not possible\n", ctx->nameOf(from));
            below[ci->name] = from;
            above[from->name] = ci;
        }
        // (the placer's estimate of a site's place above another: from the first multiplier's site with one above)
        Loc step(0, 0, 0);
        for (BelId b : ctx->getBels())
            if (ctx->getBelType(b) == mult && mult_above(b) != BelId()) {
                Loc a = ctx->getBelLocation(b), u = ctx->getBelLocation(mult_above(b));
                step = Loc(u.x - a.x, u.y - a.y, 0);
                break;
            }
        int n_mults = 0;
        for (auto &a : above) {
            CellInfo *root = ctx->cells.at(a.first).get();
            if (below.count(root->name))
                continue;   // (not the lowest)
            std::vector<CellInfo *> chain{root};
            while (above.count(chain.back()->name))
                chain.push_back(above.at(chain.back()->name));
            for (CellInfo *c : chain)
                if (c->attrs.count(id_BEL))
                    log_error("%s: a LOC on a multiplier of a cascade (BCIN) is not supported yet\n", ctx->nameOf(c));
            std::vector<MultChainCell> cells;
            for (size_t i = 0; i < chain.size(); i++) {
                CellInfo *c = chain[i];
                cells.push_back({c, int(i), Loc(), false});
                for (CellInfo *v : c->constr_children)
                    cells.push_back({v, int(i), Loc(v->constr_x, v->constr_y, v->constr_z), true});
                c->constr_children.clear();
            }
            root->cluster = root->name;
            root->constr_abs_z = false;
            for (auto &m : cells) {
                if (m.cell == root)
                    continue;
                root->constr_children.push_back(m.cell);
                m.cell->cluster = root->name;
                m.cell->constr_x = step.x * m.member + m.off.x;
                m.cell->constr_y = step.y * m.member + m.off.y;
                m.cell->constr_z = m.off.z;
                m.cell->constr_abs_z = m.vcc;
            }
            mult_chains[root->name] = cells;
            n_mults += int(chain.size());
        }
        if (!mult_chains.empty())
            log_info("Packed %d multiplier chain(s) of %d multiplier(s).\n", int(mult_chains.size()), n_mults);
    }

    // The multiplier a multiplier's BCOUT cascades into: BCOUT0 -> (a PIP) -> BCIN0 of the one above in its column.
    BelId mult_above(BelId m) const
    {
        auto it = mult_above_cache.find(m);
        if (it != mult_above_cache.end())
            return it->second;
        BelId found;
        WireId out = ctx->getBelPinWire(m, ctx->id("BCOUT0"));
        if (out != WireId())
            for (PipId p : ctx->getPipsDownhill(out))
                for (auto bp : ctx->getWireBelPins(ctx->getPipDstWire(p)))
                    if (ctx->getBelType(bp.bel) == ctx->getBelType(m) && bp.pin == ctx->id("BCIN0"))
                        found = bp.bel;
        mult_above_cache[m] = found;
        return found;
    }

    bool mult_chain_placement(const std::vector<MultChainCell> &cells, BelId root_bel, std::vector<std::pair<CellInfo *, BelId>> &placement) const
    {
        std::vector<BelId> sites{root_bel};
        placement.clear();
        for (auto &m : cells) {
            while (int(sites.size()) <= m.member)
                sites.push_back(sites.back() == BelId() ? BelId() : mult_above(sites.back()));
            BelId b = sites[m.member];
            if (b != BelId() && m.vcc) {
                Loc l = ctx->getBelLocation(b);
                b = ctx->getBelByLocation(Loc(l.x + m.off.x, l.y + m.off.y, m.off.z));
            }
            if (b == BelId() || !ctx->isValidBelForCellType(m.cell->type, b))
                return false;
            placement.emplace_back(m.cell, b);
        }
        return true;
    }

    // ------------------------------------------------------------------ slices
    // As Silinx's packer (fpga/pack.js connectionCriticality, fpga/pack-luts.js). The criticality (0..1) of every
    // connection, from the cells only, before placement: the Spartan-3E -4's logic delays and a fixed delay for every
    // connection between cells, but those inside a slice. crit = 1 - slack / (the critical path's delay). Paths from
    // flip-flop to flip-flop; a design without them: from its inputs to its outputs.
    static constexpr double CRIT_NET = 0.45, CRIT_PAIR = 0.8, CRIT_BONUS = 8, CRIT_SLICES = 0.02, NO_PATH = -1e18;
    typedef dict<std::pair<IdString, IdString>, double> Criticality;

    static bool has_prefix(const std::string &s, const char *p) { return s.rfind(p, 0) == 0; }

    Criticality connection_criticality() const
    {
        const IdString ramb = ctx->id("RAMB16"), mult = ctx->id("MULT18X18SIO");
        auto registered = [&](const CellInfo *c) {
            auto it = c->params.find(ctx->id("PREG"));
            return c->type == mult && it != c->params.end() && it->second.as_int64() != 0;
        };
        auto is_data = [&](IdString p) {   // a multiplier's operand
            std::string s = p.str(ctx);
            return s.size() >= 2 && (s[0] == 'A' || s[0] == 'B') && isdigit(s[1]);
        };
        // (a connection always inside a slice: no routing delay)
        auto inside = [&](const CellInfo *c, IdString p, const CellInfo *d) {
            IdString t = c->type, dt = d->type;
            if (t == id_MUXF5)
                return p.in(id_I0, id_I1) && dt == id_LUT4;
            if (t.in(id_MUXF6, id_MUXF7, id_MUXF8))
                return p.in(id_I0, id_I1) && dt.in(id_MUXF5, id_MUXF6, id_MUXF7);
            if (t == id_MUXCY)
                return (p == id_CI && dt == id_MUXCY) || (p == id_S && dt == id_LUT4);
            if (t == id_XORCY)
                return (p == id_CI && dt == id_MUXCY) || (p == id_LI && dt == id_LUT4);
            return t == id_FF && p == id_D && dt.in(id_LUT4, id_MUXF5, id_MUXF6, id_XORCY);
        };
        auto net_delay = [&](const CellInfo *c, IdString p, const NetInfo *n) {
            return n->driver.cell && inside(c, p, n->driver.cell) ? 0.0 : CRIT_NET;
        };
        // the delay through a combinational cell from an input (NO_PATH: none)
        auto through = [&](const CellInfo *c, IdString p) {
            IdString t = c->type;
            if (t == id_LUT4)
                return 0.70;
            if (t == id_MUXF5)
                return p == id_S ? 0.74 : 0.32;
            if (t.in(id_MUXF6, id_MUXF7, id_MUXF8))
                return p == id_S ? 0.85 : 0.45;
            if (t == id_MUXCY)
                return p == id_CI ? 0.12 : p == id_S ? 0.25 : 0.95;
            if (t == id_XORCY)
                return p == id_CI ? 0.46 : 0.15;
            if (t == mult && !registered(c) && is_data(p))
                return 4.9;
            return NO_PATH;
        };
        bool with_io = false;
        // the setup of an end pin (NO_PATH: not an end)
        auto setup = [&](const CellInfo *c, IdString p) {
            IdString t = c->type;
            if (t == id_FF)
                return p == id_D ? 0.13 : p == id_CE ? 0.55 : p == id_SR ? 0.91 : NO_PATH;
            if (t == ramb)
                return has_prefix(p.str(ctx), "CLK") || has_prefix(p.str(ctx), "SSR") ? NO_PATH : 0.4;
            if (t == mult && registered(c))
                return is_data(p) ? 5.2 : NO_PATH;
            if (t == id_IOB)
                return with_io ? 0.0 : NO_PATH;
            return NO_PATH;
        };
        auto is_start = [&](const CellInfo *c) {
            return !c->type.in(id_LUT4, id_MUXF5, id_MUXF6, id_MUXF7, id_MUXF8, id_MUXCY, id_XORCY) &&
                   !(c->type == mult && !registered(c));
        };
        auto start = [&](const CellInfo *c) {
            IdString t = c->type;
            if (t == id_FF)
                return 0.59;
            if (t == ramb)
                return 2.39;
            if (t == mult)
                return 1.0;
            if (t == id_IOB)
                return with_io ? 0.0 : NO_PATH;
            return NO_PATH;
        };
        // arrival on a net (its driver's output); a loop counts as no path
        std::unordered_map<const NetInfo *, double> arr;
        pool<IdString> busy;
        std::function<double(const NetInfo *)> arr_net = [&](const NetInfo *n) -> double {
            auto it = arr.find(n);
            if (it != arr.end())
                return it->second;
            const CellInfo *c = n->driver.cell;
            if (!c)
                return NO_PATH;
            double t = NO_PATH;
            if (is_start(c))
                t = start(c);
            else {
                if (busy.count(n->name))
                    return NO_PATH;
                busy.insert(n->name);
                for (auto &port : c->ports) {
                    if (port.second.type != PORT_IN || !port.second.net)
                        continue;
                    double d = through(c, port.first), a = arr_net(port.second.net);
                    if (d != NO_PATH && a != NO_PATH)
                        t = std::max(t, a + net_delay(c, port.first, port.second.net) + d);
                }
                busy.erase(n->name);
            }
            arr[n] = t;
            return t;
        };
        auto worst = [&] {
            arr.clear();
            double w = 0;
            for (auto &cell : ctx->cells)
                for (auto &port : cell.second->ports) {
                    if (port.second.type != PORT_IN || !port.second.net)
                        continue;
                    double s = setup(cell.second.get(), port.first), a = arr_net(port.second.net);
                    if (s != NO_PATH && a != NO_PATH)
                        w = std::max(w, a + net_delay(cell.second.get(), port.first, port.second.net) + s);
                }
            return w;
        };
        double dmax = worst();
        if (dmax <= 0) {
            with_io = true;
            dmax = worst();
        }
        Criticality crit;
        if (dmax <= 0)
            return crit;
        // required time on a net: the earliest of its loads' (an end: dmax - setup; a combinational cell: its output's
        // less the delay through it). INF: no path.
        const double INF = 1e18;
        std::unordered_map<const NetInfo *, double> req;
        std::function<double(const CellInfo *, IdString)> req_pin;
        std::function<double(const NetInfo *)> req_net = [&](const NetInfo *n) -> double {
            auto it = req.find(n);
            if (it != req.end())
                return it->second;
            req[n] = INF;   // (loops)
            double r = INF;
            for (auto &usr : n->users) {
                double q = req_pin(usr.cell, usr.port);
                if (q < INF)
                    r = std::min(r, q - net_delay(usr.cell, usr.port, n));
            }
            req[n] = r;
            return r;
        };
        req_pin = [&](const CellInfo *c, IdString p) -> double {
            double s = setup(c, p);
            if (s != NO_PATH)
                return dmax - s;
            double d = through(c, p);
            if (d == NO_PATH || is_start(c))
                return INF;
            double r = INF;
            for (auto &port : c->ports)
                if (port.second.type == PORT_OUT && port.second.net)
                    r = std::min(r, req_net(port.second.net));
            return r < INF ? r - d : INF;
        };
        for (auto &cell : ctx->cells)
            for (auto &port : cell.second->ports) {
                if (port.second.type != PORT_IN || !port.second.net)
                    continue;
                double a = arr_net(port.second.net), r = req_pin(cell.second.get(), port.first);
                if (a == NO_PATH || r >= INF)
                    continue;
                double slack = r - net_delay(cell.second.get(), port.first, port.second.net) - a;
                crit[std::make_pair(cell.first, port.first)] = std::max(0.0, std::min(1.0, 1 - slack / dmax));
            }
        return crit;
    }

    // A unit: a LUT and the flip-flop it feeds, or a LUT or a flip-flop alone (its D through BX / BY).
    struct Unit
    {
        CellInfo *lut = nullptr, *ff = nullptr;
        std::vector<NetInfo *> nets;
        std::vector<std::pair<int, double>> links;   // the critical connections with other units
        double crit = 0;                             // the unit's most critical connection
    };

    // A slice: its F side (F, FFX) and G side (G, FFY), whose flip-flops share CLK, CE, SR and the set / reset mode.
    struct Slice
    {
        CellInfo *lut[2] = {nullptr, nullptr}, *ff[2] = {nullptr, nullptr};
        bool full() const { return lut[0] && lut[1] && ff[0] && ff[1]; }
    };

    static bool same_control(const CellInfo *a, const CellInfo *b)
    {
        if (!a || !b)
            return true;
        for (IdString p : {id_CLK, id_CE, id_SR})
            if (a->getPort(p) != b->getPort(p))
                return false;
        return same_mode(a, b);
    }

    // the slice's set / reset synchronous or not (SYNC_ATTR), its CLKINV, and flip-flops or latches (#LATCH): one for
    // its two. Whether the set / reset sets or resets is each flip-flop's own (FFX_SR_ATTR, FFY_SR_ATTR): a flip-flop
    // set and one reset by the same net share a slice, as Silinx's packer (fpga/pack-slices.js ctrlKey) and ISE's map
    // put them.
    static bool async_sr(const CellInfo *c) { return c->params.at(id_SRMODE).as_string().find("ASYNC") != std::string::npos; }
    static bool same_mode(const CellInfo *a, const CellInfo *b)
    {
        return async_sr(a) == async_sr(b) && flag(a, id_CLKINV) == flag(b, id_CLKINV) && flag(a, id_LATCH) == flag(b, id_LATCH) &&
               flag(a, id_CEINV) == flag(b, id_CEINV) && flag(a, id_SRINV) == flag(b, id_SRINV);
    }

    // Can a unit go into a slice? Its LUT's and flip-flop's side(s); a LUT with its flip-flop on one side, a LUT or a
    // flip-flop alone on any side free of its kind.
    static bool fits(const Slice &s, const Unit &u, int &lut_side, int &ff_side)
    {
        lut_side = ff_side = -1;
        if (u.ff && !same_control(s.ff[0] ? s.ff[0] : s.ff[1], u.ff))
            return false;
        for (int side = 0; side < 2; side++) {
            if (u.lut && u.ff) {
                if (!s.lut[side] && !s.ff[side]) {
                    lut_side = ff_side = side;
                    return true;
                }
            } else if (u.lut ? !s.lut[side] : !s.ff[side]) {
                (u.lut ? lut_side : ff_side) = side;
                return true;
            }
        }
        return false;
    }

    // Slices filled greedily: a seed unit, the units on critical paths first, then the compatible units sharing the most
    // nets with the slice, the units of a critical connection with it first of all; when nothing is related, the next
    // unit that fits. A LUT on a critical path goes only with its critical connections (with unrelated logic, placement
    // would pull it away from its path).
    std::vector<Slice> fill_slices(std::vector<Unit> &units, const dict<IdString, int> &unit_of, const Criticality &crit,
                                   bool timing)
    {
        for (auto &u : units) {
            u.links.clear();
            u.crit = 0;
        }
        if (timing)
            for (auto &c : crit) {
                if (c.second < CRIT_PAIR)
                    continue;
                CellInfo *cell = ctx->cells.at(c.first.first).get();
                auto load = unit_of.find(cell->name);
                NetInfo *net = cell->getPort(c.first.second);
                CellInfo *d = net ? net->driver.cell : nullptr;
                auto src = d ? unit_of.find(d->name) : unit_of.end();
                if (load != unit_of.end())
                    units[load->second].crit = std::max(units[load->second].crit, c.second);
                if (src != unit_of.end())
                    units[src->second].crit = std::max(units[src->second].crit, c.second);
                if (load != unit_of.end() && src != unit_of.end() && load->second != src->second) {
                    units[load->second].links.emplace_back(src->second, c.second);
                    units[src->second].links.emplace_back(load->second, c.second);
                }
            }
        dict<IdString, std::vector<int>> net_units;
        for (int k = 0; k < int(units.size()); k++)
            for (NetInfo *n : units[k].nets)
                net_units[n->name].push_back(k);
        std::vector<int> order(units.size());
        for (int k = 0; k < int(units.size()); k++)
            order[k] = k;
        auto critical = [&](const Unit &u) { return u.crit >= CRIT_PAIR; };
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
            const Unit &x = units[a], &y = units[b];
            if (critical(x) != critical(y))
                return critical(x);
            if (critical(x) && x.crit != y.crit)
                return x.crit > y.crit;
            return (x.ff != nullptr) > (y.ff != nullptr);
        });
        std::vector<bool> done(units.size(), false);
        std::vector<Slice> slices;
        auto put = [&](Slice &s, int k) {
            int ls, fs;
            NPNR_ASSERT(fits(s, units[k], ls, fs));
            if (ls >= 0)
                s.lut[ls] = units[k].lut;
            if (fs >= 0)
                s.ff[fs] = units[k].ff;
            done[k] = true;
        };
        size_t first = 0;
        for (int seed : order) {
            if (done[seed])
                continue;
            slices.emplace_back();
            Slice &s = slices.back();
            put(s, seed);
            std::vector<int> in_slice{seed};
            while (!s.full()) {
                std::map<int, double> score, link;
                pool<IdString> slice_nets;
                for (int u : in_slice)
                    for (NetInfo *n : units[u].nets)
                        slice_nets.insert(n->name);
                for (IdString n : slice_nets)
                    for (int k : net_units[n])
                        if (!done[k])
                            score[k] += 1;
                for (int u : in_slice)
                    for (auto &l : units[u].links)
                        if (!done[l.first])
                            link[l.first] = std::max(link[l.first], l.second);
                for (auto &l : link)
                    score[l.first] += CRIT_BONUS * l.second;
                int best = -1, ls, fs;
                double best_score = 0;
                for (auto &c : score) {   // (by index: the lowest of equal scores)
                    if (c.second <= best_score)
                        continue;
                    const Unit &u = units[c.first];
                    if (u.lut && critical(u) && !link.count(c.first))
                        continue;
                    if (fits(s, u, ls, fs))
                        best = c.first, best_score = c.second;
                }
                if (best < 0) {
                    while (first < order.size() && done[order[first]])
                        first++;
                    for (size_t i = first; i < order.size() && best < 0; i++) {
                        const Unit &u = units[order[i]];
                        if (!done[order[i]] && (!u.lut || !critical(u)) && fits(s, u, ls, fs))
                            best = order[i];
                    }
                    if (best < 0)
                        break;
                }
                put(s, best);
                in_slice.push_back(best);
            }
        }
        return slices;
    }

    // ------------------------------------------------------------------ flip-flops alone in carry slices
    // As Silinx's packer (fpga/pack-luts.js): a flip-flop alone (its D through BX / BY) first tries the free flip-flop
    // places of the chains' slices: one holding logic of its nets, else any. They join the chain's cluster. BX / BY must
    // be free or carry the same net: a slice's first stage has its carry in on BX, and a stage whose LUT cannot bring
    // its DI on pin 1 (four other nets) has it on BX / BY. The slice's control set must suit.
    struct ChainSlice
    {
        IdString root;
        int slice;
        CellInfo *ff[2] = {nullptr, nullptr};
        NetInfo *b[2] = {nullptr, nullptr};
        bool taken = false;   // BX taken by a constant (no net yet)
        bool mux = false;     // a wide multiplexer's slice: its FFX at (0, dy, dz) from the root
        int dy = 0, dz = 0;
    };
    std::vector<CellInfo *> ffs_in_chains;
    pool<IdString> in_chains;   // (their names)

    std::vector<ChainSlice> chain_slices(dict<IdString, std::vector<int>> &of_cell)
    {
        std::vector<ChainSlice> out;
        for (auto &chain : chains) {
            int first = out.size(), n = 0;
            for (auto &c : chain.second)
                n = std::max(n, c.slice + 1);
            for (int k = 0; k < n; k++) {
                ChainSlice s;
                s.root = chain.first;
                s.slice = k;
                out.push_back(s);
            }
            for (auto &c : chain.second) {
                ChainSlice &s = out[first + c.slice];
                of_cell[c.cell->name].push_back(first + c.slice);
                if (c.z == Z_FFX || c.z == Z_FFY)
                    s.ff[c.z - Z_FFX] = c.cell;
                if (c.slice == 0 && (c.z == Z_CYMUXF || c.z == Z_XORF)) {
                    if (NetInfo *ci = c.cell->getPort(id_CI))
                        s.b[0] = ci;
                    else if (vcc_carry_in.count(chain.first) || gnd_carry_in.count(chain.first))
                        s.taken = true;   // (BX: the 1 of the VCC site, the 0 of a GND source)
                }
                if (c.z == Z_CYMUXF || c.z == Z_CYMUXG) {
                    NetInfo *di = c.cell->getPort(id_DI);
                    int side = c.z - Z_CYMUXF, inputs = 0;
                    bool reads = false;
                    for (auto &l : chain.second)
                        if (l.slice == c.slice && l.z == Z_FLUT + side)
                            for (int k = 0; k < 4; k++)
                                if (NetInfo *in = l.cell->getPort(ctx->idf("I%d", k)))
                                    inputs++, reads |= in == di;
                    if (di && inputs == 4 && !reads)
                        s.b[side] = di;
                }
            }
        }
        // the wide multiplexers' slices too, as Silinx's packer's (its macro slices: carry chains and multiplexers)
        for (auto &m : mux_slices) {
            ChainSlice s;
            s.root = m.root;
            s.mux = true;
            s.dy = m.dy;
            s.dz = m.dz;
            for (int k = 0; k < 2; k++)
                s.ff[k] = m.ff[k], s.b[k] = m.b[k];
            for (CellInfo *c : m.cells)
                of_cell[c->name].push_back(out.size());
            out.push_back(s);
        }
        return out;
    }

    // Takes those units that find a place out of `units`.
    int ffs_into_chains(std::vector<Unit> &units, dict<IdString, int> &unit_of)
    {
        dict<IdString, std::vector<int>> of_cell;
        std::vector<ChainSlice> slices = chain_slices(of_cell);
        if (slices.empty())
            return 0;
        auto free_side = [&](const ChainSlice &s, const CellInfo *ff) {
            if (!same_control(s.ff[0] ? s.ff[0] : s.ff[1], ff) || !ff->getPort(id_D))
                return -1;
            for (int side = 0; side < 2; side++)
                if (!s.ff[side] && !(side == 0 && s.taken) && (!s.b[side] || s.b[side] == ff->getPort(id_D)))
                    return side;
            return -1;
        };
        std::vector<Unit> left;
        dict<IdString, int> left_of;
        int placed = 0;
        for (Unit &u : units) {
            int best = -1;
            if (u.ff && !u.lut) {
                std::map<int, int> score;   // (by index: the lowest of equal scores)
                for (IdString p : {id_D, id_Q, id_CE, id_SR}) {
                    NetInfo *n = u.ff->getPort(p);
                    if (!n || n->users.entries() >= 64)
                        continue;
                    auto count = [&](const CellInfo *c) {
                        if (c && of_cell.count(c->name))
                            for (int k : of_cell.at(c->name))
                                score[k]++;
                    };
                    count(n->driver.cell);
                    for (auto &usr : n->users)
                        count(usr.cell);
                }
                int top = 0;
                for (auto &c : score)
                    if (c.second > top && free_side(slices[c.first], u.ff) >= 0)
                        best = c.first, top = c.second;
                for (int k = 0; best < 0 && k < int(slices.size()); k++)
                    if (free_side(slices[k], u.ff) >= 0)
                        best = k;
            }
            if (best < 0) {
                if (u.ff)
                    left_of[u.ff->name] = left.size();
                if (u.lut)
                    left_of[u.lut->name] = left.size();
                left.push_back(u);
                continue;
            }
            ChainSlice &s = slices[best];
            int side = free_side(s, u.ff);
            s.ff[side] = u.ff;
            s.b[side] = u.ff->getPort(id_D);
            of_cell[u.ff->name].push_back(best);
            CellInfo *root = ctx->cells.at(s.root).get();
            root->constr_children.push_back(u.ff);
            u.ff->cluster = root->name;
            u.ff->constr_x = 0;
            u.ff->constr_y = s.mux ? s.dy : -(s.slice / 2);
            u.ff->constr_z = s.mux ? s.dz + side : (s.slice % 2) * Z_STRIDE + Z_FFX + side - Z_FLUT;
            u.ff->constr_abs_z = false;
            if (!s.mux)
                chains[root->name].push_back({u.ff, s.slice, Z_FFX + side});
            ffs_in_chains.push_back(u.ff);
            in_chains.insert(u.ff->name);
            placed++;
        }
        units = left;
        unit_of = left_of;
        return placed;
    }

    void pack_slices()
    {
        std::vector<Unit> units;
        dict<IdString, int> unit_of;
        // the cells in the netlist's order (the dictionary iterates the newest first), as Silinx's packer takes them
        std::vector<CellInfo *> in_order;
        for (auto &cell : ctx->cells)
            if (cell.second->cluster == ClusterId() && cell.second->type.in(id_LUT4, id_FF))
                in_order.push_back(cell.second.get());
        std::reverse(in_order.begin(), in_order.end());
        // a LUT with the flip-flop it feeds (its D), the first of its output's loads not in a unit yet; then the
        // flip-flops left, alone
        for (CellInfo *lut : in_order) {
            if (lut->type != id_LUT4)
                continue;
            CellInfo *ff = nullptr;
            if (NetInfo *o = lut->getPort(id_O))
                for (auto &usr : o->users)
                    if (usr.cell->type == id_FF && usr.port == id_D && usr.cell->cluster == ClusterId() && !unit_of.count(usr.cell->name)) {
                        ff = usr.cell;
                        break;
                    }
            unit_of[lut->name] = units.size();
            if (ff)
                unit_of[ff->name] = units.size();
            Unit u;
            u.lut = lut;
            u.ff = ff;
            units.push_back(u);
        }
        for (CellInfo *ff : in_order)
            if (ff->type == id_FF && !unit_of.count(ff->name)) {
                unit_of[ff->name] = units.size();
                Unit u;
                u.ff = ff;
                units.push_back(u);
            }
        int in_chains = ffs_into_chains(units, unit_of);
        if (in_chains)
            log_info("Packed %d flip-flop(s) alone into the slices of carry chains and wide multiplexers.\n", in_chains);
        // a unit's nets, for the affinity: without the clocks, and the nets of many loads
        for (auto &u : units) {
            pool<IdString> seen;
            for (CellInfo *c : {u.lut, u.ff})
                if (c)
                    for (auto &port : c->ports) {
                        NetInfo *n = port.second.net;
                        if (n && port.first != id_CLK && n->users.entries() < 64 && !seen.count(n->name)) {
                            seen.insert(n->name);
                            u.nets.push_back(n);
                        }
                    }
        }
        // the units of critical connections in one slice, unless that costs more slices than CRIT_SLICES allows
        Criticality crit = connection_criticality();
        std::vector<Slice> plain = fill_slices(units, unit_of, crit, false), timed = fill_slices(units, unit_of, crit, true);
        bool timing = timed.size() <= plain.size() + std::max(1, int(CRIT_SLICES * plain.size()));
        // the clusters: F 0, G 1, FFX 2, FFY 3 within the slice, from the cell of the lowest
        const std::vector<Slice> &slices = timing ? timed : plain;
        for (const Slice &s : slices) {
            std::vector<std::pair<CellInfo *, int>> cells;
            for (int side = 0; side < 2; side++) {
                if (s.lut[side])
                    cells.emplace_back(s.lut[side], Z_FLUT + side);
                if (s.ff[side])
                    cells.emplace_back(s.ff[side], Z_FFX + side);
            }
            std::sort(cells.begin(), cells.end(), [](auto &a, auto &b) { return a.second < b.second; });
            CellInfo *root = cells.front().first;
            root->cluster = root->name;
            root->constr_abs_z = false;
            for (size_t k = 1; k < cells.size(); k++) {
                CellInfo *c = cells[k].first;
                root->constr_children.push_back(c);
                c->cluster = root->name;
                c->constr_x = 0;
                c->constr_y = 0;
                c->constr_z = cells[k].second - cells.front().second;
                c->constr_abs_z = false;
            }
        }
        log_info("Packed %d LUTs and flip-flops into %d slices (%s).\n", int(unit_of.size()), int(slices.size()),
                 timing ? "timing-driven" : "by shared nets");
    }

    // ------------------------------------------------------------------ delay estimates
    // The router's estimate of the way from a wire to another, its A*'s remaining cost: from the Manhattan distance d in
    // tiles, 0.2 ns and 65 ps a tile, about a routed connection's least (a LUT's output to a pin of its own CLB 0.21 ns
    // through a direct connection, 65 ps a tile beyond: #2222's fit). Silinx's estimate of an unrouted connection (0.55 ns
    // and 0.1 ns a tile, fpga/timing.js SPEED_4.dist) is its mean, which made the search pass by the direct connections
    // (Silinx #2196: periods 0.3 % shorter on average, the routing 15 % faster).
    delay_t estimateDelay(WireId src, WireId dst) const override
    {
        int sx, sy, dx, dy;
        tile_xy(ctx->chip_info, src.tile, sx, sy);
        tile_xy(ctx->chip_info, dst.tile, dx, dy);
        return 200 + 65 * (std::abs(dx - sx) + std::abs(dy - sy));
    }

    delay_t predictDelay(BelId src_bel, IdString src_pin, BelId dst_bel, IdString dst_pin) const override
    {
        Loc s = ctx->getBelLocation(src_bel), d = ctx->getBelLocation(dst_bel);
        // a LUT (a sum, a wide multiplexer) to the flip-flop of its side: inside the slice; not to a flip-flop alone in a
        // chain's slice, whose D comes only through BX / BY (ffs_into_chains)
        if (s.x == d.x && s.y == d.y && s.z / Z_STRIDE == d.z / Z_STRIDE && dst_pin == id_D) {
            int from = s.z % Z_STRIDE, to = d.z % Z_STRIDE;
            bool side = to == Z_FFX ? from == Z_FLUT || from == Z_XORF || from == Z_F5MUX || from == Z_FMEM
                                    : from == Z_GLUT || from == Z_XORG || from == Z_FXMUX || from == Z_GMEM;
            const CellInfo *ff = ctx->getBoundBelCell(dst_bel);
            if (ctx->getBelType(dst_bel) != id_FF || (side && !(ff && in_chains.count(ff->name))))   // (an IOB's: as ever)
                return 0;
        }
        int dist = std::abs(d.x - s.x) + std::abs(d.y - s.y);
        delay_t lut_m = slicem_extra(src_bel, s.z % Z_STRIDE, src_pin);
        if (clb_tile[src_bel.tile] && clb_tile[dst_bel.tile]) {
            int k = src_pin == id_Q ? 1 : 0;
            return lut_m + clb_axis(k, 0, d.x - s.x) + clb_axis(k, 1, d.y - s.y) - CLB_AXES[k][0][0];
        }
        return lut_m + (src_pin == id_Q ? placed_delay(dist, 490, 380, 95) : placed_delay(dist, 300, 360, 65));
    }

    // A CLB to a CLB (Silinx #2982): the fastest routes' delays Silinx's own placer took (timing.js delayTable: from five
    // CLBs of the XC3S1200E, a search by delay on the PIPs of known bits from the slices' X / Y, or XQ / YQ, to the LUT and
    // BX / BY pins of every CLB, by the offset in tiles, the base and the pin's offset counted), as a sum of the offsets'
    // across (CLB_AXES[kind][0]) and up or down (CLB_AXES[kind][1]), each the mean of both ways: the hexes and long lines
    // make a delay a step function of the distance, a diagonal slower than a straight line of as many tiles (an offset of
    // (4, 4) 1.04 ns, of (8, 0) 0.71 ns), a CLB's own fast connects quicker than its neighbours'. Beyond 24 tiles 30 ps a
    // tile, as Silinx's long lines. The distances' fit (placed_delay) stays for the other sites. With the refinement's
    // timing weight (configurePlacerHeap), the mean periods of one placement per seed 2.4 % shorter on four corpus designs
    // (fpu-adder, itc99-b10, b12, iwls05-sasc), 1.4 % over them and Silinx's examples on the XC3S250E and XC3S1200E.
    static constexpr int CLB_AXIS_N = 25;
    static constexpr delay_t CLB_AXES[2][2][CLB_AXIS_N] = {
            // from a LUT (X / Y): across, up or down
            {{149, 364, 364, 499, 633, 674, 714, 714, 714, 714, 983, 862, 983, 1064, 1064, 1064, 1064, 1288, 1288, 1356,
              1414, 1414, 1374, 1401, 1625},
             {149, 364, 364, 606, 606, 688, 706, 711, 714, 822, 938, 983, 1038, 1056, 1062, 1064, 1207, 1199, 1258, 1347,
              1380, 1414, 1415, 1427, 1443}},
            // from a flip-flop (XQ / YQ)
            {{440, 440, 690, 756, 885, 978, 1019, 1059, 1068, 1085, 1137, 1218, 1165, 1328, 1409, 1409, 1409, 1409, 1633,
              1633, 1759, 1759, 1584, 1717, 1746},
             {440, 440, 709, 729, 951, 957, 1033, 1046, 1057, 1080, 1103, 1328, 1307, 1383, 1401, 1407, 1409, 1445, 1425,
              1501, 1533, 1540, 1543, 1507, 1484}}};
    static delay_t clb_axis(int kind, int axis, int d)
    {
        d = std::abs(d);
        return d < CLB_AXIS_N ? CLB_AXES[kind][axis][d] : CLB_AXES[kind][axis][CLB_AXIS_N - 1] + 30 * (d - CLB_AXIS_N + 1);
    }
    std::vector<bool> clb_tile;

    // A LUT of a SLICEM is 55 ps slower than a SLICEL's (Silinx's fpga/timing.js SPEED_4 Tilo [0.704, 0.759], ISE's
    // speed file -4); the chip database's LUT4 has one arc, a SLICEL's, for every site, so the placer is told here, and
    // keeps the critical paths' LUTs off the SLICEMs (Silinx #2982: its fpu-adder's period 2.4 % shorter on the mean of
    // 4 seeds, iwls05-sasc's and simple-spi's 1.0 % and 1.1 % of 16).
    static constexpr delay_t TILO_SLICEM_EXTRA = 55;
    // (The analysis and the router have a placed SLICEM's own delays: slice_delays.) The same for its F5 multiplexer's way
    // to X (Tif5x [1.025, 1.152], 55 ps of it the LUT's) and FFY's clock to YQ (TckoY [0.587, 0.652]).
    static constexpr delay_t TIF5X_SLICEM_EXTRA = 72, TCKOY_SLICEM_EXTRA = 65;
    delay_t slicem_extra(BelId bel, int z, IdString pin) const
    {
        delay_t extra = z == Z_FLUT || z == Z_GLUT ? (pin != id_Q ? TILO_SLICEM_EXTRA : 0)
                        : z == Z_F5MUX             ? TIF5X_SLICEM_EXTRA
                        : z == Z_FFY               ? TCKOY_SLICEM_EXTRA
                                                   : 0;
        return extra && clb_tile[bel.tile] && on_slicem(bel) ? extra : 0;
    }
    bool on_slicem(BelId bel) const
    {
        Loc l = ctx->getBelLocation(bel);
        return ctx->getBelByLocation(Loc(l.x, l.y, (l.z / Z_STRIDE) * Z_STRIDE + Z_FMEM)) != BelId();   // a SLICEM's MEM16F
    }

    // The placer's estimate of a connection: Silinx's delays of the routes of the examples (#2222), by the distance in
    // tiles and the driver: from a flip-flop's Q (through an OMUX: 0.49 ns in its own CLB, 0.47 ns to the next, then
    // about 95 ps a tile) or from a LUT or another output (its CLB's fast connects: 0.29 ns, then 0.43 ns and about
    // 65 ps a tile). The router's (estimateDelay) is the least of these, the same for both.
    static delay_t placed_delay(int d, int own_clb, int base, int per_tile)
    {
        constexpr int knee = 12, far = 30;
        return d == 0 ? own_clb : base + per_tile * std::min(d, knee) + far * std::max(0, d - knee);
    }

    // A net's load: Silinx's delay model adds a delay per extra branch the net takes off each node of its route
    // (timing.js SPEED_4.branch). On the routes of the examples it comes to about 60 ps per doubling of the fanout
    // (0.04 ns at 2 loads, 0.19 ns at 9 to 16, 0.35 ns at 33 to 64), on every connection of the net.
    delay_t predictNetLoadDelay(const NetInfo *net_info) const override
    {
        int fanout = int(net_info->users.entries());
        constexpr double load_per_doubling = 60;
        return fanout <= 1 ? 0 : delay_t(std::lround(load_per_doubling * std::log2(double(fanout))));
    }

    // HeAP's refinement as a timing-driven annealing (#2222): placer1 from a warm temperature in a window of 30 tiles,
    // 30 passes over the cells per temperature (the carry chains and slices moved whole: getClusterPlacement), the
    // criticalities to the 4th (placer1's 8 leaves too few connections in the cost). Measured on the examples (gates ...
    // vga, the four devices, 8 seeds): periods 2.3 % shorter on average, P&R about twice as long; 1e-7 and a window
    // of 3, HeAP's default, is a greedy pass. The timing cost weighted 0.9 against the wirelength's (placer1's 0.5,
    // Silinx's old placer about 0.43 of a cost normalised otherwise): with the table of CLB delays (predictDelay), 0.8
    // and 0.9 the corpus designs' periods about 0.7 % shorter than 0.5 (Silinx #2982).
    void configurePlacerHeap(PlacerHeapCfg &cfg) override
    {
        cfg.refineTemp = 1e-2;
        cfg.refineDiameter = 30;
        cfg.refinePasses = 30;
        cfg.refineCritExp = 4;
        cfg.refineLambda = 0.9;
    }

    // ------------------------------------------------------------------ routing
    // A global buffer's net reaches its clock pins on the global lines, routed before everything else. (On general
    // routing it would be cheaper for the router, and skewed: trce's 1.5 ns on a clock pin, ISE's DRC silent.)
    bool on_general_routing(WireId w) const
    {
        static const std::regex general("([EWNS](2|6).*|OMUX.*|L[HV].*|[XY]Q?\\d*)");
        return std::regex_match(ctx->getWireName(w)[1].str(ctx), general);
    }

    // BX of a chain's first stage brings its carry in: its DI cannot come through BX too (a net of its own: pin 1 of the
    // LUT). Router 1 would learn that by ripping up, for minutes on a design of a few hundred slices.
    pool<PipId> blocked_pips;
    bool checkPipAvail(PipId pip) const override { return blocked_pips.empty() || !blocked_pips.count(pip); }

    void block_di_on_carry_in()
    {
        for (auto &cell : ctx->cells) {
            CellInfo *m = cell.second.get();
            if (m->type != id_MUXCY || m->bel == BelId() || ctx->getBelLocation(m->bel).z % Z_STRIDE != Z_CYMUXF)
                continue;
            NetInfo *ci = m->getPort(id_CI), *di = m->getPort(id_DI);
            if (!ci || !di || ci == di || (ci->driver.cell && ci->driver.cell->type == id_MUXCY))
                continue;
            WireId w = ctx->getBelPinWire(m->bel, id_DI);
            WireId bx;
            for (PipId up : ctx->getPipsUphill(ctx->getBelPinWire(m->bel, id_CI)))
                if (ctx->getWireName(ctx->getPipSrcWire(up))[1].str(ctx).rfind("CIN", 0) != 0)
                    bx = ctx->getPipSrcWire(up);
            for (PipId up : ctx->getPipsUphill(w))
                if (ctx->getPipSrcWire(up) == bx)
                    blocked_pips.insert(up);
        }
    }

    // A flip-flop alone in a chain's slice: its D only through BX / BY (FXMUX / GYMUX may be giving X / Y the sum), and
    // a DI of another net not through the same BX / BY.
    void block_around_ffs_in_chains()
    {
        for (CellInfo *ff : ffs_in_chains) {
            Loc l = ctx->getBelLocation(ff->bel);
            int off = l.z % Z_STRIDE;
            WireId bypass;
            for (PipId up : ctx->getPipsUphill(ctx->getBelPinWire(ff->bel, id_D))) {
                std::string src = ctx->getWireName(ctx->getPipSrcWire(up))[1].str(ctx);
                if (src.rfind(off == Z_FFX ? "BX" : "BY", 0) == 0)
                    bypass = ctx->getPipSrcWire(up);
                else
                    blocked_pips.insert(up);
            }
            NPNR_ASSERT(bypass != WireId());
            BelId mux = ctx->getBelByLocation(Loc(l.x, l.y, l.z - off + (off == Z_FFX ? Z_CYMUXF : Z_CYMUXG)));
            CellInfo *m = mux == BelId() ? nullptr : ctx->getBoundBelCell(mux);
            if (!m || !m->getPort(id_DI) || m->getPort(id_DI) == ff->getPort(id_D))
                continue;
            for (PipId up : ctx->getPipsUphill(ctx->getBelPinWire(mux, id_DI)))
                if (ctx->getPipSrcWire(up) == bypass)
                    blocked_pips.insert(up);
        }
    }

    // A chain's DI of another net than its LUT's four inputs: not through pin 1 of the LUT (CY0F / CY0G), which one of
    // them needs, but through BX / BY. Router 2 took pin 1 for the DI, a net in no conflict, and so never moved it: the
    // LUT's four nets were left three pins, overused for ever (pmnmalo/Silinx-ISE#2977). (BX / BY not open to the DI:
    // left as it is.)
    void block_di_on_full_luts()
    {
        for (auto &cell : ctx->cells) {
            CellInfo *m = cell.second.get();
            if (m->type != id_MUXCY || m->bel == BelId())
                continue;
            NetInfo *di = m->getPort(id_DI);
            if (!di)
                continue;
            Loc l = ctx->getBelLocation(m->bel);
            int off = l.z % Z_STRIDE;
            BelId lb = ctx->getBelByLocation(Loc(l.x, l.y, l.z - off + (off == Z_CYMUXF ? Z_FLUT : Z_GLUT)));
            const CellInfo *lut = lb == BelId() ? nullptr : ctx->getBoundBelCell(lb);
            if (!lut)
                continue;
            pool<IdString> ins;
            for (IdString p : {id_I0, id_I1, id_I2, id_I3})
                if (const NetInfo *n = lut->getPort(p))
                    ins.insert(n->name);
            if (ins.size() < 4 || ins.count(di->name))
                continue;
            std::vector<PipId> pin1;
            bool bypass_open = false;
            for (PipId up : ctx->getPipsUphill(ctx->getBelPinWire(m->bel, id_DI))) {
                std::string src = ctx->getWireName(ctx->getPipSrcWire(up))[1].str(ctx);
                if (src.rfind(off == Z_CYMUXF ? "BX" : "BY", 0) == 0)
                    bypass_open = bypass_open || !blocked_pips.count(up);
                else
                    pin1.push_back(up);
            }
            if (bypass_open)
                for (PipId up : pin1)
                    blocked_pips.insert(up);
        }
    }

    // a user's pin reached from the net's bound wires on dedicated paths (none of the general routing), the route bound;
    // false if there is none. `outputs`: the dedicated paths of dedicated_reach, through the output multiplexers (a DCM's
    // outputs reach their buffers through its OMUX wires); else none of on_general_routing's wires.
    bool route_dedicated(NetInfo *net, const PortRef &usr, bool outputs = false)
    {
        std::queue<WireId> visit;
        dict<WireId, PipId> back;
        WireId sink = ctx->getNetinfoSinkWire(net, usr, 0), found;
        visit.push(sink);
        while (!visit.empty() && found == WireId()) {
            WireId w = visit.front();
            visit.pop();
            if (ctx->getBoundWireNet(w) == net) {
                found = w;
                break;
            }
            for (PipId up : ctx->getPipsUphill(w)) {
                WireId src = ctx->getPipSrcWire(up);
                if (back.count(src) || !ctx->checkPipAvail(up) || (outputs ? general_wire(ctx->getWireName(src)[1].str(ctx)) : on_general_routing(src)))
                    continue;
                if (!ctx->checkWireAvail(src) && ctx->getBoundWireNet(src) != net)
                    continue;
                back[src] = up;
                visit.push(src);
            }
        }
        if (found == WireId())
            return false;
        // the route found, from the net's wires down to the pin: each wire with the PIP into it
        for (WireId w = found; w != sink;) {
            PipId down = back.at(w);
            w = ctx->getPipDstWire(down);
            if (ctx->getBoundWireNet(w) != net)
                ctx->bindPip(down, net, STRENGTH_LOCKED);
        }
        return true;
    }

    // The clock inputs of the DCMs and the global buffers from a pad or a DCM, on their dedicated paths when they have
    // one (#2770: the router took general routing, cheaper for it, ISE's DRC silent): a pad into a DCM's CLKIN
    // (DCM_DLL_CLKPADk) or a buffer's I0 / I1 (CLKT_CKIk), a DCM's output into a buffer's I0 (DLL_OUTk).
    void route_clock_inputs()
    {
        for (auto &n : ctx->nets) {
            NetInfo *net = n.second.get();
            CellInfo *d = net->driver.cell;
            if (!d || !(d->type == id_IOB || d->type == id_DCM))
                continue;
            std::vector<PortRef> pins;
            for (auto &usr : net->users)
                if ((usr.cell->type == id_DCM && usr.port.in(id_CLKIN, id_CLKFB)) || (usr.cell->type == id_BUFGMUX && usr.port.in(id_I0, id_I1)))
                    pins.push_back(usr);
            if (pins.empty())
                continue;
            WireId source = ctx->getNetinfoSourceWire(net);
            if (ctx->getBoundWireNet(source) != net)
                ctx->bindWire(source, net, STRENGTH_LOCKED);
            for (auto &usr : pins)
                route_dedicated(net, usr, true);   // (none: the router's)
            if (net->wires.size() == 1)
                ctx->unbindWire(source);
        }
    }

    // ------------------------------------------------------------------ the delays of Silinx's analysis
    // (Silinx #2982) Its model, fitted to ISE's (fpga/timing.js SPEED_4), has two things the PIPs' and the cells' delays
    // of the chip database leave out, without which the timing analysis here takes another path as the critical one: each
    // branch a net takes off a wire beyond the first makes that wire slower for all its loads (fitted to reportgen
    // -delay), and a SLICEM's logic is slower than a SLICEL's (trce's).
    bool count_loads = true, count_slicem = true; // (-o branch-loads=0, -o slicem-delays=0: without)

    // a branch's load on the wire a PIP drives, by the wire's class, which the PIP's delay tells (SPEED_4.wire: the chip
    // database keeps no names of its classes); -1: no wire of the general routing
    static delay_t wire_load(delay_t pip_delay)
    {
        switch (pip_delay) {
        case 345:
            return 27; // OMUX
        case 269:
            return 13; // a double
        case 350:
            return 18; // a hex
        case 208:
            return 213; // an input multiplexer
        case 445: // a long line
        case 414: // a global clock's
        case 162: // an IOB's
        case 300:
        case 240: // a block RAM's or a multiplier's input
            return 0;
        default:
            return -1;
        }
    }
    static constexpr delay_t SOURCE_LOAD = 49; // the driver's pin

    // the load of each branch of a routed net beyond the first off one of its wires, and whether a PIP off that wire is a
    // branch (at the driver only the general routing's are: not a LUT's own ways inside its slice)
    delay_t branch_load(const NetInfo *net, WireId wire, bool &at_source) const
    {
        PipId pip = net->wires.at(wire).pip;
        at_source = true;
        if (pip == PipId())
            return SOURCE_LOAD;
        delay_t load = wire_load(ctx->getPipDelay(pip).maxDelay());
        at_source = load < 0 && net->wires.at(ctx->getPipSrcWire(pip)).pip == PipId();
        return at_source ? SOURCE_LOAD : std::max<delay_t>(load, 0);
    }
    bool is_branch(PipId pip, bool at_source) const
    {
        return !at_source || wire_load(ctx->getPipDelay(pip).maxDelay()) >= 0;
    }

    // A global clock reaches all its loads at once, as in Silinx's analysis and trce's (no skew): the global lines' delay,
    // without the input multiplexer a block RAM's or a multiplier's clock takes from them, 0.21 ns that made each path
    // from a block RAM longer. Not a load the general routing takes the clock to: its PIPs' delay.
    bool global_clock_delay(const NetInfo *net, const PortRef &sink, DelayQuad &delay) const
    {
        WireId source = ctx->getNetinfoSourceWire(net);
        delay_t d = 0;
        for (WireId dst : ctx->getNetinfoSinkWires(net, sink))
            for (WireId w = dst; w != source;) {
                auto it = net->wires.find(w);
                if (it == net->wires.end() || it->second.pip == PipId())
                    return false; // (not routed yet)
                delay_t pip = ctx->getPipDelay(it->second.pip).maxDelay();
                if (pip != 0 && pip != 208 && pip != 414) // (an input multiplexer, a global line: wire_load)
                    return false;
                d += pip == 414 ? pip : 0;
                w = ctx->getPipSrcWire(it->second.pip);
            }
        delay = DelayQuad(d);
        return true;
    }

    bool getArcDelayOverride(const NetInfo *net, const PortRef &sink, DelayQuad &delay) const override
    {
        if (!count_loads)
            return false;
        if (on_global(net) && has_prefix(sink.port.str(ctx), "CLK"))
            return global_clock_delay(net, sink, delay);
        if (on_global(net) || has_prefix(sink.port.str(ctx), "CLK"))
            return false;
        WireId source = ctx->getNetinfoSourceWire(net);
        delay_t worst = 0;
        for (WireId dst : ctx->getNetinfoSinkWires(net, sink)) {
            delay_t d = 0;
            for (WireId w = dst; w != source;) {
                auto it = net->wires.find(w);
                if (it == net->wires.end() || it->second.pip == PipId())
                    return false; // (not routed yet)
                d += ctx->getPipDelay(it->second.pip).maxDelay() + ctx->getWireDelay(w).maxDelay();
                w = ctx->getPipSrcWire(it->second.pip);
                if (!net->wires.count(w))
                    return false;
                bool at_source;
                delay_t load = branch_load(net, w, at_source);
                if (load == 0)
                    continue;
                int branches = 0;
                for (PipId pip : ctx->getPipsDownhill(w)) {
                    auto to = net->wires.find(ctx->getPipDstWire(pip));
                    if (to != net->wires.end() && to->second.pip == pip && is_branch(pip, at_source))
                        branches++;
                }
                d += load * std::max(0, branches - 1);
            }
            worst = std::max(worst, d);
        }
        delay = DelayQuad(worst);
        return true;
    }

    // The placed slices' cells take their own delays: those of a SLICEM on one, FFY's clock to YQ
    void slice_delays()
    {
        if (!count_slicem || !ctx->speed_grade)
            return;
        static const std::set<std::string> logic = {"LUT4", "MUXF5", "MUXF6", "MUXF7", "MUXF8", "MUXCY", "MUXCYF",
                                                    "MUXCYG", "XORCY", "XORCYF", "XORCYG", "FF", "FFN"};
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            if (ci->bel == BelId() || ci->timing_index == -1)
                continue;
            std::string type = IdString(ctx->speed_grade->cell_types[ci->timing_index].type_variant).str(ctx);
            if (!logic.count(type))
                continue;
            if (ctx->getBelType(ci->bel) == id_FF && ctx->getBelLocation(ci->bel).z % Z_STRIDE == Z_FFY)
                type += "Y";
            if (on_slicem(ci->bel))
                type += "M";
            int index = ctx->get_cell_timing_idx(ctx->id(type));
            if (index != -1) // (-1: a chip database before them)
                ci->timing_index = index;
        }
    }

    void preRoute() override
    {
        slice_delays();
        vcc_carry_ins();
        route_constants();
        block_di_on_carry_in();
        block_around_ffs_in_chains();
        block_di_on_full_luts();
        route_clock_inputs();
        std::vector<NetInfo *> clocks;
        for (auto &net : ctx->nets)
            if (on_global(net.second.get()))
                clocks.push_back(net.second.get());
        for (NetInfo *net : clocks) {
            WireId source = ctx->getNetinfoSourceWire(net);
            ctx->bindWire(source, net, STRENGTH_LOCKED);
            int left = 0;
            std::string pins;   // (the first pins left, named in the warning)
            for (auto &usr : net->users) {
                if (!has_prefix(usr.port.str(ctx), "CLK") || route_dedicated(net, usr))
                    continue;
                // (a DCM's CLKIN / CLKFB from a global buffer the DCM's edge does not have: the router's, with no
                // warning, as Silinx's engine, which ISE's DRC passes; a DCM's outputs reach only its edge's buffers)
                if (usr.cell->type == id_DCM)
                    continue;
                if (left++ < 3)
                    pins += stringf("%s%s.%s", pins.empty() ? "" : ", ", ctx->nameOf(usr.cell), usr.port.c_str(ctx));
                // (left to the router)
            }
            if (left)
                log_warning("the clock '%s': %d clock pin(s) out of the reach of its global line (%s%s).\n", ctx->nameOf(net), left, pins.c_str(),
                            left > 3 ? ", ..." : "");
            // (none reached: the source left to the router too, which takes a net's bound wires as parts of its routes)
            if (net->wires.size() == 1)
                ctx->unbindWire(source);
        }
    }

    // The polish of the critical path (polish.cc, Silinx #2982; -o polish=0: none), and the timing report again
    void postRoute() override
    {
        const auto &opts = ctx->args.options;
        auto option = [&](const char *name, int def) { return opts.count(name) ? opts[name].as<int>() : def; };
        PolishCfg cfg;
        cfg.changes = option("polish", cfg.changes);
        cfg.load = [this](const NetInfo *net, WireId wire, bool &at_source) {
            return count_loads ? branch_load(net, wire, at_source) : (at_source = false, delay_t(0));
        };
        cfg.is_branch = [this](PipId pip, bool at_source) { return is_branch(pip, at_source); };
        cfg.pip_ok = [this](PipId pip) { return checkPipAvail(pip); };
        if (cfg.changes <= 0)
            return;
        polish_critical_path(ctx, cfg);
        if (!ctx->checkRoutedDesign())
            log_error("the critical path's polish left the design unrouted.\n");
        timing_analysis(ctx, true, true, true, true, true);
    }

    // ------------------------------------------------------------------ validity
    // A slice holding a carry chain's stage or a wide multiplexer takes no cell of another cluster: their BX / BY (a
    // chain's carry in or DI, a multiplexer's select) would be another cell's too (a flip-flop's D through BX), and the
    // router could not part them. (The flip-flops alone that suit a chain's BX / BY join its cluster: ffs_into_chains.)
    // a slice whose GND source is used and that holds other cells
    bool gnd_shares_slice(BelId bel) const
    {
        Loc l = ctx->getBelLocation(bel);
        int base = l.z - l.z % Z_STRIDE;
        BelId g = ctx->getBelByLocation(Loc(l.x, l.y, base + Z_GND));
        if (g == BelId() || !ctx->getBoundBelCell(g))
            return false;
        for (int z = 0; z <= Z_FXMUX; z++) {
            BelId b = ctx->getBelByLocation(Loc(l.x, l.y, base + z));
            if (b != BelId() && ctx->getBoundBelCell(b))
                return true;
        }
        return false;
    }

    bool foreign_in_slice(BelId bel) const
    {
        Loc l = ctx->getBelLocation(bel);
        int base = l.z - l.z % Z_STRIDE;
        auto cell_at = [&](int z) -> const CellInfo * {
            BelId b = ctx->getBelByLocation(Loc(l.x, l.y, base + z));
            return b == BelId() ? nullptr : ctx->getBoundBelCell(b);
        };
        const CellInfo *owner = nullptr;
        for (int z : {Z_CYMUXF, Z_CYMUXG, Z_XORF, Z_XORG, Z_F5MUX, Z_FXMUX, Z_FMEM, Z_GMEM})
            if (!owner)
                owner = cell_at(z);
        if (!owner)
            return false;
        for (int z = 0; z <= Z_GMEM; z++)
            if (const CellInfo *k = cell_at(z))
                if (k->cluster != owner->cluster)
                    return true;
        return false;
    }

    // The two flip-flops of a slice share CLK, CE, SR and the set / reset mode.
    // The two buffers of a pair share their input lines (Silinx's place-bufgs.js, #846): the I1 of one is driven from the
    // line of the other's I0. The partner of each BUFGMUX: the one whose I0's wire is driven from the line of its I1's.
    mutable dict<BelId, BelId> partners;
    BelId partner(BelId b) const
    {
        if (partners.empty()) {
            auto lines = [&](BelId x, IdString pin) {
                pool<WireId> w;
                for (PipId p : ctx->getPipsUphill(ctx->getBelPinWire(x, pin)))
                    w.insert(ctx->getPipSrcWire(p));
                return w;
            };
            std::vector<BelId> bufs;
            for (BelId x : ctx->getBels())
                if (ctx->getBelType(x) == id_BUFGMUX)
                    bufs.push_back(x);
            for (BelId x : bufs) {
                pool<WireId> l1 = lines(x, id_I1);
                for (BelId y : bufs)
                    if (y != x)
                        for (WireId w : lines(y, id_I0))
                            if (l1.count(w))
                                partners[x] = y;
            }
            if (partners.empty())
                partners[BelId()] = BelId();   // (none: looked for once)
        }
        auto f = partners.find(b);
        return f == partners.end() ? BelId() : f->second;
    }

    // a clock switch (I1 used) and a buffer on its partner only when the partner's I0 is the switch's I1, both ways
    bool pair_ok(BelId bel, bool explain_invalid) const
    {
        BelId other = partner(bel);
        const CellInfo *a = ctx->getBoundBelCell(bel), *b = other == BelId() ? nullptr : ctx->getBoundBelCell(other);
        if (!a || !b)
            return true;
        auto in = [](const CellInfo *c, IdString p) { return c->getPort(p); };
        bool ok = (!in(a, id_I1) || in(a, id_I1) == in(b, id_I0)) && (!in(b, id_I1) || in(b, id_I1) == in(a, id_I0));
        if (!ok && explain_invalid)
            log_nonfatal_error("%s and %s: a pair of global buffers whose shared input lines carry different clocks\n", ctx->nameOf(a), ctx->nameOf(b));
        return ok;
    }

    // The lines of the global clock network (Silinx's place.js, #95): the top / bottom buffer of each line k (bottom: lines
    // 0 to 3, top: 4 to 7, the tile's last buffer first) reaches the whole chip; a side buffer of line k (the tile's k-th)
    // drives line k of its half only, left or right of the clock tiles' column. In each half line k comes from the top /
    // bottom buffer or from the side buffer, never both.
    struct BufLine
    {
        int half;   // -1 left, 1 right, 0 top / bottom
        int line;
    };
    mutable dict<BelId, BufLine> buf_lines;
    mutable dict<std::pair<int, int>, BelId> line_buffers;   // (half, line) -> buffer
    mutable int centre_x = -1;

    void read_lines() const
    {
        if (centre_x >= 0)
            return;
        std::map<std::pair<int, int>, std::vector<BelId>> tiles;
        for (BelId b : ctx->getBels())
            if (ctx->getBelType(b) == id_BUFGMUX) {
                Loc l = ctx->getBelLocation(b);
                tiles[{l.x, l.y}].push_back(b);
            }
        // (the clock tiles' column: the X of two of the four tiles, top and bottom)
        dict<int, int> per_x;
        for (auto &t : tiles)
            per_x[t.first.first]++;
        for (auto &x : per_x)
            if (x.second == 2)
                centre_x = x.first;
        int top_y = INT_MAX;
        for (auto &t : tiles)
            if (t.first.first == centre_x)
                top_y = std::min(top_y, t.first.second);
        for (auto &t : tiles) {
            std::vector<BelId> &bs = t.second;
            std::sort(bs.begin(), bs.end(), [&](BelId a, BelId b) { return ctx->getBelLocation(a).z < ctx->getBelLocation(b).z; });
            for (int r = 0; r < int(bs.size()); r++) {
                BufLine bl;
                if (t.first.first == centre_x)
                    bl = {0, (t.first.second == top_y ? 4 : 0) + int(bs.size()) - 1 - r};
                else
                    bl = {t.first.first < centre_x ? -1 : 1, r};
                buf_lines[bs[r]] = bl;
                line_buffers[{bl.half, bl.line}] = bs[r];
            }
        }
    }

    BelId line_buffer(int half, int line) const
    {
        read_lines();
        auto f = line_buffers.find({half, line});
        return f == line_buffers.end() ? BelId() : f->second;
    }

    // a cell's clock pins (CLK*) in reach of their global lines at column x: on a side buffer, in its half; on a top /
    // bottom buffer, out of a half whose side buffer of that line is used
    bool clocks_reach(const CellInfo *c, int x, bool explain_invalid) const
    {
        read_lines();
        int half = x < centre_x ? -1 : x > centre_x ? 1 : 0;
        if (!half)
            return true;
        for (auto &p : c->ports) {
            if (p.second.type != PORT_IN || !p.second.net || !has_prefix(p.first.str(ctx), "CLK"))
                continue;
            const CellInfo *d = p.second.net->driver.cell;
            if (!d || d->type != id_BUFGMUX || d->bel == BelId() || !buf_lines.count(d->bel))
                continue;
            BufLine bl = buf_lines.at(d->bel);
            bool ok = bl.half ? bl.half == half : !ctx->getBoundBelCell(line_buffer(half, bl.line));
            if (!ok) {
                if (explain_invalid)
                    log_nonfatal_error("%s: its clock %s does not reach this half of the chip\n", ctx->nameOf(c), ctx->nameOf(p.second.net));
                return false;
            }
        }
        return true;
    }

    // A block RAM and the multiplier of its tile share the tile's routing (Silinx's place-hard.js): both only when the
    // block RAM's ports are at most 18 bits wide (a port of 36: the multiplier's inputs take its upper data bits)
    bool hard_pair_ok(BelId bel, bool explain_invalid) const
    {
        const CellInfo *a = ctx->getBoundBelCell(bel);
        if (!a)
            return true;
        const IdString ramb = ctx->id("RAMB16"), mult = ctx->id("MULT18X18SIO");
        bool ram = ctx->getBelType(bel) == ramb;
        Loc l = ctx->getBelLocation(bel);
        for (BelId b : ctx->getBelsByTile(l.x, l.y)) {
            const CellInfo *o = ctx->getBelType(b) == (ram ? mult : ramb) ? ctx->getBoundBelCell(b) : nullptr;
            if (!o)
                continue;
            const CellInfo *r = ram ? a : o;
            auto width = [&](const char *k) { auto f = r->params.find(ctx->id(k)); return f == r->params.end() ? 0 : int(f->second.as_int64()); };
            if (width("PORTA_WIDTH") == 36 || width("PORTB_WIDTH") == 36) {
                if (explain_invalid)
                    log_nonfatal_error("%s and %s: a block RAM with a port of 36 bits and the multiplier of its tile\n", ctx->nameOf(a), ctx->nameOf(o));
                return false;
            }
        }
        return true;
    }

    bool isBelLocationValid(BelId bel, bool explain_invalid) const override
    {
        if (ctx->getBelType(bel) == id_BUFGMUX)
            return pair_ok(bel, explain_invalid);
        if (ctx->getBelType(bel).in(ctx->id("RAMB16"), ctx->id("MULT18X18SIO")) && !hard_pair_ok(bel, explain_invalid))
            return false;
        Loc l = ctx->getBelLocation(bel);
        if (const CellInfo *c = ctx->getBoundBelCell(bel);
            c && !c->type.in(id_IOB, id_IFF, id_OFF, id_TFF, id_DCM) && !clocks_reach(c, l.x, explain_invalid))
            return false;
        int off = l.z % Z_STRIDE;
        if (off <= Z_GMEM && ctx->getBoundBelCell(bel) && foreign_in_slice(bel)) {
            if (explain_invalid)
                log_nonfatal_error("%s: in a slice of a carry chain, a wide multiplexer or a memory it is not part of\n",
                                   ctx->nameOf(ctx->getBoundBelCell(bel)));
            return false;
        }
        if ((off <= Z_FXMUX || off == Z_GND) && ctx->getBoundBelCell(bel) && gnd_shares_slice(bel)) {
            if (explain_invalid)
                log_nonfatal_error("%s: a constant 0's slice has room for nothing else\n", ctx->nameOf(ctx->getBoundBelCell(bel)));
            return false;
        }
        if (off != Z_FFX && off != Z_FFY)
            return true;
        BelId other = ctx->getBelByLocation(Loc(l.x, l.y, l.z - off + (off == Z_FFX ? Z_FFY : Z_FFX)));
        const CellInfo *a = ctx->getBoundBelCell(bel), *b = other == BelId() ? nullptr : ctx->getBoundBelCell(other);
        if (!a || !b)
            return true;
        for (IdString p : {id_CLK, id_CE, id_SR})
            if (a->getPort(p) != b->getPort(p)) {
                if (explain_invalid)
                    log_nonfatal_error("%s and %s: different %s in one slice\n", ctx->nameOf(a), ctx->nameOf(b),
                                       p.c_str(ctx));
                return false;
            }
        return same_mode(a, b);
    }
};

struct Spartan3EArch : HimbaechelArch
{
    Spartan3EArch() : HimbaechelArch("spartan3e") {};
    bool match_device(const std::string &device) override { return device.rfind("xc3s", 0) == 0; }
    std::unique_ptr<HimbaechelAPI> create(const std::string &device) override
    {
        return std::make_unique<Spartan3EImpl>(device);
    }
} spartan3eArch;

} // namespace

NEXTPNR_NAMESPACE_END
