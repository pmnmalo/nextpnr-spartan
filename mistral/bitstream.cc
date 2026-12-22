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

#include <cctype>
#include "log.h"
#include "nextpnr.h"
#include "pll_cell.h"
#include "timing.h"
#include "util.h"

NEXTPNR_NAMESPACE_BEGIN
namespace {
struct MistralBitgen
{
    MistralBitgen(Context *ctx) : ctx(ctx), cv(ctx->cyclonev) {};
    Context *ctx;
    CycloneV *cv;

    using rnode_t = CycloneV::rnode_t;
    using pnode_t = CycloneV::pnode_t;
    using pos_t = CycloneV::pos_t;
    using block_type_t = CycloneV::block_type_t;
    using port_type_t = CycloneV::port_type_t;

    rnode_t find_rnode(block_type_t bt, pos_t pos, port_type_t port, int bi = -1, int pi = -1) const
    {
        auto pn1 = CycloneV::pnode(bt, pos, port, bi, pi);
        auto rn1 = cv->pnode_to_rnode(pn1);
        if (rn1)
            return rn1;

        if (bt == CycloneV::GPIO) {
            auto pn2 = cv->p2p_to(pn1);
            if (!pn2) {
                auto pnv = cv->p2p_from(pn1);
                if (!pnv.empty())
                    pn2 = pnv[0];
            }
            auto pn3 = cv->hmc_get_bypass(pn2);
            auto rn2 = cv->pnode_to_rnode(pn3);
            return rn2;
        }

        return 0;
    }

    void options()
    {
        if (!ctx->setting<bool>("compress_rbf", false)) {
            cv->opt_b_set(CycloneV::COMPRESSION_DIS, true);
            cv->opt_r_set(CycloneV::OPT_B, 0xffffff40adffffffULL);
        } else
            cv->opt_r_set(CycloneV::OPT_B, 0xffffff402dffffffULL);
    }

    void write_routing()
    {
        for (auto &net : ctx->nets) {
            NetInfo *ni = net.second.get();
            for (auto &wire : ni->wires) {
                PipId pip = wire.second.pip;
                if (pip == PipId())
                    continue;
                WireId src = ctx->getPipSrcWire(pip), dst = ctx->getPipDstWire(pip);
                // Only write out routes that are entirely in the Mistral domain. Everything else is dealt with
                // specially
                if (src.is_nextpnr_created() || dst.is_nextpnr_created())
                    continue;
                cv->rnode_link(src.node, dst.node);
            }
        }
    }

    // An I/O cell's QSF assignment (WEAK_PULL_UP_RESISTOR, IO_STANDARD, CURRENT_STRENGTH_NEW), as Quartus writes it:
    // upper case, blanks and quotes left out ("3.3-V LVTTL" -> 3.3-VLVTTL); its default when it has none
    static std::string io_setting(const CellInfo *ci, const char *name, const std::string &def, Context *ctx)
    {
        auto found = ci->attrs.find(ctx->id(name));
        if (found == ci->attrs.end())
            return def;
        std::string v;
        for (char c : found->second.as_string())
            if (c != ' ' && c != '"')
                v += std::toupper((unsigned char)c);
        return v;
    }

    // The drive strengths of Mistral's gpio-mux table an output's 3.3 V I/O standard and current strength take
    // (pmnmalo/Silinx#9320), the first the pin's GPIO block takes being set. The table's two variants of the block (its
    // pram's bit 24) name the same bits otherwise: c0300 is 3.3-V LVTTL 16 mA in one, 8 mA in the other, LVCMOS 2 mA in
    // both; 80200 (LVTTL 8 mA) is only in the first, 40100 (LVTTL 4 mA) in both. Empty: not one the table names. (It names
    // the other voltages' strengths too: not taken, since a bank's VCCIO is the board's, 3.3 V on those this is made for.)
    static std::vector<CycloneV::bmux_type_t> drive_strengths(const std::string &standard, const std::string &ma, bool asked)
    {
        if (standard == "3.3-VLVTTL") {
            if (ma == "4MA")
                return {CycloneV::V3P3_LVTTL_4MA};
            if (ma == "8MA")
                return {CycloneV::V3P3_LVTTL_8MA, CycloneV::V3P3_LVTTL_8MA_LVCMOS_2MA};
            if (ma == "16MA")   // (the bits of 16 mA where the block names them so; unasked, the same bits elsewhere)
                return asked ? std::vector<CycloneV::bmux_type_t>{CycloneV::V3P3_LVTTL_16MA_LVCMOS_2MA}
                             : std::vector<CycloneV::bmux_type_t>{CycloneV::V3P3_LVTTL_16MA_LVCMOS_2MA, CycloneV::V3P3_LVTTL_8MA_LVCMOS_2MA};
        }
        if (standard == "3.3-VLVCMOS" && ma == "2MA")
            return {CycloneV::V3P3_LVTTL_16MA_LVCMOS_2MA, CycloneV::V3P3_LVTTL_8MA_LVCMOS_2MA};
        return {};
    }

