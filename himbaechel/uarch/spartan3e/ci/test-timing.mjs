// The timing analysis and the polish of the critical path (pmnmalo/Silinx#2982) on the test netlists build-and-test.sh
// has placed and routed, against Silinx's own analysis (fpga/timing.js, fitted to ISE's) and its check of a routing
// (fpga/route-check.js):
// - the routing is legal and nextpnr's worst period within LIMIT of Silinx's (it was 4 to 14 % shorter before the
//   branches' loads and the SLICEM's delays; stopwatch 3.5 % longer before a block RAM's clock had no skew and every
//   routed connection its fixed part);
// - without the polish (-o polish=0) the period is no shorter by nextpnr's own analysis, on some it is longer;
// - without the loads and the SLICEM's delays the two analyses are apart again (what the first check is for);
// - the same seed gives the same routing.
//   node test-timing.mjs <silinx checkout> <build dir>
import fs from 'node:fs';
import path from 'node:path';
import { spawnSync } from 'node:child_process';
import { fileURLToPath, pathToFileURL } from 'node:url';

const [silinx, build] = process.argv.slice(2).map(p => path.resolve(p));
const tests = path.join(path.dirname(fileURLToPath(import.meta.url)), '..', 'tests');
const src = path.join(silinx, 'packages/silinx-fpga/src');
const imp = p => import(pathToFileURL(path.join(src, p)));
const { nextpnrToXdl } = await imp('fpga/nextpnr-xdl.js'), { parseXdl, writeXdl } = await imp('xdl.js');
const { analyzeTiming } = await imp('fpga/timing.js'), { checkRouting } = await imp('fpga/route-check.js');
const { loadDeviceCache } = await imp('fpga/device-node.js');

const LIMIT = 0.02;   // (at most 0.4 % on macOS; another platform's placement may differ)
// Left out: slicemem (a shift register on the falling edge has half a period, the chip database's MEM16S only a rising
// edge), mult_chain (a multiplier with some of its registers used takes one timing variant for all its inputs), bscan
// (Silinx's converter at the pinned commit has no BSCAN), and those of several clocks or clocked by a DCM.
const NETLISTS = ['blink', 'blink_carry', 'traffic', 'stopwatch', 'vga', 'widemux', 'bram_di', 'hard_prim', 'srl_en', 'ffcarry'].map(n => `${n}.json`);
const part = 'xc3s250ecp132-4', dev = loadDeviceCache(part);
let failed = 0;
const check = (ok, text) => { console.log(`${ok ? 'ok  ' : 'FAIL'} timing: ${text}`); if (!ok) failed = 1; };
const run = (netlist, name, ...args) => {
  const out = path.join(build, `${netlist.replace('.json', '')}-timing-${name}.json`);
  const p = spawnSync(path.join(build, 'nextpnr-himbaechel'), ['--device', part, '--json', path.join(tests, netlist), '--write', out, '--freq', '50', '--seed', '1', ...args],
    { encoding: 'utf8', maxBuffer: 1 << 28 });
  if (p.status !== 0) throw new Error(`${netlist}: ${(p.stdout + p.stderr).match(/ERROR.*/)?.[0]}`);
  const text = fs.readFileSync(out, 'utf8'), log = p.stdout + p.stderr;
  const mhz = [...log.matchAll(/Max frequency for clock '.*': ([\d.]+) MHz/g)].map(m => +m[1]);
  const x = parseXdl(writeXdl(nextpnrToXdl(JSON.parse(text), dev, dev.part)));
  return { text, own: 1000 / mhz.at(-1), silinx: analyzeTiming(x, dev, { clocks: [] }).period, legal: checkRouting(x, dev), polish: log.match(/Critical path polish: (.*)/)?.[1] };
};
const apart = r => r.own / r.silinx - 1, pc = v => `${(100 * v).toFixed(1)} %`;
let gained = 0, wide = 0;
for (const n of NETLISTS) {
  const r = run(n, 'polish'), plain = run(n, 'plain', '-o', 'polish=0'), old = run(n, 'old', '-o', 'polish=0', '-o', 'branch-loads=0', '-o', 'slicem-delays=0');
  check(r.legal.ok, `${n}: ${r.legal.ok ? 'a legal routing' : r.legal.problems[0]}`);
  check(Math.abs(apart(r)) <= LIMIT, `${n}: ${r.own.toFixed(3)} ns, Silinx's analysis ${r.silinx.toFixed(3)} (${pc(apart(r))}; without the loads and the SLICEM's delays ${pc(apart(old))})`);
  check(r.polish && !plain.polish && r.own <= plain.own + 0.001, `${n}: ${plain.own.toFixed(3)} ns without the polish; ${r.polish}`);
  gained += r.own < plain.own - 0.001;
  wide += Math.abs(apart(old)) > LIMIT;
}
check(gained > 0, `the polish shortens ${gained} of ${NETLISTS.length}`);
check(wide > 0, `${wide} of ${NETLISTS.length} further apart than ${pc(LIMIT)} without the loads and the SLICEM's delays`);
check(run('traffic.json', 'again').text === run('traffic.json', 'again').text, 'traffic.json: the same seed, the same routing');
process.exit(failed);
