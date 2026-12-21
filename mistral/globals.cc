/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Copyright (C) 2021  gatecat <gatecat@ds0.me>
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

#include "log.h"
#include "nextpnr.h"
#include "util.h"

#include <queue>

NEXTPNR_NAMESPACE_BEGIN

void Arch::create_clkbuf(int x, int y)
{
    for (int z = 0; z < 4; z++) {
        if (z != 2)
            continue; // TODO: why do other Zs not work?
        // For now we only consider the input path from general routing, other inputs like dedicated clock pins are
        // still a TODO
        BelId bel = add_bel(x, y, idf("CLKBUF[%d]", z), id_MISTRAL_CLKENA);
        add_bel_pin(bel, id_A, PORT_IN, get_port(CycloneV::CMUXHG, x, y, -1, CycloneV::CLKIN, z));
        add_bel_pin(bel, id_Q, PORT_OUT, get_port(CycloneV::CMUXHG, x, y, z, CycloneV::CLKOUT));
        // TODO: enable pin
        bel_data(bel).block_index = z;
    }
    // The other lanes take a PLL's outputs only (create_plls): a bel type of their own, which the placer is never
    // offered, so that the placement of a design with no PLL stays as it was. Their input is a wire of nextpnr's,
    // reached from the PLLs' counters alone.
    for (int z : {3, 1, 0}) {
        BelId bel = add_bel(x, y, idf("CLKBUF[%d]", z), id_MISTRAL_CLKENA_PLL);
        add_bel_pin(bel, id_A, PORT_IN, add_wire(x, y, idf("CLKBUF%d_INPUT", z)));
        add_bel_pin(bel, id_Q, PORT_OUT, get_port(CycloneV::CMUXHG, x, y, z, CycloneV::CLKOUT));
        bel_data(bel).block_index = z;
    }
}

bool Arch::is_clkbuf_cell(IdString cell_type) const { return cell_type.in(id_MISTRAL_CLKENA, id_MISTRAL_CLKBUF); }

void Arch::create_hps_mpu_general_purpose(int x, int y)
{
    BelId gp_bel =
            add_bel(x, y, id_cyclonev_hps_interface_mpu_general_purpose, id_cyclonev_hps_interface_mpu_general_purpose);
    for (int i = 0; i < 32; i++) {
        add_bel_pin(gp_bel, idf("gp_in[%d]", i), PORT_IN,
                    get_port(CycloneV::HPS_MPU_GENERAL_PURPOSE, x, y, -1, CycloneV::GP_IN, i));
        add_bel_pin(gp_bel, idf("gp_out[%d]", i), PORT_OUT,
                    get_port(CycloneV::HPS_MPU_GENERAL_PURPOSE, x, y, -1, CycloneV::GP_OUT, i));
    }
}