    void write_io_cell(CellInfo *ci, int x, int y, int bi)
    {
        bool is_output = (ci->type == id_MISTRAL_OB || (ci->type == id_MISTRAL_IO && ci->getPort(id_OE) != nullptr));
        auto pos = CycloneV::xy2pos(x, y);
        // (the weak pull-up, a plain bit of each pin, pmnmalo/Silinx#9320)
        std::string pull = io_setting(ci, "WEAK_PULL_UP_RESISTOR", "OFF", ctx);
        if (pull != "ON" && pull != "OFF")
            log_error("IO '%s': WEAK_PULL_UP_RESISTOR is ON or OFF, not '%s'.\n", ctx->nameOf(ci), pull.c_str());
        cv->bmux_b_set(CycloneV::GPIO, pos, CycloneV::USE_WEAK_PULLUP, bi, pull == "ON");
        std::string standard = io_setting(ci, "IO_STANDARD", "3.3-VLVTTL", ctx);
        if (standard != "3.3-VLVTTL" && standard != "3.3-VLVCMOS")
            log_warning("IO '%s': IO_STANDARD '%s' is not applied: the pin is built as 3.3-V LVTTL (3.3-V LVTTL and "
                        "3.3-V LVCMOS only are taken).\n",
                        ctx->nameOf(ci), standard.c_str());
        if (is_output) {
            bool lvcmos = standard == "3.3-VLVCMOS";
            std::string def = lvcmos ? "2MA" : "16MA", ma = io_setting(ci, "CURRENT_STRENGTH_NEW", def, ctx);
            bool asked = ci->attrs.count(ctx->id("CURRENT_STRENGTH_NEW")) != 0;
            auto wanted = drive_strengths(lvcmos ? standard : "3.3-VLVTTL", ma, asked);
            bool set = false;
            for (auto s : wanted)
                if ((set = cv->bmux_m_set(CycloneV::GPIO, pos, CycloneV::DRIVE_STRENGTH, bi, s)))
                    break;
            if (!set) {
                log_warning("IO '%s': CURRENT_STRENGTH_NEW %s of %s is not applied: %s; the pin drives as 3.3-V LVTTL at "
                            "its default strength.\n",
                            ctx->nameOf(ci), ma.c_str(), lvcmos ? "3.3-V LVCMOS" : "3.3-V LVTTL",
                            wanted.empty() ? "Mistral's table names no such drive strength" : "this pin's I/O block has none");
                for (auto s : drive_strengths("3.3-VLVTTL", "16MA", false))
                    if ((set = cv->bmux_m_set(CycloneV::GPIO, pos, CycloneV::DRIVE_STRENGTH, bi, s)))
                        break;
                if (!set)
                    log_error("IO '%s': no 3.3-V LVTTL drive strength in its I/O block's table.\n", ctx->nameOf(ci));
            }
            cv->bmux_m_set(CycloneV::GPIO, pos, CycloneV::IOCSR_STD, bi, CycloneV::DIS);

            // Output gpios must also bypass things in the associated dqs
            auto dqs = cv->p2p_to(CycloneV::pnode(CycloneV::GPIO, pos, CycloneV::PNONE, bi, -1));
            if (dqs) {
                cv->bmux_m_set(CycloneV::DQS16, CycloneV::pn2p(dqs), CycloneV::INPUT_REG4_SEL, CycloneV::pn2bi(dqs),
                               CycloneV::SEL_LOCKED_DPA);
                cv->bmux_r_set(CycloneV::DQS16, CycloneV::pn2p(dqs), CycloneV::RB_T9_SEL_EREG_CFF_DELAY,
                               CycloneV::pn2bi(dqs), 0x1f);
            }
        }
        // There seem to be two mirrored OEIN inversion bits for constant OE for inputs/outputs. This might be to
        // prevent a single bitflip from turning inputs to outputs and messing up other devices on the boards, notably
        // ECP5 does similar. OEIN.0 inverted for outputs; OEIN.1 for inputs
        cv->inv_set(find_rnode(CycloneV::GPIO, pos, CycloneV::OEIN, bi, 0), is_output);
        cv->inv_set(find_rnode(CycloneV::GPIO, pos, CycloneV::OEIN, bi, 1), !is_output);
    }

