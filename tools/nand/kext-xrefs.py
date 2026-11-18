import struct,sys,pickle,bisect
from capstone import *
from capstone.arm import *
kc=open('ftl.kext','rb').read()
BASE=0x811a9000
TEXT=(0x811a9590,0x1bdbc,0x590)
md=Cs(CS_ARCH_ARM,CS_MODE_THUMB); md.detail=True; md.skipdata=True
code=kc[TEXT[2]:TEXT[2]+TEXT[1]]
ins=[i for i in md.disasm(code,TEXT[0]) if i.mnemonic!=".byte"]
cs0,cs1=0x811c56fc,0x811c56fc+0x87a7
def cstr(a):
    o=a-BASE; e=kc.index(b'\0',o); return kc[o:e].decode('latin1')
pend={}; xrefs={}; fn_starts=[]
for i in ins:
    if i.mnemonic.startswith('push') and 'lr' in i.op_str: fn_starts.append(i.address)
    if i.id==ARM_INS_LDR and len(i.operands)==2 and i.operands[1].type==ARM_OP_MEM and i.operands[1].mem.base==ARM_REG_PC:
        lit=((i.address+4)&~3)+i.operands[1].mem.disp
        o=lit-BASE
        if 0<=o<len(kc)-4: pend[i.operands[0].reg]=struct.unpack_from('<I',kc,o)[0]
    elif i.id==ARM_INS_ADD and len(i.operands)==2 and i.operands[1].type==ARM_OP_REG and i.operands[1].reg==ARM_REG_PC and i.operands[0].reg in pend:
        v=(pend.pop(i.operands[0].reg)+i.address+4)&0xffffffff
        xrefs.setdefault(v,[]).append(i.address)
pickle.dump((xrefs,fn_starts),open('xr.pkl','wb'))
def fn(a):
    k=bisect.bisect_right(fn_starts,a)-1; return fn_starts[k]
byfn={}
for v,l in xrefs.items():
    if cs0<=v<cs1:
        for a in l: byfn.setdefault(fn(a),[]).append(cstr(v)[:100])
for f in sorted(byfn): print(hex(f),byfn[f][:4])
