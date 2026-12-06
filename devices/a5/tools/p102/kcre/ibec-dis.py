import capstone,struct,sys,re
d=open('ibec.bin','rb').read(); base=0x9ff00000
md=capstone.Cs(capstone.CS_ARCH_ARM,capstone.CS_MODE_THUMB); md.detail=False
ins=[];off=0x20
while off<len(d):
    got=False
    for i in md.disasm(d[off:],base+off):
        ins.append(i); off=i.address-base+i.size; got=True
    if off<len(d) and not got: off+=2
    elif off<len(d): off+=2
def cstr(a):
    o=a-base
    if 0<=o<len(d):
        e=d.find(b'\0',o); return d[o:e].decode('latin1')[:70]
out=[]
for x in ins:
    s="%x: %s %s"%(x.address,x.mnemonic,x.op_str)
    m=re.search(r'\[pc, #(-?0x[0-9a-f]+|-?\d+)\]',x.op_str)
    if x.mnemonic.startswith('ldr') and m:
        a=((x.address+4)&~3)+int(m.group(1),0)
        if 0<=a-base<len(d)-4:
            v=struct.unpack_from('<I',d,a-base)[0]; s+="   ; =%x"%v
            RB=0xbff00000
            if RB<=v<RB+len(d) and 0x20<=d[v-RB]<0x7f: s+=" \"%s\""%cstr(v-RB+base)
    out.append(s)
open('ibec.s','w').write('\n'.join(out)); print(len(out))
