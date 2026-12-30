# Changelog of @silinx/nextpnr-himbaechel-spartan3e

Its versions follow [semantic versioning](https://semver.org/) on the interface the [README](README.md) describes
("The interface", "Stability"). Each one is the fork's tag `v<version>`, its GitHub release (the package and the chip
databases) and its npm package. A version's changes are written here before it is tagged.

## 1.7.1

A DCM's clock from a pad off its dedicated paths is warned of again, and two DCMs no longer take each other's sites for it
(pmnmalo/Silinx#11224).
- 1.7.0's chip databases name a hex line that turns at the die's top or bottom edge by the edge tile (`TBTERM_N6BEG4`),
  which nextpnr did not take as general routing. Two pads of each die (B8 and C8 on the XC3S100E and XC3S250E, B8 and B9 on
  the others) were so taken as on a dedicated path to one DCM's CLKIN and CLKFB: the warning was lost, and on the XC3S100E
  two DCMs whose clocks come from the pads B8 and A10 changed sites.
- Of 239 designs routed on the four dies but the XC3S1600E, with the same seed, 204 are routed as by 1.7.0, and 35, all
  with a DCM, differently, all within their periods. ISE's DRC passes on six of these.
- The chip databases are 1.7.0's (the same `SILINX_REF`).

## 1.7.0

The XC3S1600E (FG320), the Pano Logic G1's, proposed and added by Martijn Vervoort (Quiddle11) (pmnmalo/Silinx#10099).
- `devices` has `xc3s1600e`, and the package its chip database, `chipdb-xc3s1600e.bin.gz` (6.7 MB, 39.5 MB unpacked).
- The chip databases are built from Silinx's b556a233 (`SILINX_REF`; a22ac71e before), the first with that die's data.
  **The other four dies' databases change with it:** the delays Silinx has fitted to ISE's since then (the pads by I/O
  standard, the registers in the IOBs, the block RAMs' addresses, the carry outs), and the DCM tiles' switches measured
  since (pmnmalo/Silinx#10249, #10380), which the router may use. A design's placement, routing and reported frequency may
  differ from 1.6.0's with the same seed: 21 of the 33 runs of the test netlists on the XC3S250E do, with the carry's
  delays below too, from 15.2 % lower (ffcarry) to 8.3 % higher (bram_di), 0.2 % higher on average, all above their floors.
  ffcarry's is its seed's: 1.6.0's fastest of seeds 1-16, now among the slowest; its mean period over them is 1.8 % longer, within 4.3.
- The timing of a carry chain's data input (a `MUXCY`'s `DI`) through BX or BY: its own delay, no longer that of the
  LUT's pin 1. Through BY it was up to 0.25 ns too long, so the period reported could be longer than the design's
  (bram_di: 6.12 ns where Silinx's analysis of the same routing gives 5.98; now the two agree).
- That input's delay from pin 1 of the LUT, when the LUT does not read it, is ISE's own (pmnmalo/Silinx#11021): 0.953 ns to the carry
  out on F and 0.888 on G, 1.162 and 1.131 before. A SLICEM's delays are read from Silinx's timing file (`sliceM`, which it must now
  have), no longer from a copy in the generator.

## 1.6.0

The timing analysis agrees with Silinx's, and the critical path is polished after the routing (pmnmalo/Silinx#2982).
- The timing analysis left delays out that Silinx's model, fitted to ISE's, has, so it often took another path as the
  critical one: each branch of a net beyond the first slows the wire it leaves; a SLICEM's logic is slower than a
  SLICEL's (its F5 multiplexer's way 1.152 ns, not 1.025); a routed connection's fixed part (-0.103 ns) was missing at the
  pins of the multipliers, block RAMs, SLICEM memories, BX / BY and the wide multiplexers' selects; and a block RAM's
  clock came 0.21 ns after a flip-flop's, where trce counts no skew. The worst period against Silinx's analysis: 9.1 %
  shorter before, 0.2 % longer now (the mean of 90 routings; rms 9.6 % and 1.1 %). **The frequencies nextpnr reports are
  lower for it, most of them, on designs that are no slower.** `-o branch-loads=0`, `-o slicem-delays=0`: without.
- The polish: the critical path's connections routed again one at a time, on free wires, else on less critical nets',
  else with their whole net, each change kept only when the timing analysis gains (README; `-o polish=<n>`, 0: none).
- Natively, through Silinx's flow and timing analysis, seeds 11-20, the mean period: nine designs of its corpus and
  examples 2.0 % shorter (95 % 0.9 to 3.1), from -5.0 % (traffic, XC3S1200E) to +1.4 % (itc99-b10); ten more examples on
  the XC3S250E and XC3S1200E 1.0 % shorter (0.2 to 1.8), from -4.2 % (selftest) to +1.9 % (clock), both on the XC3S1200E.
  The slices the same. The polish takes about 0.5 s, 1.1 s on itc99-b14.
- `ci/test-timing.mjs`: the two analyses within 2 % of each other on ten test netlists, a legal routing, the polish never
  longer. The test netlists' native frequencies anew, above their floors.

## 1.5.2

The placer's delays from a CLB to a CLB are those Silinx's own placer took, and its refinement weighs the timing more
(pmnmalo/Silinx#2982: nextpnr's placements were 7-17 % slower than the old engine's on four of Silinx's corpus designs).
- predictDelay between two CLBs: Silinx's table of the fastest routes (`timing.js` delayTable on the XC3S1200E, the PIPs
  of known bits) as the sum of the offset across and the offset up or down, from a LUT and from a flip-flop apart: the
  hexes and long lines make the delay a step function of the distance, and a diagonal is slower than a straight line of
  as many tiles, which the distances' fit did not see. The other sites keep the fit.
- HeAP's annealing refinement weighs the timing cost 0.9 against the wirelength's (placer1's lambda, 0.5 before; a new
  PlacerHeapCfg field, refineLambda, passed to placer1 as Placer1Cfg::lambda).
- The annealing placer alone (`--placer sa`) places designs with carry chains: a cluster's cell is checked against where
  its root's getClusterPlacement puts it, not the cluster's estimated offset (the carry chains' slices go up the column two
  to a CLB), which failed its constraint check on every design with a chain. Test netlists: vga and traffic with
  `--placer sa`.
- Natively, through Silinx's flow and timing analysis (Optimization Speed's netlists, one placement per seed), the mean
  period: fpu-adder -5.0 %, itc99-b10 -2.9 %, itc99-b12 -3.9 %, iwls05-sasc +2.4 % (XC3S1200E, 8, 16, 8, 16 seeds; -2.4 %
  in all); Silinx's 10 examples on the XC3S250E and XC3S1200E (seeds 1-8) from -6.8 % to +4.8 %, -1.4 % with the corpus
  designs (geometric mean). The slices the same. The test netlists' native frequencies anew, above their floors.

## 1.5.1

The packer fills slices as densely as Silinx's own packer (pmnmalo/Silinx#2819, #2982): three of its rules were narrower
than Silinx's `fpga/pack-luts.js`, so nextpnr took more slices on some of Silinx's corpus designs.
- A slice's two flip-flops share CLK, CE, SR and whether the set / reset is synchronous, but one may be set and the
  other reset (FFX_SR_ATTR / FFY_SR_ATTR are each flip-flop's own). The packer asked for the same SRMODE, so a register
  reset by a net and its neighbour set by it took a slice each.
- A flip-flop alone (its D through BX / BY) goes into a free flip-flop place of a wide multiplexer's slices too (BX the
  F5's select, BY the FiMUX's), as into a carry chain's: Silinx's packer takes both kinds as its macro slices.
- A carry stage whose select is the constant 0 passes its DI and a sum whose LI is 0 its carry in: both are left out,
  their loads reading the DI and the carry in (Yosys leaves such stages: ITC'99 b07's register shifted through seven of
  them, each in a slice of its own). A stage's XORCY whose LI is a constant joins the stage of a MUXCY of the same
  constant select (each '0' / '1' of the netlist a net of its own: it made a chain of its own).
- The flip-flop-and-LUT units are made as Silinx's packer makes them: each LUT with the first flip-flop its output
  feeds, in the netlist's order, then the flip-flops left alone.
- Natively, XC3S1200E, Optimization Speed's netlists, slices before -> after (Silinx's old engine): iwls05-sasc 52 -> 49
  (49), itc99-b07 62 -> 53 (56), itc99-b08 19 -> 17 (17), itc99-b10 22 -> 21 (21), iwls05-usb-phy 67 -> 63 (61),
  verilog-axis-fifo 20 -> 19 (19), epfl-bar 520 -> 471 (471); the others the same. The periods, mean of one placement per
  seed (16 seeds, 4 for the large designs): -0.9 % (geometric mean of 12 designs, from -8.0 % to +4.8 %). Silinx's 10
  examples on the XC3S250E and XC3S1200E, seeds 1-8: the same slices (vga 122 -> 121), the mean periods -0.65 %.
- A test netlist, pack_density (hand-written), and the packer's lines its log must have (tests/pack-log.txt, checked by
  ci/build-and-test.sh); the other test netlists' native frequencies anew (the units' order), above their floors.

