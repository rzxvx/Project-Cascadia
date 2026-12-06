#!/usr/bin/env python3
"""check_btoc.py: expand every superblock's BTOC (last page of bus1/CAU3) into per-chunk (seq, lba) and
compare with the page table iosnand built from the chunk metadata (pages.v1).  Read-only."""
import struct,sys,collections
PG=16448; NB=2088; NP=128; DIES=8
btoc=open('btoc/bus1cau3_all_p127.raw','rb').read()
btoc0=open('btoc/bus0cau3_all_p127.raw','rb').read()
pv=open('pages.v1','rb').read()
hdr=24; blk_off=hdr; blk_sz=DIES*NB*16; pg_off=blk_off+blk_sz
def page(die,b,p):
    o=pg_off+((die*NB+b)*NP+p)*24; seq,l0,l1,l2,l3=struct.unpack_from('<QIIII',pv,o); return seq,(l0,l1,l2,l3)
res=collections.Counter(); bad=[]
for b in range(NB):
    o=b*PG; mt=btoc[o+1024:o+1040]
    if mt[0]!=0x1c: res['no-btoc:'+('ff' if mt==b'\xff'*16 else hex(mt[0]))]+=1; continue
    base=int.from_bytes(mt[2:8],'little'); nch=struct.unpack_from('<H',mt,12)[0]
    def pdata(buf): return b''.join(buf[o+k*4112:o+k*4112+1024]+buf[o+k*4112+1040:o+k*4112+4112] for k in range(4))
    data=(pdata(btoc0) if nch==8 else b'')+pdata(btoc)
    # entries until span==0
    ents=[]
    for i in range(0,len(data),16):
        sa,hi,lba,span=struct.unpack_from('<IIII',data,i)
        if span==0: break
        ents.append((sa,hi,lba,span))
    exp={}
    for sa,hi,lba,span in ents:
        for j in range(span): exp[base+sa+j]=lba+j
    # compare with page table: all dies
    ok=miss=wrong=0
    for die in range(DIES):
        for p in range(NP):
            seq,lbas=page(die,b,p)
            if seq==0: continue
            for k in range(4):
                s=seq+k
                if lbas[k]==0xffffffff: continue
                if s in exp:
                    if exp[s]==lbas[k]: ok+=1
                    else: wrong+=1
                else: miss+=1
    tot=sum(e[3] for e in ents)
    res['sb']+=1; res['ok']+=ok; res['wrong']+=wrong; res['miss']+=miss; res['entries']+=len(ents)
    if wrong or miss: bad.append((b,len(ents),tot,ok,wrong,miss))
print(dict(res)); print(len(bad),'SBs with mismatches; first:',bad[:8])
