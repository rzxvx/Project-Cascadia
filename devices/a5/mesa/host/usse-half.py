#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the encoder's half-float tile and masked ALU sequences on the host.

This complements usse-test.py's single-word checks. Model one invocation,
using IEEE binary16 and nearest-even UNORM packing as software references.
Only the emitted straight-line VPCK and V16NMAD forms are supported.
"""
import importlib.util
import math
import operator
from pathlib import Path
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
SGX = HERE.parent / 'files/src/gallium/drivers/sgx'
spec = importlib.util.spec_from_file_location('ud', HERE.parents[1] / 'tools/iosgpu/usse-dis.py')
ud = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ud)


def programs():
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'usse-half'
        subprocess.run(['cc', '-std=c11', '-I', SGX, HERE / 'usse-half.c', SGX / 'sgx_usse.c',
                        '-o', exe], check=True)
        for line in subprocess.check_output([exe], text=True).splitlines():
            name, *words = line.split()
            yield name, [decode(int(word, 16)) for word in words]


def decode(word):
    """Return a function on a register file. Each entry is one raw 32-bit word."""
    name, _ = ud.decode(word)

    def check(condition):
        if not condition:
            raise ValueError(f'unsupported {name} word {word:016x}')

    check(name in ('VPCK', 'V16NMAD'))
    layout = ud.bits_of(name)
    f = {key: ud.field(word, layout, key) for key in set(layout) if key.isalpha()}
    # No predicates, extended destinations, repeat or scheduling modifiers.
    check(f['s'] and not (f['p'] or f['d'] or f['y'] or f['n']))
    if name == 'V16NMAD':
        check(not (f['a'] or f['b'] or f['m'] or f['o']))
        check(f['t'] == f['k'] == f['l'] == 0 and max(f['f'], f['h'], f['j']) < 60)
        dst, left, right = (2 * f[ch] for ch in 'fhj')
        sw = f['z'] | f['i'] << 7 | f['c'] << 9 | f['r'] << 10
        lhs = [(sw >> (3 * i)) & 7 for i in range(4)]
        rhs = ['xyzw'.find(ch) for ch in ud.VEC4_STD[f['w']]]
        op = {'add': operator.add, 'mul': operator.mul, 'min': min,
              'max': max}.get(ud.NMAD_OP[f['g']])
        check(op and max(lhs) < 4 and min(rhs) >= 0 and f['e'])

        def alu(reg):
            # Snapshot both operands before any writes, even if dst aliases one.
            a, b = halves(reg, 'temp', left), halves(reg, 'temp', right)
            for i in range(4):
                if f['e'] & (1 << i):
                    key = 'temp', dst + i // 2
                    shift = 16 * (i % 2)
                    h = half(op(a[lhs[i]], b[rhs[i]]))
                    reg[key] = (reg[key] & ~(65535 << shift)) | h << shift
        return alu

    check(not (f['a'] or f['r'] or f['u'] or f['v'] or f['x']))
    check(f['o'] == 3 and f['j'] == 2 and f['b'] < 2)
    src, n = ud.SRC12_BANKS[0][f['k']], 2 * f['q']
    dst, d = ud.DEST_BANKS[0][f['b']], f['g']
    # The pack instructions use a double-register source and word destination.
    check(src != 'temp' or n < 120)
    check(dst != 'temp' or d < 124)
    kind = (ud.PCK_T[f['f']], ud.PCK_T[f['t']], f['m'], f['h'])
    if kind == ('f32', 'f16', 15, 0):
        check(not f['e'] and not f['c'] and f['k'] == f['l'])
        check(f['w'] == f['q'] + 1 and f['i'] == 1 and d % 2 == 0)

        def pack(reg):
            h = [half(struct.unpack('<f', reg[src, n + i].to_bytes(4, 'little'))[0])
                 for i in range(4)]
            reg[dst, d] = h[0] | h[1] << 16
            reg[dst, d + 1] = h[2] | h[3] << 16
        return pack

    if kind == ('f16', 'f32', 3, 0):
        check(not f['e'] and f['c'] and f['l'] == 2 and d % 2 == 0)
        # For zw the low bit of the second source selects the upper pair.
        check(f['w'] < 2 and f['i'] == 1 + 2 * f['w'])
        first = 2 * f['w']

        def unpack(reg):
            v = halves(reg, src, n)
            reg[dst, d], reg[dst, d + 1] = f32(v[first]), f32(v[first+1])
        return unpack

    check(kind == ('f16', 'u8', 15, 1) and f['e'] and f['c'])
    check(f['k'] == f['l'] and not f['w'] and f['i'] == 1)

    def rgba(reg):
        v = halves(reg, src, n)
        reg[dst, d] = sum(round(255 * max(0, min(1, x))) << (8 * i) for i, x in enumerate(v))
    return rgba


def f32(x):
    return int.from_bytes(struct.pack('<f', x), 'little')


def half(x):
    try:
        return int.from_bytes(struct.pack('<e', x), 'little')
    except OverflowError:
        return 0xfc00 if x < 0 else 0x7c00


def halves(reg, bank, n):
    return struct.unpack('<4e', struct.pack('<II', reg[bank, n], reg[bank, n + 1]))


def magnitude(h):
    """Independent positive binary16 reference, including the next bin at 65536."""
    exponent, fraction = divmod(h, 1024)
    return math.ldexp(fraction + (1024 if exponent else 0), max(1, exponent) - 25)


def feedback(code):
    for h in range(0x7c00):
        x = magnitude(h)
        mid = (x + magnitude(h + 1)) / 2
        reg = {('pa', i + 2): f32(v) for i, v in enumerate((x, -x, mid, -mid))}
        for step in code:
            step(reg)
        even = h + (h & 1)
        rounded = magnitude(even) if even < 0x7c00 else math.inf
        for i, (bits, value) in enumerate(zip((h, h | 32768, even, even | 32768),
                                               (x, -x, rounded, -rounded))):
            actual = reg['o', i // 2] >> (16 * (i % 2)) & 65535
            if actual != bits or reg['temp', i + 4] != f32(value):
                raise AssertionError(f'feedback {h:04x}, lane {i}')
    print('VPCK: all 63488 finite halves and 63488 signed ties including overflow')


def masked(name, code):
    op, mask = map(int, name.split('_'))
    # Small fixed-point inputs keep both the operands and result exact in F16.
    # Independent integer reference uses units of 1/256 after the arithmetic.
    for k in range(64):
        a = [((k + i * 7) % 32) - 8 for i in range(4)]
        b = [((3 * k + i * 5 + k // 32) % 32) - 8 for i in range(4)]
        reg = {('pa', i + 2): f32(x / 16) for i, x in enumerate(a)}
        reg.update({('sa', i + 4): f32(x / 16) for i, x in enumerate(b)})
        for step in code:
            step(reg)
        tile = halves(reg, 'temp', 2)
        for i in range(4):
            x, y = a[(2, 0, 3, 1)[i]], b[2 + i % 2]
            v = (16 * (x + y), x * y, 16 * min(x, y), 16 * max(x, y))[op]
            if not mask & (1 << i):
                v = 16 * a[i]
            # Check before clamping too, where a wrong sign or value can be hidden.
            if tile[i] != v / 256:
                raise AssertionError(f'program {name}, input {k}, lane {i}: {tile[i]} != {v / 256}')
            byte, rem = divmod(min(256, max(0, v)) * 255, 256)
            byte += rem > 128 or (rem == 128 and byte % 2)
            actual = reg['o', 0] >> (8 * i) & 255
            if actual != byte:
                raise AssertionError(f'program {name}, input {k}, lane {i}: {actual} != {byte}')


if __name__ == '__main__':
    tests = dict(programs())
    feedback(tests.pop('feedback'))
    for op in range(4):
        for mask in range(1, 16):
            name = f'{op}_{mask}'
            masked(name, tests.pop(name))
    if tests:
        raise AssertionError(f'unexpected programs: {list(tests)}')
    print('V16NMAD: all 15 masks for add, mul, min and max, 3840 RGBA pixels')
