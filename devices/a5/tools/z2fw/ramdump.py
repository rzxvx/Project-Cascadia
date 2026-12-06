#!/usr/bin/env python3
# ramdump.py BASE [rounds] : dump 0x78 bytes of Z2 RAM at BASE (patched GET 0x48 pointer), print each round
import subprocess,sys,os,re
base=int(sys.argv[1],0); rounds=sys.argv[2] if len(sys.argv)>2 else '2'
patch=",".join("%x=%02x"%(0x6c70+i,(base>>(8*i))&0xff) for i in range(4))
env=dict(os.environ,Z2_ROUNDS=rounds,Z2_AF=os.environ.get('Z2_AF','01'),Z2_GET='48:78',Z2_PATCH=patch)
out=subprocess.run(['/tmp/z2j.sh','-p','1'],env=env,capture_output=True,text=True).stdout
lines=out.split('\n'); res=[];cur=None
for l in lines:
    if 'GET 48' in l:
        if cur: res.append(cur)
        cur=re.findall(r'\b[0-9a-f]{2}\b',l.split('->')[1])
    elif cur is not None and l.startswith('       ...'):
        cur+=re.findall(r'\b[0-9a-f]{2}\b',l.split('...',1)[1].replace('...',''))
    elif cur is not None and 'GET' not in l: res.append(cur);cur=None
if cur: res.append(cur)
for i,r in enumerate(res):
    d=bytes.fromhex(''.join(r))[3:3+0x78]
    print('round',i,len(d))
    for o in range(0,len(d),16): print('  %08x: %s'%(base+o,d[o:o+16].hex(' ')))
