#!/usr/bin/env python3
"""What iOS writes to the iPad mini's CS42L81 codec, computed by iOS's own code.

    KC841=build/firmware/kernelcache.12H321.macho python3 tools/audio/p105-cs42l81-emu.py \\
        [--adt build/firmware/DeviceTree.dec] [--json OUT] [method...]

(from devices/a5; needs unicorn and capstone.)

AppleCS42L81Audio (com.apple.driver.AppleCS42L81Audio, loaded at 0x80784000
in the 12H321 p105 kernelcache) is an AppleEmbeddedAudio (0x8075b000; the
same binary as K93's, 0x1a4000 lower) with an SPI register interface. Its
methods run here in unicorn, as tools/audio/k93-cs42l63-emu.py does for the
iPad 2's CS42L63:

  - the SPI nub at +0xb4 is a stand-in. Its transfer method, vt+0x35c (nub,
    tx, txlen, rx, rxlen), decodes the 4-byte frame (0x6c write / 0x6d read,
    page, offset | 0x80 auto-increment, count - 1) and answers from a
    register model seeded with page 0 as iBoot leaves it;
  - the provider's getProperty answers from the real ADT node
    (/arm-io/spi2/audio-codec);
  - external calls (the kernel, other kexts) are logged and return 0, or
    a fresh stand-in object for calls that return one; IOSleep, IODelay and
    the base's sleep are logged as delays;
  - the base's control accessors are answered from a dict, as on K93.

Nothing touches the iPad.
"""
import argparse
import json
import os
import struct
import sys

from unicorn import Uc, UcError, UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_CODE, UC_PROT_ALL
from unicorn.arm_const import *

HERE = os.path.dirname(os.path.abspath(__file__))
os.environ.setdefault('KC841', os.path.join(HERE, '..', '..', 'build', 'firmware', 'kernelcache.12H321.macho'))
sys.path.insert(0, os.path.join(HERE, '..', 'iosgpu'))
import kctool as k  # noqa: E402

ap = argparse.ArgumentParser()
ap.add_argument('--adt', default=os.path.join(HERE, '..', '..', 'build', 'firmware', 'DeviceTree.dec'))
ap.add_argument('--json')
ap.add_argument('--sh', help='write the register writes as a replay script for cs42l81-spi.sh')
ap.add_argument('--trace', action='store_true', help='log every external call')
ap.add_argument('--rate', type=int, default=48000, help='sample rate the base reports')
ap.add_argument('methods', nargs='*')
opt = ap.parse_args()

# --- addresses (12H321, p105) ----------------------------------------------------
CODEC_VT = 0x80788128
EA = 0x1a4000                     # K93 AppleEmbeddedAudio - p105 AppleEmbeddedAudio
F = {
    'probe':           0x80784f1c,   # vt+0x4a8
    'parse':           0x80784a18,   # the ADT parser
    'initHardware':    0x80784f60,   # vt+0x3a8 (1: wake, else cold)
    'powerDown':       0x8078636c,   # vt+0x3ac
    'setOutputActive': 0x80786510,   # vt+0x3b0 (on)
    'setInputActive':  0x80786504,   # vt+0x3b4 (on)
    'setSampleRate':   0x807865f4,   # vt+0x3c4 (rate 32.32: low word, high word = Hz)
    'route':           0x80786784,   # output routing (from setSampleRate and others)
    'controlChanged':  0x80786f40,   # vt+0x488 (id, value), after the value is stored
}
GET_CONTROL = 0x809009cc - EA
GET_VALUE = 0x80900a7c - EA
GET_SEL_ITEM = 0x80900aa0 - EA
GET_SEL_COUNT = 0x80900af8 - EA
SET_VALUE = 0x80900b9c - EA
CTRL_NOTIFY = 0x80900bb4 - EA
IS_RUNNING = 0x80900c3c - EA
SLEEP_MS = 0x809008e4 - EA
MCLK_FREQ = 0x80901424 - EA
MCLK_ENABLE = 0x80901464 - EA
GET_RATE = 0x8075cbbc            # vt+0x418: the stream's rate, 32.32 fixed point (r1:r0)
MCLK_HZ = None                    # read from initHardware's literal below