## 1.5.0

The JTAG's user access primitive, BSCAN_SPARTAN3, for Silinx's logic analyzer (pmnmalo/Silinx#3176), whose capture core
the PC reads over the JTAG cable through it.
- The chip database has the BSCAN site of the top-right corner tile (UR) as one BEL, BSCAN, with the site's pins (as the
  DCM's). Its PIPs onto the fabric (CNR_D_O_FAN_B* -> OMUX and the double and hex lines) and TDO1 / TDO2's from it are
  in the database once Silinx's bit database knows them (pmnmalo/Silinx#3254: measured with ISE).
- The packer makes a BSCAN_SPARTAN3 a BSCAN cell, its pins as the primitive's: an output nothing reads left off, a
  constant TDO on a slice's GND source, as ISE's map does.
- A test netlist, bscan: a counter on the Basys2's LEDs with the logic analyzer's capture core of it (24 probe bits,
  1024 samples: two RAMB16s) on USER1, as Silinx's synthesis maps it: 156.01 MHz natively (DRCK1's tck 183.22). Its
  routing, converted to XDL with the BSCAN as ISE writes it, passes ISE's DRC with no error (one warning of the block
  RAM's parity pins, the core's, pmnmalo/Silinx#3176), and Silinx's bitstream of it is byte-identical with ISE's bitgen.
  The other test netlists' native frequencies are unchanged.
