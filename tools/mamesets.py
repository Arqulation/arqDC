#!/usr/bin/env python3
# mamesets.py MAME_SEGA_DIR OUT: the arcade sets' table (src/board/sets.inc) from MAME's Atomiswave and
# NAOMI drivers (dc_atomiswave.cpp and naomi.cpp, LGPL-2.1+): for each set the ROMs it loads, where, and
# how, by CRC-32; its board and key; a GD-ROM set's disc image's name; the BIOS files of each system.
# Neither titles nor set names go into the table: a set is found by the CRCs its zip holds.
#
# The ROM macros are read as MAME's romload does: ROM_REGION opens a region, ROM_LOAD and its forms load
# a file into it (ROM_CONTINUE goes on with the file's next part, ROM_RELOAD loads it again), ROM_COPY
# copies within, ROM_PARAMETER gives the board its key, and #define'd blocks (the BIOS lists) are expanded.
import re
import sys

src, out = sys.argv[1], sys.argv[2]

# The regions kept (others, such as I/O boards' and network boards' ROMs, aren't emulated)
REGIONS = {'maincpu': 'BIOS', 'awflash': 'BIOS', 'rom_board': 'ROM', 'pic': 'PIC', 'pic_readout': 'PIC',
           'main_eeprom': 'EEPROM', 'naomibd_eeprom': 'BD_EEPROM'}
# The machines: system and cartridge board
MACHINES = {
    'aw1c': ('ATOMISWAVE', 'AW'), 'aw2c': ('ATOMISWAVE', 'AW'), 'aw4c': ('ATOMISWAVE', 'AW'),
    'naomi': ('NAOMI', 'ROM'), 'naomim1': ('NAOMI', 'M1'), 'naomim1_hop': ('NAOMI', 'M1'),
    'naomim2': ('NAOMI', 'M2'), 'naomim2_gun': ('NAOMI', 'M2'), 'naomim2_kb': ('NAOMI', 'M2'),
    'naomim4': ('NAOMI', 'M4'), 'naomigd': ('NAOMI', 'GD'), 'naomigd_kb': ('NAOMI', 'GD'),
    'naomi2m1': ('NAOMI2', 'M1'), 'naomi2m2': ('NAOMI2', 'M2'), 'naomi2m4': ('NAOMI2', 'M4'),
    'naomi2gd': ('NAOMI2', 'GD'),
}
# The controls, from the machine and its input ports
CONTROLS = {'aw1w': 'WHEEL', 'aw4c': 'FOUR', 'naomim2_gun': 'GUN', 'naomim2_kb': 'KEYBOARD',
            'naomigd_kb': 'KEYBOARD', 'naomim1_hop': 'HOPPER'}
# The kart cabinets with a magnetic card reader/writer on the CPU's serial port (Flycast's notes), and
# the driving cabinets with the card reader/writer/dispenser there (the GD-ROM sets and their clones)
KART = {'clubkrt', 'clubkrta', 'clubkrtc', 'clubkrto'}
# a Dreamcast controller with a microphone on Maple port B (Flycast's notes)
MICROPHONE = {'kingrt66'}
# a floor mat on the I/O board (Flycast's notes)
FLOOR_MAT = {'soulsurf'}
DRIVE_CARDS = {'initd', 'initdexp', 'initdv2j', 'initdv3j', 'initdv3e', 'inidv3cy'}
# The NAOMI's analog channels: what each input's ports A0-A7 are (PORT_INCLUDE followed, a later port
# of the same name in place of an earlier one), a byte each in the table: the kind (romset.h's
# BOARD_ANALOG_*), H'10 the second player's, H'20 reversed
ANALOG = {'IPT_PADDLE': 'WHEEL', 'IPT_PEDAL': 'ACCEL', 'IPT_PEDAL2': 'BRAKE', 'IPT_AD_STICK_X': 'X', 'IPT_AD_STICK_Y': 'Y',
          'IPT_AD_STICK_Z': 'Z', 'IPT_LIGHTGUN_X': 'GUN_X', 'IPT_LIGHTGUN_Y': 'GUN_Y'}
ANALOG_CODE = {'WHEEL': 1, 'ACCEL': 2, 'BRAKE': 3, 'X': 4, 'Y': 5, 'Z': 6, 'GUN_X': 7, 'GUN_Y': 8}
# The cabinets with an 837-13938 encoder board before the 837-13551, as the driver's notes on the games
# say (its machines don't). A medal game among them keeps its hopper: the hopper board is found by the
# protocol the game speaks to it.
ROTARY = {'otrigger', 'shootpl', 'shootplm', 'shootplmp', 'kick4csh', 'dygolf', 'dygolfp'}
# the encoder board's first and third encoders on two turntables a motor turns
TURNTABLE = {'crackndj', 'crakndj2'}


