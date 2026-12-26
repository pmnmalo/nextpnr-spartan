# The chip database generator on a description that lacks what Silinx's measured descriptions lack
# (pmnmalo/Silinx-ISE#2502): the report's EMPTY_* tiles and the pins ISE was never seen to use (here the SLICEMs'
# SHIFTIN and SHIFTOUT). It must still write the database, with the same sites, an empty tile type in the empty
# places, and no BEL pin on the missing pins; the description as it is gives no empty tile type.
# Then with the graph's delays (Silinx's export-timing.mjs): a SLICEM's carry figures are the file's, not a copy of the generator's.
#   python3 test-gen.py <device graph .json.gz> <work dir> <its timing .json>
import gzip, json, os, subprocess, sys
from os import path

src, work, timing = sys.argv[1:4]
gen = path.join(path.dirname(path.abspath(__file__)), "..", "gen", "s3e_gen.py")
os.makedirs(work, exist_ok=True)
with gzip.open(src, "rt") as f:
    p = json.load(f)
empty = [t for t in p["tiles"] if p["templates"][t[3]]["type"].startswith("EMPTY")]
assert empty and all(not p["templates"][t[3]]["wires"] for t in empty), "the EMPTY_* tiles: some, with no wires"
p["tiles"] = [t for t in p["tiles"] if t not in empty]
gone = 0
for tp in p["templates"]:
    for s in tp["sites"]:
        if s["type"] == "SLICEM":
            n = len(s["pins"])
            s["pins"] = [q for q in s["pins"] if q[0] not in ("SHIFTIN", "SHIFTOUT")]
            gone += n - len(s["pins"])
assert gone, "SLICEM pins left out"
measured = path.join(work, "measured.json.gz")
with gzip.open(measured, "wt") as f:
    json.dump(p, f)

def run(dev, name, *more):
    bba, sites = path.join(work, f"{name}.bba"), path.join(work, f"{name}.json")
    r = subprocess.run([sys.executable, gen, dev, bba, "--sites", sites, *more], capture_output=True, text=True)
    assert r.returncode == 0, f"{name}: {r.stderr[-2000:]}"
    with open(bba) as f:
        text = f.read()
    with open(sites) as f:
        return text, json.load(f)

a, sites_a = run(src, "report")
b, sites_b = run(measured, "measured")
assert sites_a == sites_b, "the same sites"
assert "EMPTY_MEASURED" not in a and "EMPTY_MEASURED" in b, "an empty tile type only where tiles are missing"
assert "SHIFTIN" in a, "the SLICEMs' SHIFTIN where the description has it"
print(f"ok   generator: {len(empty)} empty places, {gone} SLICEM pins left out, the same {len(sites_a)} sites")

# a SLICEM's delays: one of the carry's changed in the timing file changes the database, a SLICEL's stays its own
with open(timing) as f:
    tm = json.load(f)
assert set(tm["sliceM"]) == set(tm["slice"]), "a SLICEM's delays, the same ones as a SLICEL's"
texts = [run(src, "timed", "--timing", timing)[0]]
for k in ("TopcyfDI", "TopcygDI"):
    changed = path.join(work, f"timing-{k}.json")
    with open(changed, "w") as f:
        json.dump({**tm, "sliceM": {**tm["sliceM"], k: tm["sliceM"][k] + 0.2}}, f)
    texts.append(run(src, f"timed-{k}", "--timing", changed)[0])
assert len(set(texts)) == 3, "each of the SLICEM's figures of a carry chain's data input is the timing file's"
print("ok   generator: a SLICEM's delays from the timing file")
