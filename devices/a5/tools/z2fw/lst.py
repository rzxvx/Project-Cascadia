import pickle,struct,re
b=open('/tmp/fw/fw.bin','rb').read()
seen,funcs=pickle.load(open('/tmp/fw/rd.pkl','rb'))
fs=set(funcs)
out=[]
for a in sorted(seen):
    m,mn,op,sz=seen[a]
    c=''
    mm=re.match(r'(r\d+|sl|fp|ip|sp|lr), \[pc, #(-?0x[0-9a-f]+|-?\d+)\]$',op)
    if mn.startswith('ldr') and mm:
        off=int(mm.group(2),0)
        base=(a+4)&~3 if m else a+8
        la=base+off
        if 0<=la<len(b)-3:
            c='    ; =%#x'%struct.unpack_from('<I',b,la)[0]
    if a in fs: out.append('\n; ---- func %05x (%s)'%(a,'thumb' if m else 'arm'))
    out.append('%05x%s %-8s %s%s'%(a,'t' if m else ' ',mn,op,c))
open('/tmp/fw/fw.lst','w').write('\n'.join(out))
print(len(out))