# code run in unicorn: AppleEmbeddedAudio, AppleCSEmbeddedAudio, AppleCS42L81Audio
RUN = [(0x8075b000, 0x8076c000), (0x80776000, 0x80784000), (0x80784000, 0x8078d000)]


def _kernel_symbols():
    d, off, syms = k.D, 28, {}
    for _ in range(struct.unpack_from('<I', d, 16)[0]):
        cmd, csz = struct.unpack_from('<II', d, off)
        if cmd == 2:
            symoff, nsyms, stroff, _ = struct.unpack_from('<4I', d, off + 8)
            for i in range(nsyms):
                sx, _, _, _, val = struct.unpack_from('<IBBhI', d, symoff + 12 * i)
                if val:
                    syms.setdefault(val & ~1, d[stroff + sx:stroff + sx + 200].split(b'\0')[0].decode('latin1'))
        off += csz
    return syms


KSYMS = _kernel_symbols()
KADDR = {v: a for a, v in KSYMS.items()}


def ksym(name):
    return KADDR[name]


K_IOSLEEP = ksym('_IOSleep')
K_IODELAY = ksym('_IODelay')
K_SAFECAST = ksym('__ZN15OSMetaClassBase12safeMetaCastEPKS_PK11OSMetaClass')
K_PANIC = ksym('_panic')
K_GETPROVIDER = ksym('__ZNK9IOService11getProviderEv')
K_GETPROP1 = ksym('__ZNK15IORegistryEntry11getPropertyEPKc')
K_IOLOG = ksym('_IOLog')
K_NEWS = [a for a, n in KSYMS.items() if n in ('__Znwm', '__Znam', '__ZN8OSObjectnwEm', '_IOMalloc', '_kalloc')]


# --- the ADT node ----------------------------------------------------------------
def adt_nodes(path):
    data = open(path, 'rb').read()
    out = []

    def parse(off, p):
        nprops, nchild = struct.unpack_from('<II', data, off)
        off += 8
        props = {}
        for _ in range(nprops):
            name = data[off:off + 32].split(b'\0')[0].decode('latin1')
            off += 32
            ln = struct.unpack_from('<I', data, off)[0] & 0x7fffffff
            off += 4
            props[name] = data[off:off + ln]
            off += (ln + 3) & ~3
        nm = props.get('name', b'?').split(b'\0')[0].decode('latin1')
        q = p + '/' + nm
        out.append((q, props))
        for _ in range(nchild):
            off = parse(off, q)
        return off
    parse(0, '')
    return dict(out)


NODES = adt_nodes(opt.adt)
ADT_PROPS = NODES['/device-tree/arm-io/spi2/audio-codec']

# --- the machine -----------------------------------------------------------------
HEAP, HEAP_SZ = 0x10000000, 0x01000000
STACK, STACK_SZ = 0x20000000, 0x00100000
FAKE, FAKE_SZ = 0x30000000, 0x00800000
SENTINEL = 0x3ffff000

uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
for name, va, vs, fo, fs in k.SEGS:
    if vs == 0:
        continue
    base, end = va & ~0xfff, (va + vs + 0xfff) & ~0xfff
    try:
        uc.mem_map(base, end - base, UC_PROT_ALL)
    except UcError:
        pass
    if fs:
        uc.mem_write(va, k.D[fo:fo + min(fs, vs)])
uc.mem_map(HEAP, HEAP_SZ)
uc.mem_map(STACK, STACK_SZ)
uc.mem_map(FAKE, FAKE_SZ)
uc.mem_map(SENTINEL & ~0xfff, 0x1000)
heap_top = [HEAP]


