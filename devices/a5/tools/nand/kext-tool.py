"""kt.py KEXT xref|dis ...   Thumb-2 kext helper (string xrefs via ldr r,[pc]; add r,pc)."""
import struct,sys,bisect,pickle
from capstone import *
from capstone.arm import *
def load(path):
    kc=open(path,'rb').read()
    ncmds=struct.unpack_from('<I',kc,16)[0]; off=28; secs={}; base=None
    for _ in range(ncmds):
        cmd,sz=struct.unpack_from('<II',kc,off)
        if cmd==1:
            vm=struct.unpack_from('<I',kc,off+24)[0]; n=struct.unpack_from('<I',kc,off+48)[0]
            if base is None: base=vm
            for i in range(n):
                so=off+56+i*68; nm=kc[so:so+16].rstrip(b'\0').decode(); addr,size,fo=struct.unpack_from('<III',kc,so+32); secs[nm]=(addr,size,fo)
        off+=sz
    return kc,base,secs
def thumb(kc,base,secs):
    md=Cs(CS_ARCH_ARM,CS_MODE_THUMB); md.detail=True; md.skipdata=True
    a,s,fo=secs['__text']
    return [i for i in md.disasm(kc[fo:fo+s],a) if i.mnemonic!='.byte']
def xrefs(kc,base,secs,ins):
    pend={}; xr={}; fns=[]
    for i in ins:
        if i.mnemonic.startswith('push') and 'lr' in i.op_str: fns.append(i.address)
        if i.id==ARM_INS_LDR and len(i.operands)==2 and i.operands[1].type==ARM_OP_MEM and i.operands[1].mem.base==ARM_REG_PC:
            lit=((i.address+4)&~3)+i.operands[1].mem.disp; o=lit-base
            if 0<=o<len(kc)-4: pend[i.operands[0].reg]=struct.unpack_from('<I',kc,o)[0]
        elif i.id==ARM_INS_ADD and len(i.operands)==2 and i.operands[1].type==ARM_OP_REG and i.operands[1].reg==ARM_REG_PC and i.operands[0].reg in pend:
            v=(pend.pop(i.operands[0].reg)+i.address+4)&0xffffffff; xr.setdefault(v,[]).append(i.address)
    return xr,fns
def cstr(kc,base,a,n=120):
    o=a-base; e=kc.index(b'\0',o); return kc[o:e].decode('latin1')[:n]
if __name__=='__main__':
    kc,base,secs=load(sys.argv[1]); ins=thumb(kc,base,secs); xr,fns=xrefs(kc,base,secs,ins)
    cs0=secs['__cstring'][0]; cs1=cs0+secs['__cstring'][1]
    if sys.argv[2]=='xref':
        by={}
        for v,l in xr.items():
            if cs0<=v<cs1:
                for a in l: by.setdefault(fns[bisect.bisect_right(fns,a)-1],[]).append(cstr(kc,base,v,90))
        for f in sorted(by):
            t=[x for x in by[f] if 'WMR_ASSERT' not in x and 'BuildRoot' not in x and 'SourceCache' not in x]
            print(hex(f), (t or by[f])[:4])
    elif sys.argv[2]=='dis':
        a0=int(sys.argv[3],16); a1=int(sys.argv[4],16); rev={a:v for v,l in xr.items() for a in l}
        for i in ins:
            if a0<=i.address<a1:
                s=f"{i.address:x}: {i.mnemonic} {i.op_str}"
                if i.address in rev:
                    v=rev[i.address]; s+=f'   ; "{cstr(kc,base,v)}"' if cs0<=v<cs1 else f'   ; ={v:x}'
                print(s)
