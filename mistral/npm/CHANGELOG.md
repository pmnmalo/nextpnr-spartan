# Changelog of @silinx/nextpnr-mistral

Each version is the fork's tag `mistral-v<version>`, its GitHub release (the package) and its npm package. A version's
changes are written here before it is tagged. Before 1.0.0 a minor version may change the interface the
[README](README.md) describes.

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