def clean(text):
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    text = re.sub(r'//[^\n]*', '', text)
    return text


def number(s):
    s = s.strip()
    return int(s, 0)


def args(call):
    # the arguments of a macro call, split at commas outside parentheses and quotes
    out, depth, cur, q = [], 0, '', False
    for c in call:
        if c == '"':
            q = not q
        if not q and c == '(':
            depth += 1
        if not q and c == ')':
            depth -= 1
        if not q and c == ',' and depth == 0:
            out.append(cur.strip())
            cur = ''
        else:
            cur += c
    out.append(cur.strip())
    return out


def calls(text):
    # each MACRO(...) at the top level, in order
    i = 0
    while True:
        m = re.compile(r'\b([A-Z][A-Z0-9_]*)\s*\(').search(text, i)
        if not m:
            return
        depth, j = 1, m.end()
        while depth and j < len(text):
            depth += text[j] == '('
            depth -= text[j] == ')'
            j += 1
        yield m.group(1), text[m.end():j - 1]
        i = j


def read(path):
    text = open(path, encoding='latin-1').read()
    # #defines with their continuation lines, expanded where they're used (no parameters but the one)
    defines = {}
    for m in re.finditer(r'^#define\s+([A-Z0-9_]+)\s*(\([^)]*\))?\s*((?:.*\\\n)*.*)$', text, re.M):
        if m.group(2):
            continue
        defines[m.group(1)] = clean(m.group(3).replace('\\\n', ' '))
    text = clean(text)
    for _ in range(3):
        for name, body in defines.items():
            if name.endswith('_BIOS') or name.endswith('_EEPROM') or name.endswith('_EEPROM_NO_BD'):
                text = re.sub(r'\b' + name + r'\b(?!\s*\()', lambda _: body, text)
    return text


def sets(text):
    found = {}
    for m in re.finditer(r'ROM_START\s*\(\s*(\w+)\s*\)(.*?)ROM_END', text, re.S):
        name, body = m.group(1), m.group(2)
        regions, roms, params, biosRegions = {}, [], {}, {}
        region, last, disk = None, None, None
        for macro, a in calls(body):
            p = args(a)
            if macro == 'ROM_SYSTEM_BIOS':
                # the BIOS's region, by its description: the bits of the cartridge header's region byte
                text = p[2]
                biosRegions[number(p[0])] = sum(bit for word, bit in (('(Japan', 1), ('(USA', 2), ('(Export', 4), ('(Korea', 8),
                                                                     ('(Australia', 16)) if word in text)
            elif macro.startswith('ROM_REGION'):
                region = p[1].strip('"')
                flags = p[2] if len(p) > 2 else '0'
                regions[region] = (number(p[0]), 0xFF if 'ERASEFF' in flags else 0)
            elif macro in ('ROM_LOAD', 'ROM_LOAD16_WORD_SWAP', 'ROM_LOAD32_WORD', 'ROM_LOAD16_WORD', 'ROMX_LOAD',
                           'ROM_LOAD16_WORD_SWAP_BIOS', 'ROM_LOAD16_BYTE', 'ROM_LOAD32_WORD_SWAP'):
                bios = None
                how = {'ROM_LOAD': 'PLAIN', 'ROM_LOAD16_WORD': 'PLAIN', 'ROM_LOAD16_WORD_SWAP': 'SWAP',
                       'ROM_LOAD32_WORD': 'WORD32', 'ROM_LOAD16_BYTE': 'BYTE16', 'ROM_LOAD32_WORD_SWAP': 'WORD32_SWAP'}.get(macro)
                if macro == 'ROM_LOAD16_WORD_SWAP_BIOS':
                    # (these drivers define it as ROM_GROUPWORD alone: as it is, on a little-endian CPU)
                    bios, p, how = number(p[0]), p[1:], 'PLAIN'
                if macro == 'ROMX_LOAD':
                    flags = p[4]
                    how = 'SWAP' if 'ROM_REVERSE' in flags else 'PLAIN'
                    b = re.search(r'ROM_BIOS\s*\(\s*(\d+)', flags)
                    bios = int(b.group(1)) if b else None
                crc = re.search(r'CRC\s*\(\s*([0-9a-fA-F]+)\s*\)', a)
                if not crc:
                    last = None  # NO_DUMP
                    continue
                last = dict(region=region, crc=int(crc.group(1), 16), offset=number(p[1]), length=number(p[2]), source=0,
                            how=how, bios=bios)
                roms.append(last)
            elif macro == 'ROM_CONTINUE' and last:
                last = dict(last, offset=number(p[0]), source=last['source'] + last['length'], length=number(p[1]))
                roms.append(last)
            elif macro == 'ROM_RELOAD' and last:
                last = dict(last, offset=number(p[0]), source=0, length=number(p[1]))
                roms.append(last)
            elif macro == 'ROM_COPY':
                roms.append(dict(region=region, crc=0, offset=number(p[2]), length=number(p[3]), source=number(p[1]),
                                 how='COPY', bios=None, src=p[0].strip('"')))
            elif macro == 'DISK_REGION':
                region = p[0].strip('"')
            elif (macro == 'DISK_IMAGE_READONLY' or macro == 'DISK_IMAGE') and region == 'gdrom':
                disk = p[0].strip('"')  # (the GD-ROM's; a set may have another disk, a motion seat's)
            elif macro == 'ROM_PARAMETER':
                params[p[0].strip('"').lstrip(':')] = p[1].strip('"')
        found[name] = dict(regions=regions, roms=roms, params=params, biosRegions=biosRegions, disk=disk)
    return found