    void write_clkbuf_cell(CellInfo *ci, int x, int y, int bi)
    {
        auto pos = CycloneV::xy2pos(x, y);
        // lanes 4..7: the vertical clock muxes' (CMUXVG), a PLL's only
        const CycloneV::block_type_t cmux = bi >= 4 ? CycloneV::CMUXVG : CycloneV::CMUXHG;
        if (bi >= 4)
            bi -= 4;
        // general routing (0x1b), or the PLL counter's PLLIN its input comes from
        int select = 0x1b;
        auto net = ci->getPort(id_A);
        auto input = ctx->getBelPinWire(ci->bel, id_A);
        if (net && net->wires.count(input) && ctx->pll_clock_select.count(net->wires.at(input).pip))
            select = ctx->pll_clock_select.at(net->wires.at(input).pip);
        NPNR_ASSERT(cv->bmux_r_set(cmux, pos, CycloneV::INPUT_SEL, bi, select));
        cv->bmux_m_set(cmux, pos, CycloneV::TESTSYN_ENOUT_SELECT, bi, CycloneV::PRE_SYNENB);
    }

    // An FPLL's settings (ported from DeanoC/nextpnr's FPLL writer): the counters, M and N, the fractional word, the
    // loop filter and the charge pump as the solver chose them (pll_solver.h), and the settings Quartus Prime 17.0.2
    // writes with them
    void write_pll_cell(CellInfo *ci, int x, int y)
    {
        using namespace mistral_pll_solver;
        auto pos = CycloneV::xy2pos(x, y);
        auto raw = [&](CycloneV::bmux_type_t mux, uint64_t value, int index = 0) {
            NPNR_ASSERT(cv->bmux_r_set(CycloneV::FPLL, pos, mux, index, value));
        };
        auto flag = [&](CycloneV::bmux_type_t mux, bool value, int index = 0) {
            NPNR_ASSERT(cv->bmux_b_set(CycloneV::FPLL, pos, mux, index, value));
        };
        auto ref = ci->getPort(id_refclk);
        auto pip = ref->wires.at(ctx->getBelPinWire(ci->bel, id_refclk)).pip;
        raw(CycloneV::CLKIN_0_SRC, ctx->pll_ref_select.at(pip));
        // the packer checked the request, and the solver is deterministic
        MistralPllRequest req;
        NPNR_ASSERT(mistral_pll_parse(ctx, ci, req).empty());
        Result solved = solve(req.ref_hz, req.fractional, req.outputs);
        NPNR_ASSERT(solved.solution);
        const Solution &sol = *solved.solution;
        std::vector<int> counters;
        {
            std::string list = str_or_default(ci->attrs, ctx->id("MISTRAL_PLL_COUNTERS"), "");
            size_t start = 0;
            while (start < list.size()) {
                size_t comma = list.find(',', start);
                counters.push_back(std::stoi(list.substr(start, comma - start)));
                start = comma == std::string::npos ? list.size() : comma + 1;
            }
        }
        NPNR_ASSERT(int(counters.size()) == req.clocks);
        static const std::array<CycloneV::bmux_type_t, 9> cout_en{
                CycloneV::C0_COUT_EN, CycloneV::C1_COUT_EN, CycloneV::C2_COUT_EN, CycloneV::C3_COUT_EN,
                CycloneV::C4_COUT_EN, CycloneV::C5_COUT_EN, CycloneV::C6_COUT_EN, CycloneV::C7_COUT_EN,
                CycloneV::C8_COUT_EN};
        bool upper_counter = false;
        for (int i = 0; i < req.clocks; ++i) {
            const CounterSetting &cs = sol.outputs[i];
            int counter = counters[i];
            upper_counter |= counter >= 4;
            raw(CycloneV::DPRIO0_CNT_HI_DIV, cs.high & 0xff, counter);
            raw(CycloneV::DPRIO0_CNT_LO_DIV, cs.low & 0xff, counter);
            flag(CycloneV::DPRIO0_CNT_ODD_DIV_EVEN_DUTY_EN, cs.odd, counter);
            if (cs.bypass)
                flag(CycloneV::BYPASS_EN, true, counter);
            if (cs.preset != 1 || cs.phase_mux != 0) {
                raw(CycloneV::CNT_PRESET, cs.preset, counter);
                raw(CycloneV::CNT_PH_MUX_PRESET, cs.phase_mux, counter);
            }
            raw(CycloneV::CNT_IN_SRC, 0, counter);
            flag(cout_en[counter], true);
        }
        raw(CycloneV::M_CNT_HI_DIV_SETTING, (sol.m + 1) / 2);
        raw(CycloneV::M_CNT_LO_DIV_SETTING, sol.m / 2);
        if (sol.m_odd)
            flag(CycloneV::M_CNT_ODD_DIV_DUTY_EN, true);
        if (sol.n_bypass) {
            flag(CycloneV::N_CNT_BYPASS_EN, true);
            raw(CycloneV::N_CNT_HI_DIV_SETTING, 0);
            raw(CycloneV::N_CNT_LO_DIV_SETTING, 0);
        } else {
            // N has no duty-cycle correction, an odd N's included
            raw(CycloneV::N_CNT_HI_DIV_SETTING, (sol.n + 1) / 2);
            raw(CycloneV::N_CNT_LO_DIV_SETTING, sol.n / 2);
        }
        if (sol.fractional)
            raw(CycloneV::DSM_OUT_SEL, 1);
        raw(CycloneV::M_CNT_LO_PRESET_SETTING, sol.m_low_preset);
        raw(CycloneV::M_CNT_PH_MUX_PRESET_SETTING, sol.m_phase_preset);
        raw(CycloneV::FBCLK_MUX_2, 1);
        raw(CycloneV::VCO_DIV, sol.vco_div_setting);
        raw(CycloneV::TCLK_SEL, 0);
        raw(CycloneV::BWCTRL, sol.bwctrl);
        raw(CycloneV::CP_CURRENT, sol.cp_current);
        raw(CycloneV::FRACTIONAL_DIVISION_SETTING, sol.k);
        raw(CycloneV::LOCK_FILTER_CFG_SETTING, 0x19);
        raw(CycloneV::UNLOCK_FILTER_CFG_SETTING, 2);
        flag(CycloneV::CTRL_OVERRIDE_SETTING, false);
        flag(CycloneV::NREVERT_INVERT, true);
        // Quartus enables the VCO's phase 0 only when a counter of C4..C8 is used
        if (upper_counter)
            flag(CycloneV::VCO0PH_EN, true);
        for (auto mux : {CycloneV::VCO_PH0_EN, CycloneV::VCO_PH1_EN, CycloneV::VCO_PH2_EN, CycloneV::VCO_PH3_EN,
                         CycloneV::VCO_PH4_EN, CycloneV::VCO_PH5_EN, CycloneV::VCO_PH6_EN, CycloneV::VCO_PH7_EN})
            flag(mux, true);
        flag(CycloneV::FPLL_ENABLE, true);
        // an active-high rst from the fabric: the routing's default bit; none (tied low): inverted, held inactive
        NPNR_ASSERT(cv->inv_set(find_rnode(CycloneV::FPLL, pos, CycloneV::NRESET0), ci->getPort(id_rst) == nullptr));
        // Quartus powers down the unused auxiliary bandgap at the die's top left FPLL, (0, 73) on the sx120f and (0, 37)
        // on the e50f, whenever a PLL is used, that one's included: without it the PLL never locked on a board
        // (DeanoC/nextpnr's mistral/tests/pll/README.md, on the sx120f)
        int top = -1;
        for (auto p : cv->fpll_get_pos())
            if (CycloneV::pos2x(p) == 0)
                top = std::max(top, int(CycloneV::pos2y(p)));
        NPNR_ASSERT(top >= 0);
        NPNR_ASSERT(cv->bmux_b_set(CycloneV::FPLL, CycloneV::xy2pos(0, top), CycloneV::PL_AUX_BG_POWERDOWN, 0, true));
    }

