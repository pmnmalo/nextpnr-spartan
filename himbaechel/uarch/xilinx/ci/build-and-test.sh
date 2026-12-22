#!/bin/bash
# Build nextpnr-himbaechel with xilinx (the xc7a50t's chip database, the xc7a35t's fabric, the xc7z020's and the xc7s50's)
# and place and route the test netlists (tests/expected.txt): no error and no warning, the carry chains' feed-through LUTs and the LUT cells as
# expected, the LUTs as Vivado counts them at most 5 % over Vivado's, the maximum frequency at or above its floor.
# With Project X-Ray's tools built (xc7frames2bit, bitread), each FASM also goes to a .bit and back: fasm2frames accepts
# every feature, and the .bit read back (bit2fasm) gives the same frames.
#   build-and-test.sh <prjxray-db> [build dir] [prjxray, built]
set -euo pipefail
db=$(cd "$1" && pwd)
build=${2:-build}
xray=${3:-}
uarch=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$build"
cmake -S . -B "$build" -DARCH=himbaechel -DHIMBAECHEL_UARCH=xilinx -DHIMBAECHEL_XILINX_DEVICES="xc7a50t;xc7z020;xc7s50" \
  -DHIMBAECHEL_PRJXRAY_DB="$db" -DHIMBAECHEL_SPLIT=ON -DBUILD_PYTHON=OFF -DBUILD_GUI=OFF -DCMAKE_BUILD_TYPE=Release \
  > "$build/configure.log" 2>&1 || { tail -30 "$build/configure.log"; exit 1; }
