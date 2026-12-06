import struct,sys
PG=16448
def load(b): return {(bus,cau):open(f'b{b}_bus{bus}_cau{cau}.raw','rb').read() for bus in (0,1) for cau in range(4)}
def meta(d,p,k): o=p*PG+k*4112+1024; return d[o:o+16]
def chunkdata(d,p,k): o=p*PG+k*4112; return d[o:o+1024]+d[o+1040:o+4112]
def synth_meta_ok(b):
    dies=load(b)
    last=dies[(1,3)]; bm=meta(last,127,0)
    if bm[0]!=0x1c: return ('no btoc',)
    S=int.from_bytes(bm[2:8],'little'); nch=struct.unpack_from('<H',bm,12)[0]
    ent=struct.unpack_from('<IIII',chunkdata(last,127,0),0)
    flag=bm[1]&1; hi=ent[1]; lba=ent[2]
    if nch!=4 or ent[3]!=4092 or ent[0]!=0 or struct.unpack_from('<IIII',chunkdata(last,127,0),16)[3]!=0: return ('not single run',nch,ent)
    bad=0; tot=0
    for p in range(128):
        for slot in range(8):
            bus=slot%2; cau=slot//2
            for k in range(4):
                i=(p*8+slot)*4+k
                got=meta(dies[(bus,cau)],p,k)
                if i<4092: exp=bytes([1,flag])+(S+i).to_bytes(6,"little")+struct.pack("<II",lba+i,((S+i)>>16)&0xffffffff)
                else: exp=bytes([0x1c,(nch<<1)|flag])+S.to_bytes(6,'little')+struct.pack('<IHH',4092,nch,0xffff)
                tot+=1
                if got!=exp:
                    bad+=1
                    if bad<=3: print('  mismatch',b,p,slot,k,got.hex(),exp.hex())
    # BTOC data exact (entry then zeros)?
    exp_btoc=struct.pack('<IIII',0,hi,lba,4092)+bytes(4096*4//4*0)
    bt=b''.join(chunkdata(last,127,k) for k in range(4))
    btoc_ok= bt[:16]==struct.pack('<IIII',0,hi,lba,4092) and not any(bt[16:])
    return (tot,bad,btoc_ok,'seq cross' ,(S>>16)!=((S+4091)>>16))
for b in [13,34,40,315,595,720,721,815,56]: print(b,synth_check:=synth_meta_ok(b))
