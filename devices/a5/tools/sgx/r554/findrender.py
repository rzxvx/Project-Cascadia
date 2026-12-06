import struct,glob,os,sys
d=sys.argv[1]
n=0
for f in sorted(glob.glob(d+'/r_*.bin')):
    b=open(f,'rb').read()
    for o in range(0,len(b)-0x200,4):
        if struct.unpack_from('<2I',b,o+0x0c)==(0xe4,0x18) and struct.unpack_from('<I',b,o+0x10)[0]==0x1c4 or (struct.unpack_from('<2I',b,o+0x0c)==(0xe4,0x18)):
            w=struct.unpack_from('<57I',b,o+0x18)
            if w[0]!=1: continue
            name='%s/render%d.pay'%(d,n); n+=1
            open(name,'w').write(' '.join('%08x'%x for x in w)+'\n')
            print(os.path.basename(f),hex(o),'w2=%08x w12=%08x w18=%08x w41=%x w54=%08x'%(w[2],w[12],w[18],w[41],w[54]))
