# Changelog of @silinx/nextpnr-mistral

Each version is the fork's tag `mistral-v<version>`, its GitHub release (the package) and its npm package. A version's
changes are written here before it is tagged. Before 1.0.0 a minor version may change the interface the
[README](README.md) describes.

## 0.4.0

- The PLLs on the DE1-SoC's 5CSEMA5F31C6 and the DE0-CV's 5CEBA4F23C7 too (pmnmalo/Silinx#9219), as on the 5CSEBA6U23I7. Their
  settings were compared with those of bitstreams Quartus Prime 17 to 23 made for these parts, published with their projects: the solver
  gives the same for every PLL it has an answer for (23 and 16), and each output's clock mux and input are those the build writes. On the
  5CEBA4's die (the e50f) the auxiliary bandgap Quartus powers down is at the FPLL (0, 37); on the sx120f's at (0, 73), as
  before. Not yet run on a board. The 5CSEBA6U23I7's `.rbf` files do not change.

## 0.3.0

- A pin's I/O settings from the QSF (pmnmalo/Silinx#9320), every pin having been built with its weak pull-up off and at 3.3-V
  LVTTL 16 mA whatever was asked: `WEAK_PULL_UP_RESISTOR`, `IO_STANDARD` at `3.3-V LVTTL` or `3.3-V LVCMOS`, and an output's
  `CURRENT_STRENGTH_NEW`, 4, 8 or 16 mA (the default) at LVTTL, 2 mA (the default) at LVCMOS. Any other standard or current is a
  warning, the pin built as 3.3-V LVTTL at 16 mA; a `WEAK_PULL_UP_RESISTOR` neither `ON` nor `OFF` is an error. The settings' bits are
  those Mistral's table (`data/gpio-mux.txt`) names; none was compared with a bitstream of Quartus's nor measured on a board. The
  CI reads each back from the `.rbf` with `mistral-cv`.
- An output on an HPS I/O bank of the 5CSEMA5 or 5CSEBA6 has a drive strength: by Mistral's data its I/O blocks are the table's other
  variant, which has no setting of the name nextpnr wrote, so the output was left at `OFF`. No other pin's `.rbf` changes unless its QSF asks.

## 0.2.0

- The Cyclone V's PLLs (pmnmalo/Silinx#9219): Quartus's generic `altera_pll` (a black box of Yosys's `synth_intel_alm`) placed
  on an FPLL its reference pin reaches by a dedicated edge, each output used given a counter and a global clock buffer,
  its clock constrained to the frequency achieved, and the FPLL's settings in the `.rbf`. Ported from DeanoC/nextpnr's
  support (its Quartus Prime 17.0.2 solver, `mistral/pll_solver.h`, and the FPLL bels, packing and writer), frequencies
  only: integer and fractional-N, 1 to 9 outputs, no phase shift, a 50 % duty, one clock buffer per output, `rst` and
  `locked`. On the 5CSEBA6U23I7 (the DE10-Nano's) only, the device whose PLL settings were measured against Quartus;
  another device is refused with a message. The solver checked against 218 PLLs Quartus compiled (198 the same, 2 Quartus
  mis-implementations and 18 outside its range refused), and two test designs' `.rbf` decompiled by Mistral's `mistral-cv`.
  Not yet run on a board from this build.
- Mistral at DeanoC/mistral's `b28e30a`: upstream's `ebfc0dd` with the LAB and MLAB tables' clock select and clock
  inversion fields put right (Ravenslofty/mistral#24), so that a flip-flop on a falling edge gets its clock
  (pmnmalo/Silinx#9218).

## 0.1.0

The first: nextpnr-mistral in WebAssembly (pmnmalo/Silinx#5377), with Mistral's data of the e50f (the Cyclone V E A2 / A4:
the DE0-CV's 5CEBA4F23C7) and the sx120f (the Cyclone V SE A5 / A6: the DE1-SoC's 5CSEMA5F31C6, the DE10-Nano's
5CSEBA6U23I7). Mistral's routing data read from files rather than linked in (mistral/ci/mistral-external-data.mjs).