    void write_m10k_cell(CellInfo *ci, int x, int y, int bi)
    {
        auto pos = CycloneV::xy2pos(x, y);

        // Notes:
        // DATA_FLOW_THRU is probably transparent reads.

        auto dbits = ci->params.at(id_CFG_DBITS).as_int64();

        cv->bmux_b_set(CycloneV::M10K, pos, CycloneV::A_DATA_FLOW_THRU, bi, 1);
        cv->bmux_n_set(CycloneV::M10K, pos, CycloneV::A_DATA_WIDTH, bi, dbits);
        cv->bmux_m_set(CycloneV::M10K, pos, CycloneV::A_FAST_WRITE, bi, dbits == 40 ? CycloneV::SLOW : CycloneV::FAST);
        cv->bmux_m_set(CycloneV::M10K, pos, CycloneV::A_OUTPUT_SEL, bi, CycloneV::ASYNC);
        cv->bmux_r_set(CycloneV::M10K, pos, CycloneV::A_SA_WREN_DELAY, bi, 1);
        cv->bmux_r_set(CycloneV::M10K, pos, CycloneV::A_SAEN_DELAY, bi, 2);
        cv->bmux_r_set(CycloneV::M10K, pos, CycloneV::A_WL_DELAY, bi, 2);
        cv->bmux_r_set(CycloneV::M10K, pos, CycloneV::A_WR_TIMER_PULSE, bi, 0x0b);

        cv->bmux_b_set(CycloneV::M10K, pos, CycloneV::B_DATA_FLOW_THRU, bi, 1);
        cv->bmux_n_set(CycloneV::M10K, pos, CycloneV::B_DATA_WIDTH, bi, dbits);
        cv->bmux_m_set(CycloneV::M10K, pos, CycloneV::B_FAST_WRITE, bi, dbits == 40 ? CycloneV::SLOW : CycloneV::FAST);
        cv->bmux_m_set(CycloneV::M10K, pos, CycloneV::B_OUTPUT_SEL, bi, CycloneV::ASYNC);
        cv->bmux_r_set(CycloneV::M10K, pos, CycloneV::B_SA_WREN_DELAY, bi, 1);
        cv->bmux_r_set(CycloneV::M10K, pos, CycloneV::B_SAEN_DELAY, bi, 2);
        cv->bmux_r_set(CycloneV::M10K, pos, CycloneV::B_WL_DELAY, bi, 2);
        cv->bmux_r_set(CycloneV::M10K, pos, CycloneV::B_WR_TIMER_PULSE, bi, 0x0b);

        cv->bmux_n_set(CycloneV::M10K, pos, CycloneV::TOP_CLK_SEL, bi, 1);
        cv->bmux_b_set(CycloneV::M10K, pos, CycloneV::TOP_W_INV, bi, dbits != 40);
        cv->bmux_n_set(CycloneV::M10K, pos, CycloneV::TOP_W_SEL, bi, dbits != 40);
        cv->bmux_b_set(CycloneV::M10K, pos, CycloneV::BOT_CLK_INV, bi, dbits != 40);
        cv->bmux_n_set(CycloneV::M10K, pos, CycloneV::BOT_W_SEL, bi, dbits != 40);

        cv->bmux_b_set(CycloneV::M10K, pos, CycloneV::TRUE_DUAL_PORT, bi, 0);

        cv->bmux_b_set(CycloneV::M10K, pos, CycloneV::DISABLE_UNUSED, bi, 0);

        auto permute_init = [](int64_t init) -> int64_t {
            const int permutation[40] = {0, 20, 10, 30, 1, 21, 11, 31, 2, 22, 12, 32, 3, 23, 13, 33, 4, 24, 14, 34,
                                         5, 25, 15, 35, 6, 26, 16, 36, 7, 27, 17, 37, 8, 28, 18, 38, 9, 29, 19, 39};

            int64_t output = 0;
            for (int bit = 0; bit < 40; bit++)
                output |= ((init >> permutation[bit]) & 1) << bit;
            return ~output; // RAM init is inverted.
        };

        Property init;
        if (ci->params.count(id_INIT) == 0) {
            init = Property{0, 10240};
        } else {
            init = ci->params.at(id_INIT);
        }
        for (int bi = 0; bi < 256; bi++)
            cv->bmux_r_set(CycloneV::M10K, pos, CycloneV::RAM, bi, permute_init(init.extract(bi * 40, 40).as_int64()));
    }