cmake --build "$build" -j "$(nproc 2>/dev/null || sysctl -n hw.ncpu)" > "$build/build.log" 2>&1 || { grep -E "error|Error" -A3 "$build/build.log" | head -40; exit 1; }
part=xc7a35tcpg236-1
failed=0
while read -r name seed feeds feeds_di luts vivado floor _native; do
  [[ -z "$name" || "$name" == \#* ]] && continue
  out="$build/$name"
  gunzip -c "$uarch/tests/$name.json.gz" > "$out.json"
  if ! "$build/nextpnr-himbaechel-xilinx" --device $part --chipdb "$build/share/himbaechel/xilinx/chipdb-xc7a50t.bin" \
       --json "$out.json" -o xdc="$uarch/tests/$name.xdc" -o fasm="$out.fasm" --write "$out-routed.json" \
       --router router1 --seed "$seed" > "$out.log" 2>&1; then
    echo "FAIL $name: nextpnr failed"; grep -E "ERROR" "$out.log" | head -5; failed=1; continue
  fi
  got_feeds=$(sed -nE 's/.*Created ([0-9]+) feed-through LUTs from carry chains.*/\1/p' "$out.log")
  got_di=$(sed -nE 's/.*from carry chains \(.*; DI ([0-9]+)\).*/\1/p' "$out.log")
  got_luts=$(sed -nE 's/.*SLICE_LUTX: *([0-9]+)\/.*/\1/p' "$out.log" | tail -1)
  read -r _cells _feedcells sites _all <<< "$(python3 "$uarch/ci/lut-count.py" "$out-routed.json")"
  fmax=$(grep -E "Max frequency for clock" "$out.log" | tail -1 | sed -E 's/.*: ([0-9.]+) MHz.*/\1/')
  warnings=$(grep -c '^Warning' "$out.log" || true)
  line="$name: feed-throughs ${got_feeds:-0} (DI ${got_di:-0}), $got_luts LUT cells, $sites LUTs as Vivado counts them (Vivado $vivado), $fmax MHz, $warnings warnings"
  if ! grep -q "Program finished normally" "$out.log"; then echo "FAIL $name: not routed"; failed=1; continue; fi
  if [[ "${got_feeds:-0}" != "$feeds" || "${got_di:-0}" != "$feeds_di" || "$got_luts" != "$luts" ]]; then
    echo "FAIL $line; expected feed-throughs $feeds (DI $feeds_di), $luts LUT cells"; failed=1; continue
  fi
  if (( sites * 100 > vivado * 105 )); then echo "FAIL $line: more than 5 % over Vivado's"; failed=1; continue; fi
  if awk -v f="$fmax" -v m="$floor" 'BEGIN { exit !(f < m) }'; then echo "FAIL $line: below $floor MHz"; failed=1; continue; fi
  if [[ "$warnings" != 0 ]]; then echo "FAIL $line"; grep '^Warning' "$out.log" | sort | uniq -c | head -5; failed=1; continue; fi
  if [[ -n "$xray" ]]; then
    xdb="$db/artix7"
    if ! python3 "$xray/utils/fasm2frames.py" --part $part --db-root "$xdb" "$out.fasm" "$out.frames" 2> "$out.frames.err"; then
      echo "FAIL $line: fasm2frames: $(grep -v '^  ' "$out.frames.err" | tail -2)"; failed=1; continue
    fi
    "$xray/build/tools/xc7frames2bit" --part_file "$xdb/$part/part.yaml" --part_name $part --frm_file "$out.frames" \
      --output_file "$out.bit" 2> "$out.bit.err" || { echo "FAIL $line: xc7frames2bit"; failed=1; continue; }
    python3 "$xray/utils/bit2fasm.py" --db-root "$xdb" --part $part --bitread "$xray/build/tools/bitread" "$out.bit" \
      > "$out.back.fasm" 2> "$out.back.err" || { echo "FAIL $line: bit2fasm"; failed=1; continue; }
    python3 "$xray/utils/fasm2frames.py" --part $part --db-root "$xdb" "$out.back.fasm" "$out.back.frames" 2>> "$out.back.err" \
      || { echo "FAIL $line: fasm2frames of the read-back"; failed=1; continue; }
    if ! cmp -s "$out.frames" "$out.back.frames"; then echo "FAIL $line: the .bit read back differs"; failed=1; continue; fi
    line="$line, .bit $(wc -c < "$out.bit" | tr -d ' ') B read back identical"
  fi
  echo "ok   $line"
done < "$uarch/tests/expected.txt"
# a BSCAN on the site of its JTAG chain (its BEL attribute, which pack_io leaves to the placer), the capture core's block
# RAM written on its clock's falling edge (IS_CLKARDCLK_INVERTED, timed on that edge): Silinx's logic analyzer on the
# Basys 3 (pmnmalo/Silinx#3767). Placed there, routed, no warning (no hold violation).
out="$build/bscan"
gunzip -c "$uarch/tests/bscan.json.gz" > "$out.json"
if ! "$build/nextpnr-himbaechel-xilinx" --device $part --chipdb "$build/share/himbaechel/xilinx/chipdb-xc7a50t.bin" \
     --json "$out.json" -o xdc="$uarch/tests/bscan.xdc" -o fasm="$out.fasm" --write "$out-routed.json" --router router1 --seed 1 \
     > "$out.log" 2>&1; then
  echo "FAIL bscan: nextpnr failed"; grep -E "ERROR" "$out.log" | head -5; failed=1
else
  bel=$(python3 -c 'import json, sys; m = list(json.load(open(sys.argv[1]))["modules"].values())[0]; print(" ".join(c["attributes"]["NEXTPNR_BEL"] for c in m["cells"].values() if c["type"] == "BSCAN"))' "$out-routed.json")
  warnings=$(grep -c '^Warning' "$out.log" || true)
  if [[ "$bel" != "X46Y124/BSCAN_X0Y0.BSCAN" ]]; then echo "FAIL bscan: its BSCAN on $bel, not BSCAN_X0Y0"; failed=1
  elif ! grep -q "Program finished normally" "$out.log"; then echo "FAIL bscan: not routed"; failed=1
  elif [[ "$warnings" != 0 ]]; then echo "FAIL bscan: $warnings warnings"; grep '^Warning' "$out.log" | head -5; failed=1
  else echo "ok   bscan: on $bel, routed, no warning"; fi
fi
# the Zynq-7000's programmable logic (pmnmalo/Silinx#4680): blinky on the xc7z020clg400-1 (the Zybo Z7-20's pins), routed,
# no warning, and with Project X-Ray's tools its FASM through fasm2frames (prjxray-db's zynq7) and its .bit read back
zpart=xc7z020clg400-1
out="$build/blinky-zynq"
gunzip -c "$uarch/tests/blinky.json.gz" > "$out.json"
if ! "$build/nextpnr-himbaechel-xilinx" --device $zpart --chipdb "$build/share/himbaechel/xilinx/chipdb-xc7z020.bin" \
     --json "$out.json" -o xdc="$uarch/tests/blinky-zybo.xdc" -o fasm="$out.fasm" --router router1 --seed 1 > "$out.log" 2>&1; then
  echo "FAIL blinky-zynq: nextpnr failed"; grep -E "ERROR" "$out.log" | head -5; failed=1
else
  fmax=$(grep -E "Max frequency for clock" "$out.log" | tail -1 | sed -E 's/.*: ([0-9.]+) MHz.*/\1/')
  warnings=$(grep -c '^Warning' "$out.log" || true)
  zline="blinky-zynq: $zpart, $fmax MHz, $warnings warnings"
  if ! grep -q "Program finished normally" "$out.log"; then echo "FAIL blinky-zynq: not routed"; failed=1
  elif [[ "$warnings" != 0 ]]; then echo "FAIL $zline"; grep '^Warning' "$out.log" | sort | uniq -c | head -5; failed=1
  elif [[ -n "$xray" ]]; then
    zdb="$db/zynq7"
    if ! python3 "$xray/utils/fasm2frames.py" --part $zpart --db-root "$zdb" "$out.fasm" "$out.frames" 2> "$out.frames.err"; then
      echo "FAIL $zline: fasm2frames: $(grep -v '^  ' "$out.frames.err" | tail -2)"; failed=1
    elif ! "$xray/build/tools/xc7frames2bit" --part_file "$zdb/$zpart/part.yaml" --part_name $zpart --frm_file "$out.frames" \
         --output_file "$out.bit" 2> "$out.bit.err"; then echo "FAIL $zline: xc7frames2bit"; failed=1
    elif ! python3 "$xray/utils/bit2fasm.py" --db-root "$zdb" --part $zpart --bitread "$xray/build/tools/bitread" "$out.bit" \
         > "$out.back.fasm" 2> "$out.back.err" \
         || ! python3 "$xray/utils/fasm2frames.py" --part $zpart --db-root "$zdb" "$out.back.fasm" "$out.back.frames" 2>> "$out.back.err"; then
      echo "FAIL $zline: the .bit read back"; failed=1
    elif ! cmp -s "$out.frames" "$out.back.frames"; then echo "FAIL $zline: the .bit read back differs"; failed=1
    else echo "ok   $zline, .bit $(wc -c < "$out.bit" | tr -d ' ') B read back identical"; fi
  else echo "ok   $zline"; fi
fi
# the Spartan-7 (pmnmalo/Silinx#6842): blinky on the xc7s50csga324-1 (RealDigital's Boolean Board's pins), routed, no
# warning, and with Project X-Ray's tools its FASM through fasm2frames (prjxray-db's spartan7) and its .bit read back
spart=xc7s50csga324-1
out="$build/blinky-spartan7"
gunzip -c "$uarch/tests/blinky.json.gz" > "$out.json"
if ! "$build/nextpnr-himbaechel-xilinx" --device $spart --chipdb "$build/share/himbaechel/xilinx/chipdb-xc7s50.bin" \
     --json "$out.json" -o xdc="$uarch/tests/blinky-boolean.xdc" -o fasm="$out.fasm" --router router1 --seed 1 > "$out.log" 2>&1; then
  echo "FAIL blinky-spartan7: nextpnr failed"; grep -E "ERROR" "$out.log" | head -5; failed=1
else
  fmax=$(grep -E "Max frequency for clock" "$out.log" | tail -1 | sed -E 's/.*: ([0-9.]+) MHz.*/\1/')
  warnings=$(grep -c '^Warning' "$out.log" || true)
  sline="blinky-spartan7: $spart, $fmax MHz, $warnings warnings"
  if ! grep -q "Program finished normally" "$out.log"; then echo "FAIL blinky-spartan7: not routed"; failed=1
  elif [[ "$warnings" != 0 ]]; then echo "FAIL $sline"; grep '^Warning' "$out.log" | sort | uniq -c | head -5; failed=1
  elif [[ -n "$xray" ]]; then
    sdb="$db/spartan7"
    if ! python3 "$xray/utils/fasm2frames.py" --part $spart --db-root "$sdb" "$out.fasm" "$out.frames" 2> "$out.frames.err"; then
      echo "FAIL $sline: fasm2frames: $(grep -v '^  ' "$out.frames.err" | tail -2)"; failed=1
    elif ! "$xray/build/tools/xc7frames2bit" --part_file "$sdb/$spart/part.yaml" --part_name $spart --frm_file "$out.frames" \
         --output_file "$out.bit" 2> "$out.bit.err"; then echo "FAIL $sline: xc7frames2bit"; failed=1
    elif ! python3 "$xray/utils/bit2fasm.py" --db-root "$sdb" --part $spart --bitread "$xray/build/tools/bitread" "$out.bit" \
         > "$out.back.fasm" 2> "$out.back.err" \
         || ! python3 "$xray/utils/fasm2frames.py" --part $spart --db-root "$sdb" "$out.back.fasm" "$out.back.frames" 2>> "$out.back.err"; then
      echo "FAIL $sline: the .bit read back"; failed=1
    elif ! cmp -s "$out.frames" "$out.back.frames"; then echo "FAIL $sline: the .bit read back differs"; failed=1
    else echo "ok   $sline, .bit $(wc -c < "$out.bit" | tr -d ' ') B read back identical"; fi
  else echo "ok   $sline"; fi
fi
# the -2 (pmnmalo/Silinx#7111): the same blinky on the xc7s50csga324-2 (RealDigital's Urbana; the Boolean Board's pins, the
# same package), routed, no warning, timed with the chip database's "2": its critical path's flip-flop clock-to-out 0.31 ns
# (the -1's 362 ps / 1.168; 0.36 on the -1), its maximum frequency above the -1's (by about 1.17 times, but the placement
# differs)
s1fmax=${fmax:-0}
out="$build/blinky-spartan7-2"
gunzip -c "$uarch/tests/blinky.json.gz" > "$out.json"
if ! "$build/nextpnr-himbaechel-xilinx" --device xc7s50csga324-2 --chipdb "$build/share/himbaechel/xilinx/chipdb-xc7s50.bin" \
     --json "$out.json" -o xdc="$uarch/tests/blinky-boolean.xdc" --router router1 --seed 1 > "$out.log" 2>&1; then
  echo "FAIL blinky-spartan7-2: nextpnr failed"; grep -E "ERROR" "$out.log" | head -5; failed=1
else
  fmax=$(grep -E "Max frequency for clock" "$out.log" | tail -1 | sed -E 's/.*: ([0-9.]+) MHz.*/\1/')
  warnings=$(grep -c '^Warning' "$out.log" || true)
  s2line="blinky-spartan7-2: xc7s50csga324-2, $fmax MHz (the -1's $s1fmax), $warnings warnings"
  if ! grep -q "Program finished normally" "$out.log"; then echo "FAIL blinky-spartan7-2: not routed"; failed=1
  elif [[ "$warnings" != 0 ]]; then echo "FAIL $s2line"; grep '^Warning' "$out.log" | sort | uniq -c | head -5; failed=1
  elif ! grep -A3 "Critical path report for clock" "$out.log" | grep -qE "clk-to-q +0\.31 "; then
    echo "FAIL $s2line: not the -2's clock-to-out"; grep -A3 "Critical path report for clock" "$out.log" | head -4; failed=1
  elif awk -v f="$fmax" -v m="$s1fmax" 'BEGIN { exit !(f <= m) }'; then echo "FAIL $s2line: not above the -1's"; failed=1
  else echo "ok   $s2line"; fi
fi
# a hold check on the xc7z020 (pmnmalo/Silinx#4878): stopwatch on the Zybo Z7-20 (seed 1), whose debouncer's registers
# straddle a clock region's edge: the clock's tree balanced, no hold violation, no warning but the 125 MHz it misses
# (pmnmalo/Silinx#4877)
out="$build/stopwatch-zynq"
gunzip -c "$uarch/tests/stopwatch.json.gz" > "$out.json"
if ! "$build/nextpnr-himbaechel-xilinx" --device $zpart --chipdb "$build/share/himbaechel/xilinx/chipdb-xc7z020.bin" \
     --json "$out.json" -o xdc="$uarch/tests/stopwatch-zybo.xdc" -o fasm="$out.fasm" --router router2 --seed 1 --timing-allow-fail \
     > "$out.log" 2>&1; then
  echo "FAIL stopwatch-zynq: nextpnr failed"; grep -E "ERROR" "$out.log" | head -5; failed=1
else
  fmax=$(grep -E "Max frequency for clock" "$out.log" | tail -1 | sed -E 's/.*: ([0-9.]+) MHz.*/\1/')
  # (no clk-skew line at all when no path has one: grep finds none, not an error)
  skew=$({ grep -E "clk-skew" "$out.log" || true; } | awk '{ s = $3 < 0 ? -$3 : $3; if (s > m) m = s } END { print m + 0 }')
  if grep -q "Hold/min time violation" "$out.log"; then echo "FAIL stopwatch-zynq: a hold violation"; grep -A6 "Hold/min time violation for" "$out.log" | head -8; failed=1
  elif grep '^Warning' "$out.log" | grep -vq "Max frequency for clock"; then echo "FAIL stopwatch-zynq: warnings"; grep '^Warning' "$out.log" | head -5; failed=1
  elif [[ -n "$xray" ]] && ! python3 "$xray/utils/fasm2frames.py" --part $zpart --db-root "$db/zynq7" "$out.fasm" "$out.frames" 2> "$out.frames.err"; then
    # (every feature Project X-Ray's: the clock's cheaper tree no short cut through a PIP it cannot encode)
    echo "FAIL stopwatch-zynq: fasm2frames: $(grep -v '^  ' "$out.frames.err" | tail -2)"; failed=1
  else echo "ok   stopwatch-zynq: $zpart, $fmax MHz, no hold violation, the largest clock skew ${skew} ns${xray:+, its FASM through fasm2frames}"; fi
fi
# the drive strengths (pmnmalo/Silinx#9385): blinky with an output at each one of LVCMOS33 and LVTTL, each one's feature in
# the FASM Project X-Ray's of its standard and drive, accepted by fasm2frames; a drive the high-range banks do not have, refused
out="$build/blinky-drive"
gunzip -c "$uarch/tests/blinky.json.gz" > "$out.json"
sed 's/DRIVE 24/DRIVE 2/' "$uarch/tests/blinky-drive.xdc" > "$out-2.xdc"
if ! "$build/nextpnr-himbaechel-xilinx" --device $part --chipdb "$build/share/himbaechel/xilinx/chipdb-xc7a50t.bin" \
     --json "$out.json" -o xdc="$uarch/tests/blinky-drive.xdc" -o fasm="$out.fasm" --router router1 --seed 1 > "$out.log" 2>&1; then
  echo "FAIL blinky-drive: nextpnr failed"; grep -E "ERROR" "$out.log" | head -5; failed=1
elif ! drives=$(python3 "$uarch/ci/drive-features.py" "$db/artix7/$part/package_pins.csv" "$uarch/tests/blinky-drive.xdc" "$out.fasm"); then
  echo "FAIL blinky-drive:"; echo "$drives"; failed=1
elif [[ -n "$xray" ]] && ! python3 "$xray/utils/fasm2frames.py" --part $part --db-root "$db/artix7" "$out.fasm" "$out.frames" 2> "$out.frames.err"; then
  echo "FAIL blinky-drive: fasm2frames: $(grep -v '^  ' "$out.frames.err" | tail -2)"; failed=1
elif "$build/nextpnr-himbaechel-xilinx" --device $part --chipdb "$build/share/himbaechel/xilinx/chipdb-xc7a50t.bin" \
     --json "$out.json" -o xdc="$out-2.xdc" -o fasm="$out-2.fasm" --router router1 --seed 1 > "$out-2.log" 2>&1; then
  echo "FAIL blinky-drive: 2 mA accepted"; failed=1
elif ! grep -q "unsupported DRIVE strength 2 for port" "$out-2.log"; then
  echo "FAIL blinky-drive: 2 mA refused for another reason"; grep -E "ERROR" "$out-2.log" | head -3; failed=1
else echo "ok   blinky-drive: $drives, 2 mA refused"; fi
exit $failed
