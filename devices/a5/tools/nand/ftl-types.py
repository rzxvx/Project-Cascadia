import mmap,struct,collections,sys
f=sys.argv[1]
fh=open(f,'rb'); mm=mmap.mmap(fh.fileno(),0,access=mmap.ACCESS_READ)
PG=16448; NB=2088; PP=128
types=collections.Counter(); blk_types={}
for b in range(NB):
    c=collections.Counter()
    for p in range(PP):
        o=(b*PP+p)*PG
        for k in range(4):
            m=mm[o+k*4112+1024:o+k*4112+1040]
            if m==b'\xff'*16: t='ff'
            elif m==b'\x00'*16: t='00'
            else: t=m[0]
            c[t]+=1
    blk_types[b]=c
    for t,n in c.items(): types[t]+=n
print(types)
# blocks with non-user-data types
odd=[(b,dict(c)) for b,c in blk_types.items() if any(t not in (1,'ff') for t in c)]
print(len(odd),"blocks with other types"); 
for b,c in odd[:40]: print(b,c)