// The FPLLs (ported from DeanoC/nextpnr's Cyclone V PLL support, mistral/tests/pll/README.md there): every FPLL a bel
// (altera_pll) with its counters C0..C8 as pins, every dedicated GPIO -> CLKIN reference edge and every counter -> clock
// buffer edge Mistral describes (its p2p links); the packer (setup_plls, pack.cc) maps the outputs onto the counters.
void Arch::create_plls()
{
    const auto links = cyclonev->get_all_p2p();
    auto is_ref_link = [&](CycloneV::pnode_t src, CycloneV::pnode_t dst, CycloneV::pos_t pos) {
        return CycloneV::pn2bt(dst) == CycloneV::FPLL && CycloneV::pn2p(dst) == pos &&
               CycloneV::pn2pt(dst) == CycloneV::CLKIN && CycloneV::pn2pi(dst) >= 0 && CycloneV::pn2pi(dst) <= 3 &&
               CycloneV::pn2bt(src) == CycloneV::GPIO;
    };
    auto counter_link = [&](CycloneV::pnode_t src, CycloneV::pnode_t dst, CycloneV::pos_t pos,
                            CycloneV::block_type_t cmux) {
        return CycloneV::pn2bt(src) == CycloneV::FPLL && CycloneV::pn2p(src) == pos &&
               CycloneV::pn2pt(src) == CycloneV::PLLCOUT && CycloneV::pn2pi(src) >= 0 && CycloneV::pn2pi(src) <= 8 &&
               CycloneV::pn2bt(dst) == cmux && CycloneV::pn2pt(dst) == CycloneV::PLLIN && CycloneV::pn2pi(dst) >= 0 &&
               CycloneV::pn2pi(dst) <= 15;
    };
    struct Site
    {
        BelId bel;
        WireId ref;
        std::array<WireId, 9> counters;
    };
    std::vector<Site> sites;
    auto add_ref = [&](const Site &site, CycloneV::pnode_t src, CycloneV::pnode_t dst, bool private_edge) {
        WireId pad = get_port(CycloneV::GPIO, CycloneV::pn2x(src), CycloneV::pn2y(src), CycloneV::pn2bi(src),
                              CycloneV::DATAIN, 0);
        // Quartus selects the dedicated input CLKIN(k) with CLKIN_0_SRC = 4 + k
        PipId pip = add_pip(pad, site.ref);
        pll_ref_select[pip] = 4 + CycloneV::pn2pi(dst);
        if (private_edge)
            pll_private_ref_pips.insert(pip);
    };
    auto add_counter = [&](Site &site, CycloneV::pnode_t src, CycloneV::pnode_t dst) {
        int counter = CycloneV::pn2pi(src);
        if (site.counters[counter] == WireId()) {
            Loc l = getBelLocation(site.bel);
            site.counters[counter] = add_wire(l.x, l.y, idf("FPLL_C%d", counter));
            add_bel_pin(site.bel, idf("C%d", counter), PORT_OUT, site.counters[counter]);
        }
        for (BelId clock : getBelsByTile(CycloneV::pn2x(dst), CycloneV::pn2y(dst))) {
            if (!getBelType(clock).in(id_MISTRAL_CLKENA, id_MISTRAL_CLKENA_PLL))
                continue;
            int lane = bel_data(clock).block_index;
            bool vertical = CycloneV::pn2bt(dst) == CycloneV::CMUXVG;
            if (vertical != (lane >= 4))
                continue;
            PipId pip = add_pip(site.counters[counter], getBelPinWire(clock, id_A));
            pll_clock_select[pip] = 8 + CycloneV::pn2pi(dst);
            // the fabric's lane: its edges from a counter are the PLL nets' only
            if (lane == 2)
                pll_private_pips.insert(pip);
            pll_clock_bels[site.bel][counter].push_back(clock);
        }
    };
    for (auto pos : cyclonev->fpll_get_pos()) {
        int x = CycloneV::pos2x(pos), y = CycloneV::pos2y(pos);
        Site site;
        site.bel = add_bel(x, y, id_altera_pll, id_altera_pll);
        site.ref = add_wire(x, y, id("FPLL_REFCLK"));
        add_bel_pin(site.bel, id_refclk, PORT_IN, site.ref);
        add_bel_pin(site.bel, id_rst, PORT_IN, get_port(CycloneV::FPLL, x, y, -1, CycloneV::NRESET0));
        add_bel_pin(site.bel, id_locked, PORT_OUT, get_port(CycloneV::FPLL, x, y, -1, CycloneV::LOCK0));
        sites.push_back(site);
    }
    // The vertical global clock muxes' lanes (block_index 4..7): a PLL's only, no fabric input.
    for (auto pos : cyclonev->cmuxv_get_pos()) {
        int x = CycloneV::pos2x(pos), y = CycloneV::pos2y(pos);
        for (int z = 0; z < 4; ++z) {
            if (!has_port(CycloneV::CMUXVG, x, y, z, CycloneV::CLKOUT))
                continue;
            BelId bel = add_bel(x, y, idf("VCLKBUF[%d]", z), id_MISTRAL_CLKENA_PLL);
            add_bel_pin(bel, id_A, PORT_IN, add_wire(x, y, idf("VCLKBUF%d_INPUT", z)));
            add_bel_pin(bel, id_Q, PORT_OUT, get_port(CycloneV::CMUXVG, x, y, z, CycloneV::CLKOUT));
            bel_data(bel).block_index = 4 + z;
        }
    }
    for (auto &site : sites) {
        Loc l = getBelLocation(site.bel);
        CycloneV::pos_t pos = CycloneV::xy2pos(l.x, l.y);
        for (const auto &link : links) {
            auto src = link.first, dst = link.second;
            if (is_ref_link(src, dst, pos)) {
                // CLKIN(0), and CLKIN(2) of the FPLL at (0, 31), the inputs Quartus's designs were measured on
                bool primary = CycloneV::pn2pi(dst) == 0 || (l.x == 0 && l.y == 31 && CycloneV::pn2pi(dst) == 2);
                add_ref(site, src, dst, !primary);
            }
            if (counter_link(src, dst, pos, CycloneV::CMUXHG) || counter_link(src, dst, pos, CycloneV::CMUXVG))
                add_counter(site, src, dst);
        }
    }
}

WireId Arch::pll_output_wire(const CellInfo *pll, IdString port) const
{
    if (pll == nullptr || pll->bel == BelId())
        return WireId();
    auto found = pll->pin_data.find(port);
    if (found == pll->pin_data.end() || found->second.bel_pins.size() != 1)
        return WireId();
    return getBelPinWire(pll->bel, found->second.bel_pins.front());
}

void Arch::create_control(int x, int y)
{
    BelId oscillator_bel = add_bel(x, y, id_cyclonev_oscillator, id_cyclonev_oscillator);
    add_bel_pin(oscillator_bel, id_oscena, PORT_IN, get_port(CycloneV::CTRL, x, y, -1, CycloneV::OSC_ENA, -1));
    add_bel_pin(oscillator_bel, id_clkout, PORT_OUT, get_port(CycloneV::CTRL, x, y, -1, CycloneV::CLK_OUT, -1));
    add_bel_pin(oscillator_bel, id_clkout1, PORT_OUT, get_port(CycloneV::CTRL, x, y, -1, CycloneV::CLK_OUT1, -1));
}

