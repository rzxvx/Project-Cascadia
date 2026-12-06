#!/usr/bin/env python3
# ramtl2.py BASE rounds ms 'extra patch list'
import subprocess,sys,os,re,pickle
base=int(sys.argv[1],0); rounds=sys.argv[2]; ms=sys.argv[3]; extra=sys.argv[4] if len(sys.argv)>4 else ''
patch=",".join("%x=%02x"%(0x6c70+i,(base>>(8*i))&0xff) for i in range(4))+(','+extra if extra else '')
env=dict(os.environ,Z2_ROUNDS=rounds,Z2_AF=os.environ.get('Z2_AF','01'),Z2_GET='48:78',Z2_PATCH=patch,Z2_ROUND_MS=ms)
out=subprocess.run(['/tmp/z2j.sh','-p','1'],env=env,capture_output=True,text=True).stdout
res=[];cur=None
for l in out.split('\n'):
    if 'GET 48' in l:
        if cur: res.append(cur)
        cur=re.findall(r'\b[0-9a-f]{2}\b',l.split('->')[1])
    elif cur is not None and l.startswith('       ...'):
        cur+=re.findall(r'\b[0-9a-f]{2}\b',l.split('...',1)[1].replace('...',''))
    elif cur is not None and 'GET' not in l: res.append(cur);cur=None
if cur: res.append(cur)
pickle.dump([bytes.fromhex(''.join(r))[3:3+0x78] for r in res],open('/tmp/tl2_%x.pkl'%base,'wb'))
print(len(res),'rounds'); 
