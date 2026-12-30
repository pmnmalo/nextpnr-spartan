#!/bin/bash
# Build nextpnr-himbaechel with spartan3e and place and route the test netlists (tests/expected.txt): no error, every
# net routed, the maximum frequency at or above its floor. Used by the fork's CI and its weekly upstream sync.
# First, the chip database generator on a description with tiles and pins left out, as the measured ones (ci/test-gen.py).
#   build-and-test.sh <silinx checkout> [build dir]
# The chip database's inputs come from the Silinx checkout: its device graphs, and the PIPs and delays its scripts
# export (packages/silinx-fpga/research/nextpnr-s3e).
set -euo pipefail
silinx=$(cd "$1" && pwd)
build=${2:-build}
uarch=$(cd "$(dirname "$0")/.." && pwd)
data="$build/silinx-data"
mkdir -p "$data"
research="$silinx/packages/silinx-fpga/research/nextpnr-s3e"
node "$research/export-timing.mjs" xc3s100ecp132-4 "$data/test-gen-timing.json"
python3 "$uarch/ci/test-gen.py" "$silinx/packages/silinx-fpga/devices/xc3s100ecp132-4.json.gz" "$data/test-gen" "$data/test-gen-timing.json"
node "$research/export-unknown-pips.mjs" xc3s250ecp132-4 "$data/unknown-pips-xc3s250e.json"
node "$research/export-timing.mjs" xc3s250ecp132-4 "$data/timing-xc3s250e.json"
node "$research/export-unknown-pips.mjs" xc3s100ecp132-4 "$data/unknown-pips-xc3s100e.json"
cp "$data/test-gen-timing.json" "$data/timing-xc3s100e.json"
cmake -S . -B "$build" -DARCH=himbaechel -DHIMBAECHEL_UARCH=spartan3e -DBUILD_PYTHON=OFF -DBUILD_GUI=OFF \
  -DCMAKE_BUILD_TYPE=Release -DSILINX_DEVICES="$silinx/packages/silinx-fpga/devices" \
  -DSILINX_UNKNOWN_PIPS="$(cd "$data" && pwd)" -DSILINX_TIMING="$(cd "$data" && pwd)" \
  -DHIMBAECHEL_SPARTAN3E_DEVICES="xc3s250e:cp132;xc3s100e:cp132" > "$build/configure.log" 2>&1 || { tail -30 "$build/configure.log"; exit 1; }
cmake --build "$build" -j "$(nproc 2>/dev/null || sysctl -n hw.ncpu)" > "$build/build.log" 2>&1 || { grep -E "error|Error" -A3 "$build/build.log" | head -40; exit 1; }
failed=0
ran=" "
while read -r netlist seed floor _native extra; do
  [[ -z "$netlist" || "$netlist" == \#* ]] && continue
  log="$build/${netlist%.json}.log"
  # (a netlist's first run keeps its log, for the packer's lines: tests/pack-log.txt)
  [[ "$ran" == *" $netlist "* ]] && log="$build/${netlist%.json}-$seed-${extra//[^a-z0-9]/_}.log"
  ran+="$netlist "
  if ! "$build/nextpnr-himbaechel" --device xc3s250ecp132-4 --json "$uarch/tests/$netlist" --write "$build/${netlist%.json}-routed.json" \
       --freq 50 --seed "$seed" $extra > "$log" 2>&1; then
    echo "FAIL $netlist: nextpnr failed"; grep -E "ERROR" "$log" | head -5; failed=1; continue
  fi
  fmax=$(grep -E "Max frequency for clock" "$log" | tail -1 | sed -E 's/.*: ([0-9.]+) MHz.*/\1/')
  if ! grep -q "Routing complete" "$log"; then echo "FAIL $netlist: not routed"; failed=1; continue; fi
  if awk -v f="$fmax" -v m="$floor" 'BEGIN { exit !(f < m) }'; then echo "FAIL $netlist: $fmax MHz, below $floor MHz"; failed=1; continue; fi
  echo "ok   $netlist: $fmax MHz (floor $floor MHz)"
done < "$uarch/tests/expected.txt"
# the packer's lines each test netlist's log must have
while read -r netlist line; do
  [[ -z "$netlist" || "$netlist" == \#* ]] && continue
  if grep -qxF "$line" "$build/${netlist%.json}.log"; then echo "ok   $netlist: $line"; else echo "FAIL $netlist: no \"$line\""; failed=1; fi
done < "$uarch/tests/pack-log.txt"
# the DCMs' pads and sites on the XC3S100E
placed=" "
while read -r netlist line; do
  [[ -z "$netlist" || "$netlist" == \#* ]] && continue
  base="$build/${netlist%.json}-xc3s100e"
  if [[ "$placed" != *" $netlist "* ]]; then
    placed+="$netlist "
    "$build/nextpnr-himbaechel" --device xc3s100ecp132-4 --json "$uarch/tests/$netlist" --write "$base-routed.json" --freq 50 --seed 1 \
      > "$base.log" 2>&1 || { echo "FAIL $netlist: nextpnr failed on the XC3S100E"; grep -E "ERROR" "$base.log" | head -5; failed=1; }
  fi
  if [[ "$line" == "BEL "* ]]; then
    read -r _ cell bel <<< "$line"
    at=$(python3 -c 'import json, sys
print(next((m["cells"][sys.argv[2]]["attributes"].get("NEXTPNR_BEL", "") for m in json.load(open(sys.argv[1]))["modules"].values() if sys.argv[2] in m["cells"]), ""))' "$base-routed.json" "$cell" 2>/dev/null) || at=""
    [[ "$at" == "$bel" ]] && ok=1 || ok=0
  else
    grep -qxF "$line" "$base.log" && ok=1 || ok=0
  fi
  if [[ "$ok" == 1 ]]; then echo "ok   $netlist: $line"; else echo "FAIL $netlist: no \"$line\""; failed=1; fi
done < "$uarch/tests/dcm-pads.txt"
# nextpnr's timing analysis against Silinx's, and the critical path's polish
node "$uarch/ci/test-timing.mjs" "$silinx" "$build" || failed=1
exit $failed