def alloc(n):
    p = heap_top[0]
    heap_top[0] = (p + n + 15) & ~15
    uc.mem_write(p, b'\0' * n)
    return p


def u32(a):
    return struct.unpack('<I', uc.mem_read(a, 4))[0]


def w32(a, v):
    uc.mem_write(a, struct.pack('<I', v & 0xffffffff))


def reg(r):
    return uc.reg_read(r)


def args():
    sp = reg(UC_ARM_REG_SP)
    return [reg(UC_ARM_REG_R0), reg(UC_ARM_REG_R1), reg(UC_ARM_REG_R2), reg(UC_ARM_REG_R3),
            u32(sp), u32(sp + 4), u32(sp + 8)]


def ret(v=0):
    uc.reg_write(UC_ARM_REG_R0, v & 0xffffffff)
    uc.reg_write(UC_ARM_REG_PC, reg(UC_ARM_REG_LR))


def cstr(a, n=96):
    try:
        return uc.mem_read(a, n).split(b'\0')[0].decode('latin1')
    except Exception:
        return None


events = []


def ev(kind, **kw):
    kw['op'] = kind
    events.append(kw)


# --- stand-in objects --------------------------------------------------------------
fakes = []


def fake_obj(name, handler=None, size=0x200):
    n = len(fakes)
    fakes.append((name, handler))
    vt = alloc(0x1000)
    for i in range(0x400):
        w32(vt + 4 * i, (FAKE + n * 0x1000 + 4 * i) | 1)
    o = alloc(size)
    w32(o, vt)
    return o


def on_fake(mu, addr, size, _):
    n, slot = (addr - FAKE) >> 12, (addr - FAKE) & 0xfff
    name, handler = fakes[n]
    a = args()
    r = handler(slot, a) if handler else None
    if r is None:
        if opt.trace:
            ev('call', obj=name, slot=slot)
        r = 0
    ret(r)


# the register model: 16-bit addresses, page << 8 | offset
regs = {}
# the live chip, as iBoot leaves it (tools/audio/cs42l81-spi.sh read PP00 80);
# offset 0 of each page reads back the page number
PAGES = {
    0x00: '''00 42 a8 10 02 a1 21 00 77 00 a6 00 00 00 c0 0c 00 d0 0c 00 1f 1f 1f 1f 1f 1f 1f 1f 1f 1f 00 00
             00 00 1f 1f 1f 1f 1f 1f 1f 1f 1f 1f 07 e0 00 00''' + ' 00' * 64 + '''
             03 c0 11 02 03 1f 2f 16 d0 e0 fb 00 00 00 00 00''',
    0x01: '''01 3f 3f 3f 3f 03 00 04 08 33 09 19 1a 1b 1d 1e 1f 21 22 23 25 26 27 29 2a 2b 2d 2e 2f 31 32 02
             03 08 09 0c cc cc cc cc cc cc cc cc cc cc cc cc cc 01''',
    0x02: '''02 e0 00 c4 00 8c 00 00 00 00 00 00 00 00 00 04 00 0c 00 00 00 70 70 0f 00 00 c5 00 00 00 00 00
             28 00 0c 1e 1f 00 00 40 40 40 40 00 7f 00 18 0c 50 25 00 00 3f''',
    0x05: '''05 00 00 27 00 00 28 00 00 29 00 00 2a 00 00 2b 00 00 2c 00 00 2d 00 00 2e 00 00 2f 00 00 00 01
             ff 00 00 00 00 cc cc ff 00 1c 1c 1c 1c 1c 1c 1c 1c 1c 1c 1c 1c 1c 1c 1c 1c 1c 1c 1c 1c 02 1e 0c
             00 00 00 00 cd cd 00 00 00 00 00 01 04 00 00 a0 03''',
    0x99: '''99 00 40 40 04 04 40 40 80''',
    0xc8: '''c8 00 00 00 01 15 00 00 00 00 00 b4 04 00 3c 20 44 64 54 d1 b5 64 94 62 02 04 51 45 60 30 21 88
             80 00 00 00 00 84 00 01 20 a0 00 04 20 37 00 09 00 00 05 00 00 40 00 00 b4 86 06 00 0a b5 ad a0
             b5 40 00 03 18 6d 68 00 00 00 00 00 00 00 00 00 00 10 00 00 00 00 00 88 00 00 10 50 50 50 96 08
             00 00 00 00 18 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 20''',
    0xc9: '''c9 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
             00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 0c
             00 cc 00 00 00 00 00 00 00 07 14 81 00 00 00 00 00 01 40 00 00 00 00 00 00 00 00 06 11 36 00 00
             00 00 00 00 00 00 20 12 01 03 77 09 00 00 00 1e 5a 40 00 00 00 08 00 6c''',
}
for pg, txt in PAGES.items():
    for i, v in enumerate(bytes.fromhex(txt.replace('\n', ' ').replace(' ', ''))):
        regs[pg << 8 | i] = v