struct MistralGlobalRouter
{
    Context *ctx;

    MistralGlobalRouter(Context *ctx) : ctx(ctx) {};

    // When routing globals; we allow global->local for some tricky cases but never local->local
    bool global_pip_filter(PipId pip) const
    {
        auto src_type = CycloneV::rn2t(pip.src);
        return src_type != CycloneV::H14 && src_type != CycloneV::H6 && src_type != CycloneV::H3 &&
               src_type != CycloneV::V12 && src_type != CycloneV::V2 && src_type != CycloneV::V4 &&
               src_type != CycloneV::WM;
    }

    // Dedicated backwards BFS routing for global networks
    template <typename Tfilt>
    bool backwards_bfs_route(NetInfo *net, store_index<PortRef> user_idx, int iter_limit, bool strict, Tfilt pip_filter)
    {
        // Queue of wires to visit
        std::queue<WireId> visit;
        // Wire -> upstream pip
        dict<WireId, PipId> backtrace;

        // Lookup source and destination wires
        WireId src = ctx->getNetinfoSourceWire(net);
        WireId dst = ctx->getNetinfoSinkWire(net, net->users.at(user_idx), 0);

        if (src == WireId())
            log_error("Net '%s' has an invalid source port %s.%s\n", ctx->nameOf(net), ctx->nameOf(net->driver.cell),
                      ctx->nameOf(net->driver.port));

        if (dst == WireId())
            log_error("Net '%s' has an invalid sink port %s.%s\n", ctx->nameOf(net),
                      ctx->nameOf(net->users.at(user_idx).cell), ctx->nameOf(net->users.at(user_idx).port));

        if (ctx->getBoundWireNet(src) != net)
            ctx->bindWire(src, net, STRENGTH_LOCKED);

        if (src == dst) {
            // Nothing more to do
            return true;
        }

        visit.push(dst);
        backtrace[dst] = PipId();

        int iter = 0;

        while (!visit.empty() && (iter++ < iter_limit)) {
            WireId cursor = visit.front();
            visit.pop();
            // Search uphill pips
            for (PipId pip : ctx->getPipsUphill(cursor)) {
                // Skip pip if unavailable, and not because it's already used for this net
                if (!ctx->checkPipAvail(pip) && ctx->getBoundPipNet(pip) != net)
                    continue;
                WireId prev = ctx->getPipSrcWire(pip);
                // Ditto for the upstream wire
                if (!ctx->checkWireAvail(prev) && ctx->getBoundWireNet(prev) != net)
                    continue;
                // Skip already visited wires
                if (backtrace.count(prev))
                    continue;
                // Apply our custom pip filter
                if (!pip_filter(pip))
                    continue;
                // Add to the queue
                visit.push(prev);
                backtrace[prev] = pip;
                // Check if we are done yet
                if (prev == src)
                    goto done;
            }
            if (false) {
            done:
                break;
            }
        }

        if (backtrace.count(src)) {
            WireId cursor = src;
            std::vector<PipId> pips;
            // Create a list of pips on the routed path
            while (true) {
                PipId pip = backtrace.at(cursor);
                if (pip == PipId())
                    break;
                pips.push_back(pip);
                cursor = ctx->getPipDstWire(pip);
            }
            // Reverse that list
            std::reverse(pips.begin(), pips.end());
            // Bind pips until we hit already-bound routing
            for (PipId pip : pips) {
                WireId dst = ctx->getPipDstWire(pip);
                if (ctx->getBoundWireNet(dst) == net)
                    break;
                ctx->bindPip(pip, net, STRENGTH_LOCKED);
            }
            return true;
        } else {
            if (strict)
                log_error("Failed to route net '%s' from %s to %s using dedicated routing.\n", ctx->nameOf(net),
                          ctx->nameOfWire(src), ctx->nameOfWire(dst));
            return false;
        }
    }

    bool is_relaxed_sink(const PortRef &sink) const
    {
        // Cases where global clocks are driving fabric
        if (sink.cell->type == id_MISTRAL_FF && sink.port != id_CLK)
            return true;
        return false;
    }

    void route_clk_net(NetInfo *net)
    {
        for (auto usr : net->users.enumerate())
            backwards_bfs_route(net, usr.index, 1000000, true,
                                [&](PipId pip) { return (is_relaxed_sink(usr.value) || global_pip_filter(pip)); });
        log_info("    routed net '%s' using global resources\n", ctx->nameOf(net));
    }

    void operator()()
    {
        log_info("Routing globals...\n");
        for (auto &net : ctx->nets) {
            NetInfo *ni = net.second.get();
            CellInfo *drv = ni->driver.cell;
            if (drv == nullptr)
                continue;
            if (drv->type.in(id_MISTRAL_CLKENA, id_MISTRAL_CLKBUF)) {
                route_clk_net(ni);
                continue;
            }
        }
    }
};

void Arch::route_globals()
{
    MistralGlobalRouter router(getCtx());
    router();
}

NEXTPNR_NAMESPACE_END