def inputs(text):
    blocks = {}
    for m in re.finditer(r'INPUT_PORTS_START\s*\(\s*(\w+)\s*\)(.*?)INPUT_PORTS_END', text, flags=re.S):
        blocks[m.group(1)] = m.group(2)

    def ports(name, seen=()):
        out = {}
        if name not in blocks or name in seen:
            return out
        port = None
        for line in blocks[name].split('\n'):
            inc = re.search(r'PORT_INCLUDE\s*\(\s*(\w+)\s*\)', line)
            if inc:
                out.update(ports(inc.group(1), seen + (name,)))
                continue
            start = re.search(r'PORT_START\s*\(\s*"(\w+)"\s*\)', line)
            if start:
                port = start.group(1)
                if re.fullmatch(r'A[0-7]', port):
                    out[port] = 0
                continue
            if port and re.fullmatch(r'A[0-7]', port) and not out[port]:
                kind = re.search(r'\b(IPT_\w+)', line)
                if kind and kind.group(1) in ANALOG:
                    player = re.search(r'PORT_PLAYER\s*\(\s*(\d)', line)
                    out[port] = (ANALOG_CODE[ANALOG[kind.group(1)]] | (0x10 if player and player.group(1) == '2' else 0)
                                 | (0x20 if 'PORT_REVERSE' in line else 0))
        return out

    layout = {}
    for name in blocks:
        p = ports(name)
        layout[name] = sum(p.get('A%d' % c, 0) << (8 * c) for c in range(8))
    return layout


def games(text):
    out = {}
    for m in re.finditer(r'\bGAME\s*\(([^;]*?)\)\s*(?://[^\n]*)?\n', text):
        p = args(m.group(1))
        out[p[1]] = dict(parent=p[2], machine=p[3], input=p[4])
    return out


rows = []
layouts = {}
for f in ('dc_atomiswave.cpp', 'naomi.cpp'):
    text = read(src + '/' + f)
    s, g = sets(text), games(text)
    if f == 'naomi.cpp':
        layouts = inputs(clean(text))
    for name, d in s.items():
        if name not in g:
            continue
        rows.append((f, name, d, g[name]))

# Each BIOS set (MAME's BIOS roots: a system can have several, such as a game's own BIOS board), numbered
# within its system; a BIOS's number is 64 times its set's and its own
parents = {name: game['parent'] for f, name, d, game in rows}
roots, rootCount = {}, {}
for f, name, d, game in rows:
    if game['parent'] == '0':
        # (MAME runs the NAOMI 2's BIOS set on the NAOMI's machine)
        sysname = 'ATOMISWAVE' if f == 'dc_atomiswave.cpp' else 'NAOMI2' if name == 'naomi2' else MACHINES.get(game['machine'], ('NAOMI',))[0]
        roots[name] = (sysname, rootCount.get(sysname, 0))
        rootCount[sysname] = rootCount.get(sysname, 0) + 1


def root(name):
    for _ in range(8):
        if parents.get(name, '0') == '0':
            return roots.get(name, (None, 0))[1]
        name = parents[name]
    return 0


