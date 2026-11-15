import struct,sys,collections
from capstone import *
from capstone.arm import *
b=open('/tmp/fw/fw.bin','rb').read(); N=len(b)
mdA=Cs(CS_ARCH_ARM,CS_MODE_ARM); mdT=Cs(CS_ARCH_ARM,CS_MODE_THUMB)
for m in (mdA,mdT): m.detail=True
seen={}        # addr -> (mode, text)
funcs=set(); work=[]
def push(a,m):
    if 0<=a<N and (a,m) not in done: work.append((a,m))
done=set()
roots=[(0x9cb8,1),(0x54,0),(0xb764,0),(0xb9e0,0),(0xba8c,0),(0xa014,0)]
for i in range(8):
    w=struct.unpack_from('<I',b,0x20+4*i)[0]
    if w<N: roots.append((w&~1,w&1))

def prologue_ok(w):
    a=w&~1
    if a>=N-4 or a<0x54: return False
    if w&1:
        h=struct.unpack_from('<H',b,a)[0]
        return (h&0xfe00)==0xb400 and (h&0x100) or (h&0xff00)==0xb500  # push {..,lr}
    x=struct.unpack_from('<I',b,a)[0]
    return (x&0xffff0000)==0xe92d0000 and (x&0x4000) or (x&0xfff00000)==0xe5200000 and False
extra=0
for i in range(0x20,N-3,4):
    w=struct.unpack_from('<I',b,i)[0]
    if w and w<N and prologue_ok(w):
        roots.append((w&~1,w&1)); extra+=1
print('extra roots',extra,file=sys.stderr)
for a,m in roots: push(a,m); funcs.add(a)
def flow(a,m):
    md=mdT if m else mdA
    step=2 if m else 4
    while 0<=a<N:
        if (a,m) in done: return
        done.add((a,m))
        code=b[a:a+4]
        got=None
        for i in md.disasm(code,a,1): got=i
        if not got:
            return
        ins=got; seen[a]=(m,ins.mnemonic,ins.op_str,ins.size)
        a2=a+ins.size
        mn=ins.mnemonic
        g=ins.groups
        tgt=None
        if ins.operands and ins.operands[0].type==ARM_OP_IMM and (CS_GRP_JUMP in g or CS_GRP_CALL in g or mn.startswith(('b','cb'))):
            tgt=ins.operands[0].imm
        if mn.startswith('cb'):
            tgt=ins.operands[-1].imm
        isbl=mn.startswith('bl')
        if tgt is not None:
            nm=m
            if mn.startswith('blx') and ins.operands[0].type==ARM_OP_IMM: nm=1-m
            if isbl: funcs.add(tgt)
            push(tgt,nm)
            if isbl or mn.startswith('cb') or ins.cc not in (ARM_CC_AL,ARM_CC_INVALID):
                a=a2; continue
            return   # unconditional b
        # returns / indirect
        if mn=='bx' or mn=='pop' and 'pc' in ins.op_str or (mn.startswith('ldr') and ins.op_str.startswith('pc')) or (mn.startswith('ldm') and 'pc' in ins.op_str):
            if ins.cc in (ARM_CC_AL,ARM_CC_INVALID): return
        if mn=='mov' and ins.op_str.startswith('pc'):
            if ins.cc in (ARM_CC_AL,ARM_CC_INVALID): return
        if mn=='blx' or mn=='bx':
            a=a2; continue
        a=a2
while work:
    a,m=work.pop()
    flow(a,m)
print(len(seen),'insns',len(funcs),'funcs',file=sys.stderr)
import pickle; pickle.dump((seen,sorted(funcs)),open('/tmp/fw/rd.pkl','wb'))