    void write_cells()
    {
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            Loc loc = ctx->getBelLocation(ci->bel);
            int bi = ctx->bel_data(ci->bel).block_index;
            if (ctx->is_io_cell(ci->type))
                write_io_cell(ci, loc.x, loc.y, bi);
            else if (ctx->is_clkbuf_cell(ci->type))
                write_clkbuf_cell(ci, loc.x, loc.y, bi);
            else if (ci->type == id_altera_pll)
                write_pll_cell(ci, loc.x, loc.y);
            else if (ci->type == id_MISTRAL_M10K)
                write_m10k_cell(ci, loc.x, loc.y, bi);
        }
    }

    bool write_alm(uint32_t lab, uint8_t alm)
    {
        auto &alm_data = ctx->labs.at(lab).alms.at(alm);
        auto block_type = ctx->labs.at(lab).is_mlab ? CycloneV::MLAB : CycloneV::LAB;

        std::array<CellInfo *, 2> luts{ctx->getBoundBelCell(alm_data.lut_bels[0]),
                                       ctx->getBoundBelCell(alm_data.lut_bels[1])};
        std::array<CellInfo *, 4> ffs{
                ctx->getBoundBelCell(alm_data.ff_bels[0]), ctx->getBoundBelCell(alm_data.ff_bels[1]),
                ctx->getBoundBelCell(alm_data.ff_bels[2]), ctx->getBoundBelCell(alm_data.ff_bels[3])};
        // Skip empty ALMs
        if (std::all_of(luts.begin(), luts.end(), [](CellInfo *c) { return !c; }) &&
            std::all_of(ffs.begin(), ffs.end(), [](CellInfo *c) { return !c; }))
            return false;

        bool is_lutram =
                (luts[0] && luts[0]->combInfo.mlab_group != -1) || (luts[1] && luts[1]->combInfo.mlab_group != -1);

        auto pos = alm_data.lut_bels[0].pos;
        if (is_lutram) {
            for (int i = 0; i < 10; i++) {
                // Many MLAB settings apply to the whole LAB, not just the ALM
                cv->bmux_m_set(block_type, pos, CycloneV::TMODE, i, CycloneV::RAM);
                cv->bmux_m_set(block_type, pos, CycloneV::BMODE, i, CycloneV::RAM);
                cv->bmux_n_set(block_type, pos, CycloneV::T_FEEDBACK_SEL, i, 1);
            }
            cv->bmux_r_set(block_type, pos, CycloneV::LUT_MASK, alm, 0xFFFFFFFFFFFFFFFFULL); // TODO: LUTRAM init
            cv->bmux_b_set(block_type, pos, CycloneV::BPKREG1, alm, true);
            cv->bmux_b_set(block_type, pos, CycloneV::TPKREG0, alm, true);
            cv->bmux_m_set(block_type, pos, CycloneV::MCRG_VOLTAGE, 0, CycloneV::VCCL);
            cv->bmux_b_set(block_type, pos, CycloneV::RAM_DIS, 0, false);
            cv->bmux_b_set(block_type, pos, CycloneV::WRITE_EN, 0, true);
            cv->bmux_n_set(block_type, pos, CycloneV::WRITE_PULSE_LENGTH, 0, 650); // picoseconds, presumably
            // TODO: understand how these enables really work
            cv->bmux_b_set(block_type, pos, CycloneV::EN2_EN, 0, false);
            cv->bmux_b_set(block_type, pos, CycloneV::SCLR_DIS, 0, true);
        } else {
            // Combinational mode - TODO: flop feedback and more modes...
            cv->bmux_m_set(block_type, pos, CycloneV::TMODE, alm, alm_data.l6_mode ? CycloneV::C_E : CycloneV::E_0);
            cv->bmux_m_set(block_type, pos, CycloneV::BMODE, alm, alm_data.l6_mode ? CycloneV::D_E : CycloneV::E_1);
            // LUT function
            cv->bmux_r_set(block_type, pos, CycloneV::LUT_MASK, alm, ctx->compute_lut_mask(lab, alm));
        }
        // DFF/LUT output selection
        const std::array<CycloneV::bmux_type_t, 6> mux_settings{CycloneV::TDFF0, CycloneV::TDFF1, CycloneV::TDFF1L,
                                                                CycloneV::BDFF0, CycloneV::BDFF1, CycloneV::BDFF1L};
        const std::array<CycloneV::port_type_t, 6> mux_port{CycloneV::FFT0, CycloneV::FFT1, CycloneV::FFT1L,
                                                            CycloneV::FFB0, CycloneV::FFB1, CycloneV::FFB1L};
        for (int i = 0; i < 6; i++) {
            if (ctx->wires_connected(alm_data.comb_out[i / 3], ctx->get_port(block_type, CycloneV::pos2x(pos),
                                                                             CycloneV::pos2y(pos), alm, mux_port[i])))
                cv->bmux_m_set(block_type, pos, mux_settings[i], alm, CycloneV::NLUT);
        }

        bool is_carry = (luts[0] && luts[0]->combInfo.is_carry) || (luts[1] && luts[1]->combInfo.is_carry);
        if (is_carry)
            cv->bmux_m_set(block_type, pos, CycloneV::ARITH_SEL, alm, CycloneV::ADDER);
        // The carry in/out enable bits
        if (is_carry && alm == 0 && !luts[0]->combInfo.carry_start)
            cv->bmux_b_set(block_type, pos, CycloneV::TTO_DIS, 0, true);
        if (is_carry && alm == 5)
            cv->bmux_b_set(block_type, pos, CycloneV::BTO_DIS, 0, true);
        // Flipflop configuration
        const std::array<CycloneV::bmux_type_t, 2> ef_sel{CycloneV::TEF_SEL, CycloneV::BEF_SEL};
        // This isn't a typo; the *PKREG* bits really are mirrored.
        const std::array<CycloneV::bmux_type_t, 4> pkreg{CycloneV::TPKREG1, CycloneV::TPKREG0, CycloneV::BPKREG1,
                                                         CycloneV::BPKREG0};

        const std::array<CycloneV::bmux_type_t, 2> clk_sel{CycloneV::TCLK_SEL, CycloneV::BCLK_SEL},
                clr_sel{CycloneV::TCLR_SEL, CycloneV::BCLR_SEL}, sclr_dis{CycloneV::TSCLR_DIS, CycloneV::BSCLR_DIS},
                sload_en{CycloneV::TSLOAD_EN, CycloneV::BSLOAD_EN};

        const std::array<CycloneV::bmux_type_t, 3> clk_choice{CycloneV::CLK0, CycloneV::CLK1, CycloneV::CLK2};

        const std::array<CycloneV::bmux_type_t, 3> clk_inv{CycloneV::CLK0_INV, CycloneV::CLK1_INV, CycloneV::CLK2_INV},
                en_en{CycloneV::EN0_EN, CycloneV::EN1_EN, CycloneV::EN2_EN},
                en_ninv{CycloneV::EN0_NINV, CycloneV::EN1_NINV, CycloneV::EN2_NINV};
        const std::array<CycloneV::bmux_type_t, 2> aclr_inv{CycloneV::ACLR0_INV, CycloneV::ACLR1_INV};

        for (int i = 0; i < 2; i++) {
            // EF selection mux
            if (ctx->wires_connected(ctx->getBelPinWire(alm_data.lut_bels[i], i ? id_F0 : id_F1), alm_data.sel_ef[i]))
                cv->bmux_m_set(block_type, pos, ef_sel[i], alm, CycloneV::bmux_type_t::F);
        }

        for (int i = 0; i < 4; i++) {
            CellInfo *ff = ffs[i];
            if (!ff)
                continue;
            // PKREG (input selection)
            if (ctx->wires_connected(alm_data.sel_ef[i / 2], alm_data.ff_in[i]))
                cv->bmux_b_set(block_type, pos, pkreg[i], alm, true);
            // Control set
            // CLK+ENA
            int ce_idx = alm_data.clk_ena_idx[i / 2];
            cv->bmux_m_set(block_type, pos, clk_sel[i / 2], alm, clk_choice[ce_idx]);
            if (ff->ffInfo.ctrlset.clk.inverted)
                cv->bmux_b_set(block_type, pos, clk_inv[ce_idx], 0, true);
            if (ff->getPort(id_ENA) != nullptr) { // not using ffInfo.ctrlset, this has a fake net always to
                                                  // ensure different constants don't collide
                cv->bmux_b_set(block_type, pos, en_en[ce_idx], 0, true);
                cv->bmux_b_set(block_type, pos, en_ninv[ce_idx], 0, ff->ffInfo.ctrlset.ena.inverted);
            } else {
                cv->bmux_b_set(block_type, pos, en_en[ce_idx], 0, false);
            }
            // ACLR
            int aclr_idx = alm_data.aclr_idx[i / 2];
            cv->bmux_b_set(block_type, pos, clr_sel[i / 2], alm, aclr_idx == 1);
            if (ff->ffInfo.ctrlset.aclr.inverted)
                cv->bmux_b_set(block_type, pos, aclr_inv[aclr_idx], 0, true);
            // SCLR
            if (ff->ffInfo.ctrlset.sclr.net != nullptr) {
                cv->bmux_b_set(block_type, pos, CycloneV::SCLR_INV, 0, ff->ffInfo.ctrlset.sclr.inverted);
                cv->bmux_b_set(block_type, pos, CycloneV::SCLR_DIS, 0, false);
            } else {
                cv->bmux_b_set(block_type, pos, sclr_dis[i / 2], alm, true);
            }
            // SLOAD
            if (ff->ffInfo.ctrlset.sload.net != nullptr) {
                cv->bmux_b_set(block_type, pos, sload_en[i / 2], alm, true);
                if (ff->ffInfo.ctrlset.sload.net->name == ctx->id("$PACKER_GND_NET")) {
                    // force-disabled LOAD (see workaround in assign_ff_info)
                    cv->bmux_b_set(block_type, pos, CycloneV::SLOAD_EN, 0, false);
                }
                cv->bmux_b_set(block_type, pos, CycloneV::SLOAD_INV, 0, ff->ffInfo.ctrlset.sload.inverted);
            }
        }
        if (is_lutram) {
            for (int i = 0; i < 2; i++) {
                CellInfo *lut = luts[i];
                if (!lut || lut->combInfo.mlab_group == -1)
                    continue;
                int ce_idx = alm_data.clk_ena_idx[1];
                cv->bmux_m_set(block_type, pos, clk_sel[1], alm, clk_choice[ce_idx]);
                if (lut->combInfo.wclk.inverted)
                    cv->bmux_b_set(block_type, pos, clk_inv[ce_idx], 0, true);
                if (lut->getPort(id_A1EN) != nullptr) {
                    cv->bmux_b_set(block_type, pos, en_en[ce_idx], 0, true);
                    cv->bmux_b_set(block_type, pos, en_ninv[ce_idx], 0, lut->combInfo.we.inverted);
                } else {
                    cv->bmux_b_set(block_type, pos, en_en[ce_idx], 0, false);
                }
                // TODO: understand what these are doing
                cv->bmux_b_set(block_type, pos, sclr_dis[0], alm, true);
                cv->bmux_b_set(block_type, pos, sclr_dis[1], alm, true);
            }
        }
        return true;
    }