bioses, table, romlist, biosRegions = [], [], [], []
for f, name, d, game in rows:
    machine = game['machine']
    if game['parent'] == '0':
        # a BIOS set: its files, each with its index
        sysname, k = roots[name]
        for r in d['roms']:
            if REGIONS.get(r['region']) in ('BIOS', 'EEPROM', 'BD_EEPROM'):
                r = dict(r, bios=None if r['bios'] is None else 64 * k + r['bios'])
                bioses.append((sysname, r))
        for n, mask in sorted(d['biosRegions'].items()):
            biosRegions.append((sysname, 64 * k + n, mask))
        continue
    if machine not in MACHINES:
        continue
    system, board = MACHINES[machine]
    controls = CONTROLS.get(game['input'], CONTROLS.get(machine, 'STICKS'))
    if name in ROTARY or game['parent'] in ROTARY:
        controls = 'ROTARY'
    if name in TURNTABLE or game['parent'] in TURNTABLE:
        controls = 'TURNTABLE'
    if name in KART:
        controls = 'KART'
    if name in DRIVE_CARDS or game['parent'] in DRIVE_CARDS:
        controls = 'DRIVE_CARDS'
    if name in MICROPHONE or game['parent'] in MICROPHONE:
        controls = 'MICROPHONE'
    if name in FLOOR_MAT or game['parent'] in FLOOR_MAT:
        controls = 'FLOOR_MAT'
    analog = layouts.get(game['input'], 0) if system != 'ATOMISWAVE' else 0
    size, fill = d['regions'].get('rom_board', (0, 0))
    params = d['params']
    key = params.get('rom_board:key') or params.get('rom_board:segam2crypt:key') or '0'
    rid = params.get('rom_board:id', '0')
    first = len(romlist)
    for r in d['roms']:
        region = REGIONS.get(r['region'])
        if not region or region == 'BIOS':
            continue
        romlist.append((region, r))
    table.append(dict(system=system, board=board, controls=controls, analog=analog, disk=d['disk'], size=size, fill=fill, key=int(key, 16) & 0xFFFFFFFF,
                      id=int(rid, 16) & 0xFFFFFFFF, first=first, count=len(romlist) - first, root=root(name), name=name))

# the same BIOS file listed twice by one BIOS goes in once (a file several BIOS sets share goes in once
# for each, as an entry names one BIOS)
seen, blist = set(), []
for sysname, r in bioses:
    k = (sysname, r['crc'], r['offset'], r['source'], r['region'], r['bios'])
    if k not in seen:
        seen.add(k)
        blist.append((sysname, r))


def rom(region, r):
    return '\t{ 0x%08X, 0x%07X, 0x%07X, 0x%07X, BOARD_REGION_%s, BOARD_LOAD_%s, %d },\n' % (
        r['crc'], r['offset'], r['length'], r['source'], region, r['how'], -1 if r['bios'] is None else r['bios'])


with open(out, 'w') as o:
    o.write('// Generated by tools/mamesets.py from MAME\'s Atomiswave and NAOMI drivers (dc_atomiswave.cpp and\n'
            '// naomi.cpp, LGPL-2.1+, copyright their authors: their ROM lists, CRCs, board types and keys).\n'
            '// Not to be edited: run the tool again.\n\n')
    o.write('static const struct BoardRom boardBiosRoms[] = {\n')
    for sysname, r in blist:
        o.write(rom(REGIONS[r['region']], r).replace('\t{', '\t{ DC_SYSTEM_%s,' % sysname, 1))
    o.write('};\n\n// Each BIOS\'s region (the cartridge header\'s region bits: 1 Japan, 2 USA, 4 export, 8 Korea, 16 Australia;\n'
            '// 0 for none of them)\nstatic const struct BoardBiosRegion boardBiosRegions[] = {\n')
    for sysname, n, mask in biosRegions:
        o.write('\t{ DC_SYSTEM_%s, %d, 0x%02X },\n' % (sysname, n, mask))
    o.write('};\n\nstatic const struct BoardRom boardRoms[] = {\n')
    for region, r in romlist:
        o.write(rom(region, r).replace('\t{', '\t{ 0,', 1))
    o.write('};\n\nstatic const struct BoardSet boardSets[] = {\n')
    for t in table:
        o.write('\t{ DC_SYSTEM_%s, BOARD_%s, BOARD_CONTROLS_%s, 0x%02X, %d, 0x%08X, 0x%08X, 0x%08X, %d, %d, 0x%016X, %s, "%s" },\n' % (
            t['system'], t['board'], t['controls'], t['fill'], t['root'], t['size'], t['key'], t['id'], t['first'], t['count'],
            t['analog'], '"%s"' % t['disk'] if t['disk'] else 'NULL', t['name']))
    o.write('};\n')
print('%d sets, %d ROM entries, %d BIOS entries' % (len(table), len(romlist), len(blist)))
