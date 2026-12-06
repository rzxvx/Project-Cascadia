#!/usr/bin/env python3
"""extract-sgx554-event.py DUMP OUTDIR -- the iPad 4's 3D-pass event PDS program
(the SGX554 GL driver's, 42 words: 5 data rows and the program), as the Mesa
driver's template frame loads it (mesa/.../sgx_frame.c event_template()).

DUMP is a gltrace IOKit dump taken on the iPad 4 under iOS 8.4.1 with a render
(logs/ios/ipad4/gt_r_tri.bin: tools/iosgpu/gltrace `render`; {u32 lo, u32 hi,
bytes} records).  The program is found in the 3D PDS block by its code, and
written, with the pack.txt that names it, to OUTDIR (for the image:
build/keep/usr/local/lib/sgx2d).  Apple's code: never committed.
"""
import os, struct, sys

SIG = (0xcf800630, 0xcf800870, 0xf7700070)   # the first PDS instructions after the data
PDS_VA = 0x980e4000                           # where Mesa's pack.txt says the block is

def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    d = open(sys.argv[1], 'rb').read()
    o = 0
    while o + 8 <= len(d):
        lo, hi = struct.unpack_from('<II', d, o)
        o += 8
        blk = d[o:o + hi - lo]
        o += hi - lo
        w = struct.unpack('<%dI' % (len(blk) // 4), blk)
        for i in range(21, len(w) - 21):
            if w[i:i + 3] == SIG and w[i - 1] >> 24 == 0x93:
                ev = w[i - 21:i + 21]
                os.makedirs(sys.argv[2], exist_ok=True)
                open(os.path.join(sys.argv[2], 'gl-event.pds'), 'wb').write(struct.pack('<42I', *ev))
                open(os.path.join(sys.argv[2], 'pack.txt'), 'w').write(
                    'pds 0x%08x\nimg 0x%08x gl-event.pds\n' % (PDS_VA, PDS_VA))
                print('extract-sgx554-event: %s (region 0x%08x +0x%x)' % (sys.argv[2], lo, 4 * (i - 21)))
                return
    sys.exit('no event program in %s' % sys.argv[1])

main()