    void write_ff_routing(uint32_t lab)
    {
        auto &lab_data = ctx->labs.at(lab);
        auto pos = lab_data.alms.at(0).lut_bels[0].pos;
        auto block_type = ctx->labs.at(lab).is_mlab ? CycloneV::MLAB : CycloneV::LAB;

        const std::array<CycloneV::bmux_type_t, 2> aclr_inp{CycloneV::ACLR0_SEL, CycloneV::ACLR1_SEL};
        for (int i = 0; i < 2; i++) {
            // Quartus seems to set unused ACLRs to ACLR0
            if (lab_data.aclr_used[i])
                cv->bmux_m_set(block_type, pos, aclr_inp[i], 0, (i == 1) ? CycloneV::DIN2 : CycloneV::DIN3);
            else if (i == 0)
                cv->bmux_m_set(block_type, pos, aclr_inp[i], 0, CycloneV::ACLR0);
        }
        for (int i = 0; i < 3; i++) {
            // Check for fabric->clock routing
            if (ctx->wires_connected(
                        ctx->get_port(block_type, CycloneV::pos2x(pos), CycloneV::pos2y(pos), -1, CycloneV::DATAIN, 0),
                        lab_data.clk_wires[i]))
                cv->bmux_m_set(block_type, pos, CycloneV::CLKA_SEL, 0, CycloneV::DIN0);
        }
    }

    void write_labs()
    {
        for (size_t lab = 0; lab < ctx->labs.size(); lab++) {
            bool used = false;
            for (uint8_t alm = 0; alm < 10; alm++)
                used |= write_alm(lab, alm);
            if (used)
                write_ff_routing(lab);
        }
    }

    void run()
    {
        cv->clear();
        options();
        write_routing();
        write_cells();
        write_labs();
        ctx->bitstream_configured = true;
    }
};
} // namespace

void Arch::build_bitstream()
{
    MistralBitgen gen(getCtx());
    gen.run();

    // This is a hack to run timing analysis yet again after the bitstream is
    // configured in Mistral, because the analogue simulator won't work until
    // it has a bitstream in the library.
    //
    // A better solution would be to move a lot of this bitstream code to
    // {un,}bind{Bel, Pip} and friends, but we're not there yet.
    log_info("Running signoff timing analysis...\n");

    timing_analysis(getCtx(), true, true, true, true, true);
}

NEXTPNR_NAMESPACE_END
