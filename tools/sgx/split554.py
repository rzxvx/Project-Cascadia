#!/usr/bin/env python3
"""split554.py DUMP OUTDIR -- split a gltrace IOKit dump ({u32 lo, u32 hi, bytes}
records, e.g. logs/ios/ipad4/gt_r_tri.bin) into OUTDIR/r_<cpu>.bin, the form
rgen554.py reads."""
import os, struct, sys
d = open(sys.argv[1], 'rb').read()
os.makedirs(sys.argv[2], exist_ok=True)
o = 0
while o + 8 <= len(d):
    lo, hi = struct.unpack_from('<II', d, o); o += 8
    open(os.path.join(sys.argv[2], 'r_%08x.bin' % lo), 'wb').write(d[o:o + hi - lo]); o += hi - lo
