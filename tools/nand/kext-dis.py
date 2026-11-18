import struct,sys,pickle
from capstone import *
from capstone.arm import *
kc=open('ftl.kext','rb').read(); BASE=0x811a9000
xrefs,_=pickle.load(open('xr.pkl','rb'))
rev={}
for v,l in xrefs.items():
    for a in l: rev[a]=v
md=Cs(CS_ARCH_ARM,CS_MODE_THUMB); md.detail=True; md.skipdata=True
a0=int(sys.argv[1],16); a1=int(sys.argv[2],16)
def cstr(a):
    o=a-BASE; e=kc.index(b'\0',o); return kc[o:e].decode('latin1')[:110]
for i in md.disasm(kc[a0-BASE:a1-BASE],a0):
    s=f"{i.address:x}: {i.mnemonic} {i.op_str}"
    if i.address in rev:
        v=rev[i.address]
        if 0x811c56fc<=v<0x811c56fc+0x87a7: s+=f"   ; \"{cstr(v)}\""
        else: s+=f"   ; ={v:x}"
    print(s)
