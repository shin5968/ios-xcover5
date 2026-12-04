#!/usr/bin/env python3
"""The device tree (Apple's format) for a phone that S-Boot starts: the same tree loader/mtkloader.c's
build_device_tree() makes in memory, made here instead from the board's files, since the S-Boot loader
(loader/sboot/) only copies what it is given.

usage: mkadt.py BOARD OUT.adt [--cpus N] [--seed HEX]

Everything comes from devices/BOARD/board.toml ([sboot], [display]) and soc/SOC.toml ([platform]):
the kernel's RAM, the cores by their MPIDR, the GIC (gic-version 2 for a GIC-400), the window over the
peripherals. The root's and /product's identity are the reference phone's, from loader/identity.h.
"""
import argparse
import os
import re
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1].parent
sys.path.insert(0, str(ROOT / 'tools'))
import boards  # noqa: E402

TIMEBASE_DEFAULT = 26000000             # the Exynos 850's arch timer (dt timer clock-frequency)
NVRAM_BANK_SIZE = 0x2000


class Writer:
    """Nodes and properties in the order they are written, as mtkloader.c's dt_writer has them."""

    def __init__(self):
        self.stack = []
        self.root = None

    def begin(self, name):
        node = {'props': [], 'children': []}
        if self.stack:
            self.stack[-1]['children'].append(node)
        else:
            self.root = node
        self.stack.append(node)
        self.prop('name', name.encode() + b'\0')

    def end(self):
        self.stack.pop()

    def prop(self, name, value):
        if len(name) >= 32:
            raise ValueError(name)
        self.stack[-1]['props'].append((name, bytes(value)))

    def s(self, name, text):
        self.prop(name, text.encode() + b'\0')

    def u32(self, name, value):
        self.prop(name, struct.pack('<I', value))

    def u64(self, name, *values):
        self.prop(name, struct.pack('<%dQ' % len(values), *values))

    def padded(self, name, text, size):
        self.prop(name, text.encode().ljust(size, b'\0')[:size])

    def blob(self):
        def one(node):
            out = struct.pack('<II', len(node['props']), len(node['children']))
            for name, value in node['props']:
                out += name.encode().ljust(32, b'\0') + struct.pack('<I', len(value))
                out += value + b'\0' * (-len(value) % 4)
            for child in node['children']:
                out += one(child)
            return out
        return one(self.root)


def identity(path):
    """loader/identity.h: {table: [(name, bytes)]} for identity_root, identity_product, identity_haptics."""
    text = path.read_text()
    tables = {}
    for table in ('root', 'product', 'haptics'):
        props = re.search(r'identity_%s\[\] = \{(.*?)\n\};' % table, text, re.S)
        data = re.search(r'identity_%s_data\[\] = \{(.*?)\};' % table, text, re.S)
        if not props or not data:
            raise SystemExit(f'{path}: no identity_{table}')
        raw = bytes(int(v, 16) for v in re.findall(r'0x[0-9a-fA-F]{2}', data.group(1)))
        tables[table] = [(n, raw[int(o):int(o) + int(l)])
                         for n, o, l in re.findall(r'\{ "([^"]+)", (\d+), (\d+) \}', props.group(1))]
    return tables


def identity_props(w, props):
    for name, value in props:
        if name == 'artwork-display-gamut':
            value = b'sRGB\0'                   # (the panel is sRGB, as mtkloader.c says)
        elif name == 'artwork-device-subtype':
            value = struct.pack('<I', 2436)     # the reference phone's class, which the display driver reports
        w.prop(name, value)


def nvram_image():
    """An empty CHRP NVRAM bank (mtkloader.c's build_nvram_image): IOKit needs one."""
    image = bytearray(NVRAM_BANK_SIZE)

    def header(at, sig, size, name):
        blocks = size // 16
        h = bytearray(16)
        h[0] = sig
        h[2], h[3] = blocks & 0xff, blocks >> 8
        h[4:4 + len(name)] = name.encode()
        total = h[0] + sum(h[2:16])
        while total > 0xff:
            total = (total & 0xff) + (total >> 8)
        h[1] = total
        image[at:at + 16] = h

    header(0, 0x5a, 0x20, 'nvram')
    header(0x20, 0x70, NVRAM_BANK_SIZE - 0x20, 'common')
    image[20:24] = struct.pack('<I', 1)
    lo, hi = 1, 0
    for b in image[20:]:
        lo = (lo + b) % 65521
        hi = (hi + lo) % 65521
    image[16:20] = struct.pack('<I', hi << 16 | lo)
    return bytes(image)