def model_read(r):
    return regs.get(r, 0)


# EMU_BT=reg,reg...: for writes to these registers, print the return addresses
# found on the stack that point into the codec kext (a rough backtrace)
BT_REGS = {int(x, 16) for x in filter(None, os.environ.get('EMU_BT', '').split(','))}


def backtrace(depth=0x400):
    sp = reg(UC_ARM_REG_SP)
    words = struct.unpack('<%dI' % (depth // 4), bytes(uc.mem_read(sp, depth)))
    return [w - 1 for w in words if w & 1 and 0x80770000 <= w < 0x80790000]


def spi(slot, a):
    if slot != 0x35c:
        return None
    _, tx, txlen, rx, rxlen = a[:5]
    t = bytes(uc.mem_read(tx, txlen)) if tx and txlen else b''
    if len(t) < 4:
        ev('spi?', tx=t.hex(), rxlen=rxlen)
        return 0
    cmd, page, off, n = t[0], t[1], t[2], t[3] + 1
    r0 = page << 8 | (off & 0x7f)
    inc = bool(off & 0x80)
    addrs = [r0 + i if inc else r0 for i in range(n)]
    if cmd == 0x6c:
        data = t[4:4 + n]
        for r, v in zip(addrs, data):
            regs[r] = v
            ev('w', reg=r, val=v)
            if BT_REGS and r in BT_REGS:
                print('bt w %04x <- %02x: %s' % (r, v, ' '.join('%#x' % x for x in backtrace())), file=sys.stderr)
    elif cmd == 0x6d:
        data = bytes(model_read(r) for r in addrs)
        for r, v in zip(addrs, data):
            ev('r', reg=r, val=v)
        buf = rx if rx else tx
        uc.mem_write(buf + 4, data)
    else:
        ev('spi?', tx=t.hex(), rxlen=rxlen)
    return 0


# properties as OSData stand-ins
prop_objs = {}


def osdata(name, data):
    buf = alloc(max(len(data), 4))
    uc.mem_write(buf, data)

    def h(slot, a):
        if slot == 0x68:          # getBytesNoCopy()
            return buf
        if slot == 0x4c:          # getLength()
            return len(data)
        return None
    return fake_obj('OSData:' + name, h)


for pn, pd in ADT_PROPS.items():
    prop_objs[pn] = osdata(pn, pd)


def getprop(n):
    ev('prop', name=n, present=n in prop_objs)
    return prop_objs.get(n, 0)


def provider_h(slot, a):
    if slot == 0x88:
        return getprop(cstr(a[1]))
    return None


PROVIDER = fake_obj('provider(spi2/audio-codec)', provider_h)

controls = {}
running = {'out': 0, 'in': 0}


def base_hook(mu, addr, size, _):
    a = args()
    if addr == GET_VALUE:
        v = controls.get(a[1], a[2])
        ev('ctl', id=a[1], value=v, default=a[2])
        ret(v)
    elif addr == GET_SEL_ITEM:
        v = controls.get(a[1])
        val = (v[a[2]] if isinstance(v, list) and a[2] < len(v) else
               (v if v is not None and not isinstance(v, list) and a[2] == 0 else a[3]))
        ev('ctl', id=a[1], index=a[2], value=val)
        ret(val)
    elif addr == GET_SEL_COUNT:
        v = controls.get(a[1])
        ret(len(v) if isinstance(v, list) else (1 if v is not None else 0))
    elif addr == SET_VALUE:
        controls[a[1]] = a[2]
        ev('setctl', id=a[1], value=a[2])
        ret(0)
    elif addr == CTRL_NOTIFY:
        ret(0)
    elif addr == GET_CONTROL:
        ev('getControl', id=a[1])
        ret(0xe00002bc)
    elif addr == IS_RUNNING:
        d = a[1]
        on = ((d & 2) and running['out']) or ((d & 1) and running['in'])
        ev('running?', dir=d, value=int(bool(on)))
        ret(1 if on else 0)
    elif addr == SLEEP_MS:
        ev('sleep', ms=a[1])
        ret(0)
    elif addr == MCLK_FREQ:
        ev('mclk?', hz=MCLK_HZ)
        ret(MCLK_HZ)
    elif addr == GET_RATE:
        ev('rate?', hz=opt.rate)
        uc.reg_write(UC_ARM_REG_R1, opt.rate)
        ret(0)
    elif addr == MCLK_ENABLE:
        ev('mclk', on=a[1])
        ret(0)


BASE_HOOKS = (GET_CONTROL, GET_VALUE, GET_SEL_ITEM, GET_SEL_COUNT, SET_VALUE, CTRL_NOTIFY,
              IS_RUNNING, SLEEP_MS, MCLK_FREQ, MCLK_ENABLE, GET_RATE)


# (provider, "function-...", ...) -> platform function or 0
FN_LOOKUP = (0x804ab2f0, 0x804c0ee0)
BOOL_TRUE = ('4initE', '6attachE', '5startE', '11setPropertyE')
CTORS = {0x8072f5f0}             # superclass constructors in other kexts: return this


def ossymbol(sv):
    buf = alloc(len(sv) + 1)
    uc.mem_write(buf, sv.encode('latin1') + b'\0')
    return fake_obj('OSSymbol:' + sv, lambda slot, a: buf if slot == 0x50 else None)



def platform_function(fname):
    def h(slot, a):
        if slot == 0x3c:          # callFunction(param1 = &value, ...)
            v = u32(a[1]) if a[1] else None
            ev('gpio', func=fname, value=v)
            return 0
        ev('call', obj=fname, slot=slot)
        return 0
    return h


def cfmt(f, av):
    out, i, ai = '', 0, 0
    while i < len(f):
        c = f[i]
        if c != '%':
            out += c
            i += 1
            continue
        j = i + 1
        while f[j] in '0123456789-.lh#':
            j += 1
        conv = f[j]
        v = av[ai] if ai < len(av) else 0
        ai += 1
        if conv == 's':
            out += cstr(v) or ''
        elif conv in 'du':
            out += str(v)
        elif conv in 'xX':
            out += '%x' % v
        elif conv == 'c':
            out += chr(v & 0xff)
        else:
            out += '%' + conv
            ai -= 1
        i = j + 1
    return out


def extern_hook(mu, addr, size, _):
    a = args()
    lr = reg(UC_ARM_REG_LR)
    name = KSYMS.get(addr, '%#x' % addr)
    if addr in (K_IOSLEEP,):
        ev('sleep', ms=a[0])
        ret(0)
    elif addr == K_IODELAY:
        ev('delay', us=a[0])
        ret(0)
    elif addr == K_SAFECAST:
        ret(a[0])
    elif 'C1E' in name or 'C2E' in name:     # a constructor returns this
        ret(a[0])
    elif addr in K_NEWS:
        ret(alloc(max(a[0], 0x40)))
    elif addr == K_PANIC:
        raise SystemExit('panic: %s' % cstr(a[0]))
    elif addr == K_GETPROVIDER:
        ret(PROVIDER)
    elif addr == K_GETPROP1:
        ret(getprop(cstr(a[1])))
    elif name in ('_memcpy', '_memmove', '_bcopy'):
        dst, src = (a[1], a[0]) if name == '_bcopy' else (a[0], a[1])
        if a[2]:
            uc.mem_write(dst, bytes(uc.mem_read(src, a[2])))
        ret(dst)
    elif name in ('_memset', '_bzero'):
        n, v = (a[1], 0) if name == '_bzero' else (a[2], a[1])
        if n:
            uc.mem_write(a[0], bytes([v & 0xff]) * n)
        ret(a[0])
    elif name in ('_strcmp', '_strncmp'):
        x, y = cstr(a[0], 256) or '', cstr(a[1], 256) or ''
        if name == '_strncmp':
            x, y = x[:a[2]], y[:a[2]]
        ret((x > y) - (x < y))
    elif name == '_snprintf':
        out = cfmt(cstr(a[2], 200), a[3:])[:a[1] - 1]
        uc.mem_write(a[0], out.encode('latin1') + b'\0')
        ret(len(out))
    elif name.startswith('__ZN8OSSymbol') and 'withCString' in name:
        ret(ossymbol(cstr(a[0], 200)))
    elif any(w in name for w in BOOL_TRUE):
        ret(1)
    elif addr in CTORS:
        ret(a[0])
    elif addr in FN_LOOKUP:
        fname = cstr(a[1])
        o = fake_obj(fname, platform_function(fname)) if fname in prop_objs else 0
        ev('function', name=fname, present=bool(o))
        ret(o)
    elif name == '_strlen':
        ret(len(cstr(a[0], 1024) or ''))
    elif addr == K_IOLOG:
        ev('log', fmt=cstr(a[0], 200), a1=cstr(a[1]) if a[1] > 0x80000000 else a[1])
        ret(0)
    else:
        if opt.trace:
            ev('kcall', fn=name, lr='%#x' % lr, a=['%#x' % x for x in a[:4]])
        # calls whose result is dereferenced get an object; plain status gets 0
        ret(fake_obj(name) if any(w in name for w in OBJ_MAKERS) else 0)


OBJ_MAKERS = ('EventSource', 'with', 'create', 'Create', 'copy', 'Copy', 'lookupFunction',
              'waitForMatching', 'getMatching', 'getPlatform', 'getWorkLoop', 'serviceMatching')


# AppleCSEmbeddedAudio methods called on the codec's +0x118 helper, which
# start() makes and is not modelled here: logged, not run
HELPER = {0x80777dc4: 'helper(+0x118).0x80777dc4', 0x80778db0: 'helper(+0x118).0x80778db0'}


def helper_hook(mu, addr, size, _):
    a = args()
    ev('helper', fn=HELPER[addr], a1=a[1])
    ret(0)


if '--no-mikey' in sys.argv[0:0]:
    for h in HELPER:
        uc.hook_add(UC_HOOK_CODE, helper_hook, begin=h, end=h)
uc.hook_add(UC_HOOK_CODE, on_fake, begin=FAKE, end=FAKE + FAKE_SZ - 1)
for h in BASE_HOOKS:
    uc.hook_add(UC_HOOK_CODE, base_hook, begin=h, end=h)
uc.hook_add(UC_HOOK_CODE, extern_hook, begin=0x80001000, end=0x80391fff)
lo = 0x80460000
for a0, a1 in RUN + [(0x80f44000, 0x80f44000)]:
    if a0 > lo:
        uc.hook_add(UC_HOOK_CODE, extern_hook, begin=lo, end=a0 - 1)
    lo = a1

# EMU_PROBE=addr,addr...: log r0-r12 whenever one of them runs (for reading branches)
def _probe(mu, addr, size, _):
    ev('probe', at='%#x' % addr, regs=' '.join('r%d=%x' % (i, reg(getattr(arm_const_all, 'UC_ARM_REG_R%d' % i)))
                                           for i in range(13)))


import unicorn.arm_const as arm_const_all  # noqa: E402
for _pa in filter(None, os.environ.get('EMU_PROBE', '').split(',')):
    uc.hook_add(UC_HOOK_CODE, _probe, begin=int(_pa, 16), end=int(_pa, 16))

# EMU_COVER=lo,hi: log every basic block run in [lo, hi)
from unicorn import UC_HOOK_BLOCK  # noqa: E402
if os.environ.get('EMU_COVER'):
    _lo, _hi = (int(x, 16) for x in os.environ['EMU_COVER'].split(','))
    uc.hook_add(UC_HOOK_BLOCK, lambda mu, a, sz, _: ev('bb', at='%x' % a), begin=_lo, end=_hi - 1)

TRAMP = SENTINEL                  # nop; nop; blx r12; b .
uc.mem_write(TRAMP, bytes.fromhex('00bf00bfe047fee7'))


def call(fn, a=()):
    uc.reg_write(UC_ARM_REG_SP, STACK + STACK_SZ - 0x1000)
    for r, v in zip((UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3), a):
        uc.reg_write(r, v & 0xffffffff)
    uc.reg_write(UC_ARM_REG_R12, fn | 1)
    try:
        uc.emu_start(TRAMP | 1, TRAMP + 6, count=5_000_000)
    except UcError as e:
        show(events[-40:])
        raise SystemExit('emulation stopped: %s at pc %#x lr %#x' % (e, reg(UC_ARM_REG_PC), reg(UC_ARM_REG_LR)))
    return reg(UC_ARM_REG_R0)


# initHardware compares the MCLK frequency with a literal: answer that one
_lit = F['initHardware'] + 0x16           # 80784f76: ldr r1, [pc, #0x238]
MCLK_HZ = u32(((_lit + 4) & ~3) + 0x238)

# --- the codec object ----------------------------------------------------------------
codec = alloc(0x400)
w32(codec, CODEC_VT)
NUB = fake_obj('spi-nub', spi)
for off, nm in ((0x50, 'iis-nub(i2s0/audio-codec)'), (0x60, 'device'), (0x64, 'codec+0x64'), (0x8c, 'function-reset')):
    w32(codec + off, fake_obj(nm))
w32(codec + 0xb4, NUB)
# the Mikey (AppleCS42L81Mikey, an AppleCSCodecMikey; class size 0xd0): start()
# makes it and keeps it at +0x118; its codec is at +0xcc
MIKEY_VT = 0x80788698
mikey = alloc(0x400)
w32(mikey, MIKEY_VT)
w32(mikey + 0xcc, codec)
for off in (0x78, 0x7c, 0x80, 0x84, 0x88):
    w32(mikey + off, fake_obj('mikey+%#x' % off))
w32(codec + 0x118, mikey)
F['mikeyIRQ'] = 0x80778758          # AppleCSCodecMikey's interrupt service
F['mikey_db0'] = 0x80778db0         # called (0) early in initHardware
F['mikey_dc4'] = 0x80777dc4         # called (1) at the end of initHardware
w32(codec + 0x74, fake_obj('workloop'))      # AppleEmbeddedAudio::getWorkLoop (0x8075bafc)


def run(name, *a):
    start = len(events)
    ev('begin', method=name, args=list(a))
    if name == 'parse' and not a:
        a = (PROVIDER,)
    r = call(F[name], ((mikey,) if name.startswith(('mikey', 'm0x')) else (codec,)) + a)
    ev('end', method=name, ret=r)
    return events[start:]


def show(evs):
    for e in evs:
        op = e['op']
        if op in ('w', 'r'):
            print('  %s %04x %s %02x' % (op, e['reg'], '<-' if op == 'w' else '->', e['val']))
        elif op == 'begin':
            print('== %s(%s)' % (e['method'], ', '.join(map(hex, e['args']))))
        elif op == 'end':
            print('== returned %#x' % e['ret'])
        else:
            print('  ' + ' '.join('%s=%s' % (kk, vv) for kk, vv in e.items() if kk != 'op') + ' [%s]' % op)


# static constructors (metaclasses, the kexts' OSSymbols)
MOD_INIT = [(0x80766284, 0x20), (0x8077b110, 0x14), (0x80788108, 0x4)]
for sect, n in MOD_INIT:
    for i in range(0, n, 4):
        call(u32(sect + i))
del events[:]


def fourcc(t):
    return struct.unpack('>I', t.encode())[0]


# the framework's initial control values (as on K93: mutes start at 1)
controls.update({0x12f: 0, 0x130: 0, 0x131: 0x3e, 0x132: 0, 0x133: 1, 0x134: 0, 0x135: 1,
                 0x138: 1, 0x139: 0, 0x13a: 1, 0x13b: fourcc('codc'),
                 0x16e: 0, 0x16f: 0, 0x170: fourcc('imic'), 0x181: 0, 0x182: 0, 0x183: 0, 0x187: 1})

# plan: METHOD[:ARG,ARG...]  ctl:ID=VAL  ctl:ID='four'  out=0|1  in=0|1
plan = opt.methods or ['probe', 'parse', 'initHardware:0']
for m in plan:
    if m.startswith('ctl:'):
        cid, _, v = m[4:].partition('=')
        controls[int(cid, 0)] = fourcc(v.strip("'")) if v.startswith("'") else int(v, 0)
        print('-- control %s = %s' % (cid, v))
        continue
    if m.startswith('poke:'):             # poke:OFF=VAL sets a byte of the codec object
        o_, _, v = m[5:].partition('=')
        print('-- codec+%s was %#x, now %s' % (o_, uc.mem_read(codec + int(o_, 16), 1)[0], v))
        uc.mem_write(codec + int(o_, 16), bytes([int(v, 16)]))
        continue
    if m.startswith('reg:'):              # reg:ADDR=VAL sets the model (a plug, a status)
        r_, _, v = m[4:].partition('=')
        regs[int(r_, 16)] = int(v, 16)
        print('-- model %s = %s' % (r_, v))
        continue
    if m.startswith(('out=', 'in=')):
        d, _, v = m.partition('=')
        running[d] = int(v)
        print('-- %s stream running = %s' % (d, v))
        continue
    nm, _, arg = m.partition(':')
    if nm.startswith(('0x', 'm0x')):
        F[nm] = int(nm.lstrip('m'), 16)
    show(run(nm, *[int(x, 0) for x in arg.split(',') if x]))
if opt.sh:
    with open(opt.sh, 'w') as f:
        f.write('#!/bin/sh\n# GENERATED by tools/audio/p105-cs42l81-emu.py %s\n' % ' '.join(plan))
        f.write('# iOS 12H321 AppleCS42L81Audio, emulated; the writes in order, as one\n'
                '# register each (updates already resolved against the live dump)\n')
        f.write('set -e\nC=${CS42L81:-cs42l81-spi}\n')
        for e in events:
            if e['op'] == 'begin':
                f.write('# == %s(%s)\n' % (e['method'], ', '.join(map(hex, e['args']))))
            elif e['op'] == 'w':
                f.write('$C write %x %x\n' % (e['reg'], e['val']))
            elif e['op'] in ('sleep', 'delay'):
                f.write('usleep %d\n' % (e.get('ms', 0) * 1000 + e.get('us', 0)))
            elif e['op'] in ('mclk', 'mclk?', 'helper', 'gpio', 'function'):
                f.write('# %s\n' % ' '.join('%s=%s' % kv for kv in e.items()))
if opt.json:
    json.dump(events, open(opt.json, 'w'), indent=1)
