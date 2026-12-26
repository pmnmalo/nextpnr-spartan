# Changelog of @silinx/nextpnr-himbaechel-spartan6

Each version is the fork's tag `spartan6-v<version>`, its GitHub release (the package and the chip databases) and its
npm package. A version's changes are written here before it is tagged. Before 1.0.0 a minor version may change the
interface the [README](README.md) describes.

## 0.8.0

- Tri-state and bidirectional pads (pmnmalo/Silinx#10755), as an I²C bus's SDA: they stopped with "Failed to route arc" on
  every pad, for the switches to a pad's T were not in the chip databases. They are now, with ISE's bits, and an OLOGIC2 takes
  a pad's data (D1 -> OQ) and its enable (T1 -> TQ), two nets.
- The delays of Silinx's timing model as it is now, among them the wires to and from the pads by the device's edge and the
  wires to a pad's T (pmnmalo/Silinx#10781, pmnmalo/Silinx#10755), fitted to ISE's. `SILINX_REF` moves to Silinx's main at
  ca81df43 (was abcec7e9). An ordinary design may be placed and routed otherwise: Silinx's 12 examples on the four Spartan-6
  boards keep their size, their periods 0.6 % shorter on average (from 8.4 % shorter to 5.5 % longer).
- Shift registers of 64 bits or more (pmnmalo/Silinx#11082): they stopped with "Timing analysis failed due to combinational
  loops". An SRLC32E's last stage, on DMUX (MC31), was timed as the slice's bypass DX passed through, a loop where DMUX goes
  to DX, the next SRLC32E's data. It comes after the clock now, and an SRLC32E's data on the bypass before it. A design with
  no SRLC32E is packed, placed and routed as before. Tests: `srl_32_xc6slx16.json`, `srl_64`, `srl_96`, `srl_128`.
- Tests: `pad_bidir_xc6slx16.json`, `_xc6slx45` and `_xc6slx9` (`tests/pads.txt`), both pads of an I/O tile of each kind. The
  test netlists' frequencies in WebAssembly: blinky 183.42 MHz (was 169.52), blinky_placed 176.49 (171.67), stopwatch 102.43
  (101.21), stopwatch_free 102.03 (98.87), bscan 173.22 (179.86), blinky_pad_routed 149.10 (177.90: by seed, 149 to 182 now
  and 161 to 178 before).

## 0.7.2

- A CARRY4's slice whose storage element is a gate (AND2L) for a stage's sum beside its carry out: every other stage
  whose carry out leaves the slice and whose sum has a load, a flip-flop's D only too, a gate as well, the carry out by
  the multiplexed output (pmnmalo/Silinx#7985). Before, that stage's flip-flop could not be in the slice (the gate takes
  its control), so its sum and its carry out both needed the multiplexed output and the packing stopped ("its pin CMUX
  carries two nets"), as on Silinx's selftest-fpga example, a counter's CO<2> taken by ABC's LUTs. Silinx's Map does the
  same (fpga/s6/pack.js); tests/pack.txt packs the example.

## 0.7.1

- A MUXF7's and a MUXF8's inputs on the LUTs ISE's map puts them on (pmnmalo/Silinx#7491, reported in
  pmnmalo/Silinx#7148): a MUXF7's I1 (select 1) on the lower LUT (A or C) and its I0 on the upper (B or D), a MUXF8's I1
  on F7AMUX and its I0 on F7BMUX, as ISE puts a RAM128X1S's and a RAM256X1S's halves. The packer had the opposite order,
  which inverted every F7 / F8 select in a design ISE's DRC still passed; Silinx's Map takes the same order, and
  Silinx's check of the two Maps' sites needs both alike.

## 0.7.0

- The XC6SLX9's TQG144 package (the EDGE Spartan 6's part; pmnmalo/Silinx#7364), in `chipdb-xc6slx9` beside its CSG324:
  the generator's `--package` adds another description of the same die's bonded pads at their sites
  (`xc6slx9tqg144-3.json.gz`, its 102 pads; a description of another die refused), and `HIMBAECHEL_SPARTAN6_DEVICES`
  takes `device:package+package` (`xc6slx9:csg324+tqg144`). `--device xc6slx9tqg144-3` (or `-2`) loads it. `SILINX_REF`
  moves to Silinx's main at abcec7e9 (pmnmalo/Silinx#7378 merged, was 6c4ac55d), with the TQG144's description and the switches its ISE routings use that no database had
  (`bitdb/s6/s6-pips-flow.json`: the clock's global line 7, the left terminators', the I/O logic's), which are no longer
  left out.
- Tests: `tests/pnr_traffic_xc6slx9tqg144.json` (`tests/pads.txt`), Silinx's traffic example on the EDGE's pads (its
  clock on P84): packed, placed and routed with no warning, natively and in WebAssembly. The new pin's switches leave out
  603 fewer PIPs of the XC6SLX16 (48 931, was 49 534), which the XC6SLX16's tests route through: blinky 169.52 MHz in
  WebAssembly (was 184.67), blinky_pad_routed (its placement fixed) 177.90 (was 176.99), natively 149.03, its floor
  15 % below it, 127 MHz (was 152).

## 0.6.0

- The XC6SLX9's chip database (`chipdb-xc6slx9`, the Numato Mimas V2's part; pmnmalo/Silinx#7066): its device graph
  (`xc6slx9csg324-3.json.gz`), its unknown PIPs and its delay model from Silinx's main at 6c4ac55d (`SILINX_REF`, was
  da1fcdc5), which has the XC6SLX9's description and bit databases measured with ISE. It leaves out 42 069 of its
  3 936 897 PIPs. `devices` names it; `--device xc6slx9csg324-3` (and `-2`, still timed by the -3 grade's delay model
  until Silinx has the -2 grade's) loads it. The new pin also brings Silinx's device graphs, bit database and delay model
  as they are on that commit for the other two parts: the PIPs Silinx measured for the XC6SLX9 that every part shares
  (the right I/O tiles' ILOGIC2 clock, a right HCLK row's GCLK12: its `bitdb/s6/s6-pips-flow.json`) are no longer left
  out, 317 more on the XC6SLX16 (49 534 left out, was 49 851). `tests/blinky_pad_routed.json`, whose placement is
  fixed, is routed through them: 176.99 MHz in WebAssembly (was 178.57).
- Tests: `tests/pnr_traffic_xc6slx9.json` (`tests/pads.txt`), Silinx's traffic example on the Mimas V2's pads: packed,
  placed and routed with no warning, natively and in WebAssembly.

## 0.5.4

- The chip databases are built from Silinx's main at da1fcdc5 (`SILINX_REF`, was b47c9ca0, pmnmalo/Silinx#3349). Silinx's
  bit database now knows every PIP of the XC6SLX45's 32 switch boxes beside the die's hole (INT_TERM, INT_TERM_BRK: their
  `INT_TERM_LOGICIN_Bk`, `INT_TERM_LOGICOUTk`, `INT_TERM_CLKk` and `INT_TERM_SRk` wires are the INT switch box's), checked
  byte for byte against ISE's bitgen (pmnmalo/Silinx#6198). The XC6SLX45's chip database leaves out 84 035 PIPs instead
  of 156 227: 2256 more in each of those tiles may be routed, so the slices next to the hole take inputs from and drive
  the general interconnect through them. The new pin also brings Silinx's device graphs, bit database and delay model as
  they are on that commit.

## 0.5.3

- Router 2's bounding box of an arc goes round a part of the die that no general wire crosses (`crossings.cc`,
  `getRouteBoundingBox`; pmnmalo/Silinx#6061). The XC6SLX45 has such a hole, the area of the LX45T's GTPs and PCIe
  block: in its rows 0 to 35, no general wire crosses its columns 25 to 34, only the clock rows' HCLK wires. If an arc
  from one side to the other kept a box in those rows, its only way across was a global clock line through a BUFH's
  route-through, and two such arcs fought over it. On Silinx's 64-output shift register (seed 4: q<0> and q<1> on A2 and C4,
  driven from X62Y19), 11 wires stayed overused for 42 iterations, each arc exploring 140 000 wires: 60 to 100 s, against
  under 1 s on the other seeds. The box now reaches the nearest rows where a general wire crosses (row 36): 2 iterations.
  The same design with router 2's margin widened by hand (router2/bbMargin/y 20) routed in 2.3 s. A node crosses a
  boundary only in a row (column) where it has tiles on both sides: a hole's edge joins stubs in other rows to a wire
  past it. A box is not widened where router 2's margin already reaches a crossing: of 20 000 random boxes, none on
  the XC6SLX16 changes, and on the XC6SLX45 only those across its two holes (X20 to X38 and X53 to X71, from row 2).
- Tests: `tests/hole_xc6slx45.json`, that placement, and `tests/hole10_xc6slx45.json`, seed 10's (the same two nets, 92 s),
  each with `router2/maxIter` 5 in its settings, in the new
  `tests/routes.txt` (placed designs, routed only, no warning), which 0.5.2 fails ("did not converge in 5 iterations");
  `ci/build-and-test.sh` and `ci/test-wasm.mjs` route them.

## 0.5.2

- The packer puts no 5FF on a position whose multiplexed output (AMUX … DMUX) its logic needs: the carry's sum or carry
  out, an F7 / F8, an O5 leaving the slice (`pack.cc` mux_needed, Silinx's Map's rule of pmnmalo/Silinx#3151, its
  `muxNeeded`). A product of two counters, whose sums leave their carry slices by BMUX / CMUX for the DSP48A1s, stopped
  on "its pin BMUX carries two nets": the product's 5FFs had taken those positions (pmnmalo/Silinx#3743). It now packs
  into Silinx's Map's sites (the same, site by site, in Silinx's flow), places and routes with no warning; the other
  test netlists pack as before.
- Tests: `tests/pack_product.json` (`tests/pack-src/product.v`, Silinx's synthesis for the Nexys3) in pack.txt, which
  fails on 0.5.1; `ci/build-and-test.sh` places and routes it, with no warning.

## 0.5.1

- A BSCAN_SPARTAN6 of Yosys's netlist keeps its attributes on its site cell, as an I/O buffer does (`netlist.cc`): its
  `BEL` places it, on the site of its JTAG chain. On the Spartan-6 the site decides the chain: ISE's bitgen sets the bit
  of the site that holds the BSCAN, whatever its JTAG_CHAIN (pmnmalo/Silinx#3766), so Silinx gives chain n
  BSCAN_X0Y<n - 1>'s BEL. 0.5.0 dropped it, and nextpnr put the BSCAN on any of the four sites.
- `tests/pack_bscan.json` with its BEL (X58Y2/S0_BSCAN, BSCAN_X0Y0); `ci/build-and-test.sh` places and routes it there,
  with no warning.

## 0.5.0

The JTAG's user access primitive, BSCAN_SPARTAN6, for Silinx's logic analyzer (pmnmalo/Silinx#3766, part of #3483): the
PC reads the capture core over the JTAG cable through it.
- The chip database has the four BSCAN sites of the top-right corner's tiles (UR_UPPER, UR_LOWER) as BELs, BSCAN, with
  the sites' pins (`gen/s6_gen.py`). Their switches into and out of the fabric were in 0.4.0's chip database already
  (Silinx measured them with ISE, #3254).
- The packer makes a BSCAN_SPARTAN6 a BSCAN cell (`pack.cc`, `phys.cc`), its pins as the primitive's, as Silinx's Map
  does (pmnmalo/Silinx#3766: the same sites); a netlist of whole sites may have BSCAN cells (`netlist.cc`).
- Tests: `tests/pack_bscan.json` (pack.txt) and `tests/bscan.json` (expected.txt), made by Silinx's flow: blinky on the
  Nexys3 with Silinx's capture core of it (9 probe bits, 1024 samples, one RAMB16BWER) on USER1, its JTAG clock DRCK
  on the general routing (Silinx gives it no BUFG). Natively both place and route, with no warning; the other test
  netlists' frequencies are unchanged.
- A minor version: a primitive the packer and the chip database did not have.

## 0.4.1

The same nextpnr and chip databases as 0.4.0, published again: npm kept 0.4.0 staged when its first, manual publication was not completed, and refuses that version number.

## 0.4.0

The chip databases built from a newer Silinx commit (`SILINX_REF`). That commit has the PIPs Silinx has measured with ISE
but keeps out of its own flow until this chip database has them: its `bitdb/s6/s6-pips-held.json` (pmnmalo/Silinx#3349),
which `export-unknown-pips.mjs` counts as known.
- The slave OLOGIC2's `D1 -> OQ` route-through in the top bank's TIOI_INNER and TIOI_OUTER tiles (pmnmalo/Silinx#3269,
  #3350). With it, a port LOC'd on one of their pads (A2, C4 and others: 30 pads of the XC6SLX16, 23 of the XC6SLX45)
  takes an output. 0.3.0 failed on such a port ("Failed to route arc ... to X5Y0/TIOB_O3_PINW", pmnmalo/Silinx#3152).
  Its delay is the nodes' delay from Silinx's timing model, as for every PIP.
- The single pads' four PIPs from the pad's wire to its IBUF (`TIOB_SINGLE` / `BIOB_SINGLE` `*_IBUF{0,1}_PINW ->
  *_IBUF{0,1}`, no bits; pmnmalo/Silinx#3169). With them, a port LOC'd on G9, F9, U11 or V11 (XC6SLX16) or on G9, F9,
  R7 or T7 (XC6SLX45) takes an input.
- The BSCAN corner tiles' PIPs that Silinx measured since 0.3.0 (pmnmalo/Silinx#3254). The packer does not place a
  BSCAN_SPARTAN6 yet.
- The tests also route `tests/pads.txt`'s netlists on both devices, with no warning; the native build makes both
  devices' chip databases.

## 0.3.1

The package on npm (pmnmalo/Silinx#3141), as `@silinx/nextpnr-himbaechel-spartan3e` is: a `spartan6-v*` tag's run stages
it with its provenance (npm's trusted publishing), public once the maintainer approves it.
- nextpnr and the chip databases are 0.3.0's (the same code, the same `SILINX_REF`): the same placements, routes and
  frequencies.
- The version is `npm/package.json`'s, with its section here: `ci/build-wasm.sh` refuses a tag that is not it.
- This changelog and a README in the package.

## 0.3.0 and before

0.1.0 to 0.3.0 were GitHub releases of the fork only (the tags `spartan6-v0.1.0` … `spartan6-v0.3.0`, the package's
`.tgz` and the chip databases attached), which Silinx installed from the release's `.tgz`.