def build(board_name, cpus=None, seed=None, ramdisk1=False, mem=None):
    socs, all_boards = boards.load()
    if board_name not in all_boards:
        raise SystemExit(f'mkadt.py: no board {board_name!r} (devices/*/board.toml)')
    board = all_boards[board_name]
    soc = socs[board['soc']]
    sboot, platform = board.get('sboot'), soc['platform']
    if sboot is None:
        raise SystemExit(f'mkadt.py: {board_name} has no [sboot] section: not a phone S-Boot starts')
    mpidr = platform.get('mpidr') or [core << platform['core_shift'] for core in range(platform['cores'])]
    count = cpus or board.get('boot', {}).get('cpus', len(mpidr))
    ident = identity(ROOT / 'loader/identity.h')
    serial = os.environ.get('XNU_SERIAL', 'HAKIOS0000000000')
    timebase = TIMEBASE_DEFAULT
    if mem is not None and not 0x40000000 < mem <= sboot['xnu_size']:
        raise SystemExit(f'mkadt.py: --mem {mem:#x}: more than 1 GiB (or 4 KB pages) and at most [sboot] xnu_size')

    w = Writer()
    w.begin('device-tree')
    identity_props(w, ident['root'])
    w.s('platform-name', 't8015')
    w.padded('serial-number', serial, 32)
    w.padded('mlb-serial-number', serial + 'MLB', 32)
    w.padded('model-number', 'MQAC2', 32)
    w.padded('region-info', 'LL/A', 32)
    w.padded('regulatory-model-number', 'A1865', 32)
    w.u32('#address-cells', 2)
    w.u32('#size-cells', 2)

    w.begin('chosen')
    w.s('darwin-board', board_name)
    w.prop('random-seed', seed or os.urandom(64))
    w.u64('dram-base', sboot['xnu_base'])
    w.u64('dram-size', mem or sboot['xnu_size'])     # the loader takes the kernel's RAM from here
    w.u32('debug-enabled', 1)
    w.u32('display-scale', 3)              # the reference phone's: 1125 x 2436 pixels are 375 x 812 points (2 laid it out as 562 wide, everything two thirds the size)
    w.u32('display-rotation', 0)
    w.s('psci-method', platform['psci'])
    # the kernel's log, kept over a reboot for the loader to show (bsd/dev/hakios_ramlog.c)
    w.u64('hakios-ramlog', sboot['log_kernel'], sboot['log_size'])
    if 'smp_trampoline' in sboot:
        w.u64('psci-entry-trampoline', sboot['smp_trampoline'])
    w.u64('unique-chip-id', 0x000052445730001)
    w.u32('chip-id', 0x8015)
    w.u32('board-id', 0x06)
    w.prop('mac-address-wifi0', bytes([0x02, 0x58, 0x43, 0x35, 0x00, 0x01]))
    w.prop('mac-address-bluetooth0', bytes([0x02, 0x58, 0x43, 0x35, 0x00, 0x02]))
    w.prop('boot-manifest-hash', b'hakios'.ljust(48, b'\0'))
    w.prop('software-behavior', bytes(16))
    w.s('firmware-version', 'iBoot-8422.100.650')
    for name, value in (('certificate-production-status', 1), ('certificate-security-mode', 1),
                        ('effective-production-status-ap', 1), ('effective-security-mode-ap', 1),
                        ('secure-boot', 1), ('production-cert', 1), ('development-cert', 0)):
        w.u32(name, value)
    if 'panic_log' in sboot:
        w.u32('embedded-panic-log-size', sboot['panic_log_size'])
    w.u32('nvram-bank-size', NVRAM_BANK_SIZE)
    w.u32('nvram-bank-count', 1)
    w.u32('nvram-current-bank', 0)
    w.prop('nvram-proxy-data', nvram_image())
    w.begin('memory-map')
    if ramdisk1:
        # the small root image (/dev/md1, mounted on /hakios): the loader writes where it put it
        w.u64('RAMDisk1', 0, 0)
    w.end()
    w.end()

    w.begin('defaults')
    w.u32('kern.vm_compressor', 2)
    w.end()
    w.begin('product')
    identity_props(w, ident['product'])
    w.begin('haptics')
    identity_props(w, ident['haptics'])
    w.end()
    w.end()
    w.begin('options')
    w.end()
    # The phone's buttons as the system's device tree names them (MobileGestalt and SpringBoard read
    # IODeviceTree:/buttons): volume up, volume down, the side button; no Home button (type 2). The older
    # XCover5 tree's tree had this node and its volume and side buttons worked; without it the HID events
    # arrive (boot41: "key 0xe9 down (1 clients)") and nothing happens.
    w.begin('buttons')
    w.prop('button-names', b'volup\0voldown\0hold\0')
    w.u32('home-button-type', 2)
    w.u32('opposed-power-vol-buttons', 1)
    w.end()
    if 'panic_log' in sboot:
        w.begin('pram')
        w.u64('reg', sboot['panic_log'], sboot['panic_log_size'])
        w.end()

    w.begin('cpus')
    for i in range(count):
        w.begin(f'cpu{i}')
        w.s('device_type', 'cpu')
        w.s('state', 'running' if i == 0 else 'waiting')
        w.u32('reg', mpidr[i])
        w.u32('cpu-id', i)
        w.u64('timebase-frequency', timebase)
        w.u64('fixed-frequency', timebase)
        w.u64('clock-frequency', 2002000000)
        w.u64('bus-frequency', 100000000)
        w.u64('memory-frequency', 100000000)
        w.u64('peripheral-frequency', timebase)
        if platform['big_cores'] and i not in platform['big_cores']:
            w.u32('small-core', 1)
        w.end()
    w.end()

    io_base = platform['io_base']
    w.begin('arm-io')
    w.s('device_type', board_name)
    w.u64('ranges', 0, io_base, platform['io_size'])
    w.u32('#address-cells', 2)
    w.u32('#size-cells', 2)
    w.begin('gic')
    w.s('device_type', 'interrupt-controller')
    if platform.get('gic_version', 'v3') == 'v2':
        w.s('compatible', 'arm,gic-400')
        w.u32('gic-version', 2)
        # absolute: the kernel takes a value of 0x01000000 and up as an address, a smaller one as an offset in
        # arm-io's window (gic_v2_irq.c), and this window's offsets are larger than that
        w.u64('reg', platform['gic_dist'], 0x1000, platform['gic_cpu'], 0x2000)
    else:
        w.s('compatible', 'arm,gic-v3')
        w.u64('reg', platform['gic_dist'] - io_base, 0x10000, platform['gic_redist'] - io_base, 0x100000)
    w.end()
    # launchd starts wifid only on a tree with a node "wlan" (its job's _LimitLoadToDeviceTree)
    w.begin('wlan')
    w.s('device_type', 'wlan')
    w.s('compatible', f'{board_name},wlan')
    w.prop('local-mac-address', bytes([0x02, 0x58, 0x43, 0x35, 0x00, 0x01]))
    w.end()
    w.end()
    w.end()
    return w.blob()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('board')
    ap.add_argument('out', type=Path)
    ap.add_argument('--cpus', type=int, help='how many cores the tree offers (default: [boot] cpus, else all)')
    ap.add_argument('--seed', help='the random seed, 64 bytes in hex (default: random)')
    ap.add_argument('--ramdisk1', action='store_true', help='a /chosen/memory-map "RAMDisk1" for the loader to fill in')
    ap.add_argument('--mem', type=lambda v: int(v, 0),
                    help="the kernel's RAM from [sboot] xnu_base, less than [sboot] xnu_size (default: all of it)")
    a = ap.parse_args()
    blob = build(a.board, a.cpus, bytes.fromhex(a.seed) if a.seed else None, a.ramdisk1, a.mem)
    a.out.write_bytes(blob)
    print(f'{a.out}: {len(blob)} bytes')


if __name__ == '__main__':
    main()
