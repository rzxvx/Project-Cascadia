import struct,re,capstone,sys
name=sys.argv[1]; base=int(sys.argv[2],16); start=int(sys.argv[3],16); end=int(sys.argv[4],16)
d=open(name+'.bin','rb').read()
md=capstone.Cs(capstone.CS_ARCH_ARM,capstone.CS_MODE_THUMB)
ins=[]; off=start
while off<end:
    got=False
    for i in md.disasm(d[off:end],base+off):
        ins.append(i); off=i.address-base+i.size; got=True
    if off<end and not got or True:
        # skip bad halfword
        if off<end:
            off+=2
def cstr(a):
    o=a-base; e=d.find(b'\0',o); return d[o:e].decode('latin1')
out=[]
for i,x in enumerate(ins):
    s="%x: %s %s"%(x.address,x.mnemonic,x.op_str)
    if x.mnemonic.startswith('ldr') and 'pc' in x.op_str and '[' in x.op_str:
        m=re.search(r'\[pc, #(-?0x[0-9a-f]+|-?\d+)\]',x.op_str)
        if m:
            a=((x.address+4)&~3)+int(m.group(1),0)
            if 0<=a-base<len(d)-4:
                v=struct.unpack_from('<I',d,a-base)[0]
                s+="   ; lit=%x"%v
                for y in ins[i+1:i+6]:
                    if y.mnemonic=='add' and 'pc' in y.op_str:
                        t=(v+y.address+4)&0xffffffff
                        if 0<=t-base<len(d) and 0x20<=d[t-base]<0x7f: s+="  \"%s\""%cstr(t)[:80]
                        break
    out.append(s)
open(name+'.a.s','w').write('\n'.join(out))
print(len(ins))