- The chip database is built from Silinx's a22ac71e (`SILINX_REF`), the merge of pmnmalo/Silinx#3254 (d6c2fb98 before):
  27978 PIPs left out instead of 28030, the other test netlists' native frequencies the same.

## 1.4.2

The placer knows that a SLICEM's LUT is slower than a SLICEL's (pmnmalo/Silinx#2982): 0.759 ns against 0.704 at
speed grade -4 (Silinx's fpga/timing.js SPEED_4 Tilo, ISE's speed file). The chip database's LUT4 has one arc, a
SLICEL's, for every site, so the placer put critical paths' LUTs on SLICEMs as readily as on SLICELs, where Silinx's
timing analysis, as ISE's, finds them 55 ps slower each.
- predictDelay adds 55 ps to a connection from a LUT on a SLICEM. The timing analysis and the router keep the chip
  database's arc; the chip database is unchanged.
- Natively, XC3S1200E, Silinx's estimate of the period, the mean of one placement per seed: fpu-adder 10.975 -> 10.714 ns
  (-2.4 %, seeds 1-4), iwls05-sasc -1.0 % and iwls05-simple-spi -1.1 % (seeds 1-16). The test netlists over seeds 1-8:
  -0.14 % (geometric mean, from -4.0 % to +4.0 %); their native frequencies (seed 1) anew, the floors as they were.

## 1.4.1

A carry chain whose carry out is read by logic between two of its stages is packed (pmnmalo/Silinx-ISE#3076): the
packer stopped on it ("the carry out of '…' is read by '…': not supported yet"), as on Silinx's epfl-multiplier at
Optimization Area (XC3S1200E), whose synthesis leaves LUTs reading a chain's carries mid-chain.
- Such a carry leaves the slice as the chain's last one does, which the chip database already had: an F stage's by XB
  (XBUSED), a G stage's COUT by YB (YBUSED) beside the next slice's carry in, as ISE's map does. Silinx's
  epfl-multiplier at Area, natively: 3418 slices, 141.74 ns (its PERIOD warning), XB used in 203 slices and YB in 177,
  the bitstream with every feature in Silinx's bit database.
- A test netlist, chain_mid_carry (6 stages, their carries after stages 0, 1 and 3 read by a LUT): 261.03 MHz natively;
  the others unchanged.

## 1.4.0

Router 2 converges where its alternate weights (1.1.1) left it short of 500 iterations (pmnmalo/Silinx-ISE#2977): with
them its congestion weight did not grow, and a congested wire cost a critical arc little more than a free one (its
criticality weight down to 0.05). In WebAssembly, two critical nets of Silinx's itc99-b20 (XC3S250E) shared a LUT's pin
G3 from about the 400th iteration to the 500th, its pin G1 free; epfl-multiplier (XC3S500E) ended at the 500th with 3
to 10 wires overused, its overuse going down slowly.
- The weight grows by 2 per iteration (the default weights' rate) after 20 iterations with no lower overuse
  (`router2/stallIter`) and from the 200th iteration on (`router2/growIter`): two settings new in nextpnr's router 2, 0
  there (no such growth), set by the Spartan-3E. Natively, Silinx's design corpus: itc99-b21 28.90 MHz in 216
  iterations (325 on 1.3.0), b22 26.66 in 221 (310), secworks-sha256 42.51 in 182 (190), secworks-aes 37.85 in 212
  (37.65 in 361), vtr-diffeq1 26.62 in 214 (26.39 in 236), epfl-multiplier 14.17 in 261 (failed); in WebAssembly
  itc99-b20 routed (it failed). The designs router 1 routes within its effort route as on 1.3.0.
- Router 2's error names every net of each overused wire: `… overused: X11Y8/G3_B_PINWIRE2 (nets a, b), …`.
- The arguments `-o router2-max-iter=<n>`, `-o router2-stall-iter=<n>` and `-o router2-grow-iter=<n>` set them.
- The test netlists: ram_const_addr 324.04 -> 304.97 MHz (one wire overused from the 3rd iteration to the 53rd, now
  converged in 33), and once more with router 2 at most 40 iterations (with `-o router2-stall-iter=0` it fails); the
  others unchanged.

## 1.3.0

Router 2 converges on Silinx's ITC'99 b20, b21 and b22 (XC3S250E), and no longer routes with no end
(pmnmalo/Silinx-ISE#2977). On these designs router 1 reached its effort, and router 2 never converged: 36 to 42 LUT
input pins overused after more than 13000 iterations, with no limit. A carry stage's DI comes through pin 1 of its LUT
(CY0F / CY0G) or through BX / BY. Router 2 took pin 1 for the DI, a net in no conflict that it never moved, which left
the LUT's four nets three pins.
- The DI's PIP from pin 1 is blocked before routing when the LUT's four inputs are four other nets and BX / BY is open
  to the DI (`block_di_on_full_luts`). Natively, b20 is routed by router 1 within its effort (30.80 MHz, 400 s; router
  2 alone: 29.03 MHz, converged in 75 iterations).
- Router 2 stops after 500 iterations (the setting `router2/maxIter`, new in nextpnr's router 2; 0, its default there,
  for no limit), the routing failed with `ERROR: Routing design failed: router 2 did not converge in 500 iterations
  (router2/maxIter), <n> wire(s) still overused: <the first five, with their nets>`.
- The results change where router 1 tried pin 1 for such a DI and ripped up: the test netlists vga 113.44 -> 113.31 MHz,
  its fallback to router 2 (with its alternate weights, 1.1.1) 111.84 -> 110.90, ffcarry 163.69 -> 176.96; the others
  are unchanged.
- The test netlist `di_full_lut.json` (hand-written, routed by router 2: router 1's effort cut to 1 wire per arc): 8
  chains of 32 stages, each stage's LUT on four registers and its DI a fifth; before, router 2 stopped at 500
  iterations with 10 wires overused.

## 1.2.0

A SLICEM memory's address pin at 0 is routed from a free slice's GND source, as Silinx's packer ties it, no longer given
a LUT of its own (pmnmalo/Silinx#2982). A RAM16X1D of a 4-deep memory has its address bits 2 and 3 at 0 on both
ports (A2, A3, DPRA2, DPRA3), and nextpnr's JSON front end gives each of them its own constant: a FIFO of 8 such RAMs
took 32 LUTs for its address, each a unit of the slice packing that took a slice place and pulled the RAM's slice
toward it. Silinx's design corpus, XC3S1200E at Optimization Speed: iwls05-sasc 80 slices, 4.563 ns -> 52 slices,
4.488 ns (Silinx's former engine: 49 slices); iwls05-simple-spi 111 slices, 6.445 ns -> 79 slices, 5.952 ns.
- The test netlist `ram_const_addr.json` (hand-written): two RAM16X1Ds, A2 / A3 and DPRA2 / DPRA3 at 0, no LUT left.
- The test netlists with such memories, `hard_prim.json` (1 LUT fewer) and `srl_en.json` (12 fewer), are placed
  otherwise: their native frequencies anew (145.79 -> 136.24 and 86.60 -> 84.19 MHz on seed 1, the best of 8 seeds
  147.65 -> 148.77 and 88.18 -> 86.98 MHz); the others are unchanged.

## 1.1.2

A carry chain whose stages share one LUT no longer stops the placer (pmnmalo/Silinx-ISE#2818): a LUT on the S of two
stages of one chain, their sums not used, was taken as the LUT of both, so the chain's cluster held it twice and the
placer bound it on two BELs. The analytical placer then stopped on an assertion (`entry == nullptr`, a BEL bound
twice), and the annealing one left a net it could not route. The second stage now takes a copy of the LUT, as when
the LUT feeds other logic. Silinx's ITC'99 b14 (XC3S250E) is placed and routed. The test netlists' frequencies are
unchanged.
- An exception nextpnr does not handle itself, such as an assertion's failure, is said as an `ERROR:` line, and nextpnr
  ends with code 125. Before, the process stopped on the exception: in WebAssembly an exception has no message, so
  nothing said why.
- The test netlist `chain_shared_lut.json` (hand-written): one LUT on the S of a chain's two first stages.

## 1.1.1

Router 2, where router 1 stops past its effort, routes with its alternate weights (`--router2-alt-weights`: an estimate
weight of 1.0, not 1.25; pmnmalo/Silinx-ISE#3002): its critical paths shorter, in the same time. Natively, Silinx's
design corpus: secworks-sha256 41.5 MHz (36.2 on 1.1.0, 43.8 by router 1 alone, in four times its time), secworks-aes
34.7 (30.0), epfl-multiplier 14.3 (13.8), vtr-diffeq1 25.6 (26.6). The designs router 1 routes within its effort route
as on 1.1.0.

## 1.1.0

Router 1 has an effort (pmnmalo/Silinx-ISE#2912): past 30000 wires visited per arc to route, or 200 million in all, it
stops and router 2 routes the design, router 1's routes ripped up. On a congested design router 1 ripped up for up to
an hour, each search flooding the device, and on a large one it converged slowly. Natively, Silinx's design corpus:
vtr-diffeq1 (13 of the XC3S500E's 20 multipliers) 20 minutes, now 2; secworks-aes (93 % of the XC3S500E's LUTs) over
15, now 5; epfl-multiplier 12, now 4; epfl-log2 9, now 4. The designs router 1 finishes within its effort are routed as
in 1.0.0: the test netlists' frequencies are unchanged.
- The arguments `-o max-visits-per-arc=<n>` and `-o max-visits=<n>` set the effort (0: no limit; both 0: router 1
  alone, as in 1.0.0): the settings `router1/maxVisitsPerArc` and `router1/maxVisits` of nextpnr's router 1
  (`common/route/router1.cc`, 0 by default there), and its fallback to router 2 in himbächel (`himbaechel/arch.cc`).
- The test netlists take more arguments of nextpnr after their native frequency (`tests/expected.txt`): vga with an
  effort of 1000 per arc, so that router 2 finishes it.

## 1.0.0

The first stable version: Silinx ISE's only place and route engine for the Spartan-3E (pmnmalo/Silinx-ISE#2137), at
parity with the packer, placer and router it replaced, every primitive of theirs packed (the last, RAM64X1S:
pmnmalo/Silinx-ISE#2218). Its interface is frozen (pmnmalo/Silinx-ISE#2438):
- the module's exports, documented in `lib/api.d.ts`;
- the chip databases' files and the release's assets;
- the arguments Silinx passes to nextpnr, the netlist's attributes it reads, the routed design's and the log's form;
- the README says what is and what is not part of it, and what a major, a minor and a patch version may change;
- the CI checks the built package's exports against `lib/api.d.ts`, its version against `package.json`'s, and the
  interface's arguments on a test netlist (`ci/test-api.mjs`).

The placement and routing are 0.20.0's.

## 0.1.0 – 0.20.0 (2026-10-30 – 2026-11-05)

The development versions, while the micro-architecture reached parity with Silinx's toolchain (pmnmalo/Silinx-ISE#2135):
their notes are the fork's GitHub releases.
