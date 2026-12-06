import sys,struct
from capstone import *
b=open('/tmp/fw/fw.bin','rb').read()
mode=sys.argv[1]; start=int(sys.argv[2],0); n=int(sys.argv[3],0)
md=Cs(CS_ARCH_ARM, CS_MODE_ARM if mode=='a' else CS_MODE_THUMB)
for i in md.disasm(b[start:start+n],start):
    print('%05x: %s %s'%(i.address,i.mnemonic,i.op_str))
