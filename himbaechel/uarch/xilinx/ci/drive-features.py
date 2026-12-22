# The drive feature of each LVCMOS33 / LVTTL output of an XDC, in nextpnr-himbaechel-xilinx's FASM (pmnmalo/Silinx#9385): exactly
# the one of Project X-Ray's database for its standard and its DRIVE (12 mA without one).
#   python3 drive-features.py <package_pins.csv> <design.xdc> <design.fasm>
import csv, re, sys

BOTH = 'LVCMOS33_LVTTL.DRIVE.'
# (LVCMOS33 at 12: every output of Vivado's bitstream of prjxray-db's artix7/harness/basys3/swbut)
FEATURE = {('LVCMOS33', 4): BOTH + 'I4', ('LVCMOS33', 8): BOTH + 'I12_I8', ('LVCMOS33', 12): BOTH + 'I12_I16', ('LVCMOS33', 16): 'LVCMOS33.DRIVE.I16',
           ('LVTTL', 4): BOTH + 'I4', ('LVTTL', 8): BOTH + 'I12_I8', ('LVTTL', 12): BOTH + 'I12_I8', ('LVTTL', 16): BOTH + 'I12_I16', ('LVTTL', 24): 'LVTTL.DRIVE.I24'}

pins = {r['pin']: r for r in csv.DictReader(open(sys.argv[1]))}
ports = {}
for prop, value, port in re.findall(r'^set_property (\w+) (\S+) \[get_ports \{(.+?)\}\]', open(sys.argv[2]).read(), re.M):
    ports.setdefault(port, {})[prop] = value
drives = {}
for tile, y, feature in re.findall(r'^(\w+)\.IOB_(Y[01])\.(\S*DRIVE\S*)', open(sys.argv[3]).read(), re.M):
    drives.setdefault((tile, y), []).append(feature)
outputs = [p for p in ports if re.match(r'led|seg|an|dp', p)]
bad = 0
for port in outputs:
    c, pin = ports[port], pins[ports[port]['LOC']]
    at = (pin['tile'], 'Y%d' % (int(re.search(r'Y(\d+)$', pin['site']).group(1)) % 2))
    want, got = FEATURE[c['IOSTANDARD'], int(c.get('DRIVE', 12))], drives.pop(at, [])
    if got != [want]:
        print(f"{port} ({c['IOSTANDARD']}, DRIVE {c.get('DRIVE', 'not given')}): {' '.join(got) or 'no drive'}, not {want}")
        bad += 1
if drives:
    print(f'drives on no output: {drives}')
    bad += 1
if not bad:
    print(f'{len(outputs)} outputs at their drive')
sys.exit(1 if bad or not outputs else 0)
