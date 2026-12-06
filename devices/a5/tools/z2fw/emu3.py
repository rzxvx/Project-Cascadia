import struct,sys,collections
from unicorn import *
from unicorn.arm_const import *
b=open('/tmp/fw/fw.bin','rb').read()
mu=Uc(UC_ARCH_ARM,UC_MODE_ARM)
mu.mem_map(0,0x10000,UC_PROT_ALL)
mu.mem_write(0,b)
mu.mem_map(0x400000,0x10000,UC_PROT_ALL)
mu.mem_map(0x10000000,0x10000,UC_PROT_ALL)
mu.mem_map(0xfffff000,0x1000,UC_PROT_ALL)
mu.mem_map(0x20000000,0x10000,UC_PROT_ALL)
mu.mem_map(0x40000000,0x100000,UC_PROT_ALL)
log=collections.OrderedDict()
reads=collections.Counter()
mmio_val={}      # addr -> value to return
rcount=collections.Counter()
TIMER={}
FIX={}
ALT={0x10004004,0x10004008,0x10005004,0x10005008,0x1000500c,0x10006004,0x10006008,0x1000600c}
def hk_read(uc,access,addr,size,val,ud):
    pc=uc.reg_read(UC_ARM_REG_PC)
    reads[(addr,pc)]+=1
    if addr==0x10002010:
        TIMER[addr]=TIMER.get(addr,0)+2000; v=TIMER[addr]
    elif addr in FIX: v=FIX[addr]
    elif addr in ALT:
        rcount[(addr,pc)]+=1
        v=0xffffffff if rcount[(addr,pc)]%2 else 0
    else:
        return
    uc.mem_write(addr,(v&((1<<(8*size))-1)).to_bytes(size,'little'))
def hk_write(uc,access,addr,size,val,ud):
    pc=uc.reg_read(UC_ARM_REG_PC)
    key=(addr,val)
    if len(log)<4000: log[(addr,val,pc)]=log.get((addr,val,pc),0)+1
def hk_intr(uc,intno,ud):
    pass
# MMIO regions [0x10000000,0x1000c000) and 0xfffff000
for lo,hi in ((0x10000000,0x1000bfff),(0xfffff000,0xffffffff),(0x20000000,0x2000ffff),(0x40000000,0x400fffff)):
    mu.hook_add(UC_HOOK_MEM_READ,hk_read,None,lo,hi)
    mu.hook_add(UC_HOOK_MEM_WRITE,hk_write,None,lo,hi)
mu.hook_add(UC_HOOK_INTR,hk_intr)
watch=collections.Counter()
def hk_w(uc,access,addr,size,val,ud):
    watch[(addr,uc.reg_read(UC_ARM_REG_PC),access)]+=1
mu.hook_add(UC_HOOK_MEM_READ|UC_HOOK_MEM_WRITE,hk_w,None,0x1000c46c,0x1000c46f)
mu.hook_add(UC_HOOK_MEM_READ|UC_HOOK_MEM_WRITE,hk_w,None,0x1000c474,0x1000c477)
mu.hook_add(UC_HOOK_MEM_WRITE,hk_w,None,0x4000f7,0x4000f7)
mu.hook_add(UC_HOOK_MEM_WRITE,hk_w,None,0x407c30,0x407c33)
calls=[]
STUB={0xa2e8:'afe_w',0xa2b2:'afe_r',0xa458:'afe_x'}
def hk_stub(uc,addr,size,ud):
    if addr in STUB:
        r0=uc.reg_read(UC_ARM_REG_R0);r1=uc.reg_read(UC_ARM_REG_R1);r2=uc.reg_read(UC_ARM_REG_R2)
        calls.append((STUB[addr],r0,r1,r2,uc.reg_read(UC_ARM_REG_LR)))
        uc.reg_write(UC_ARM_REG_R0,AFE.get(r0,0) if STUB[addr]=='afe_r' else 0)
        lr=uc.reg_read(UC_ARM_REG_LR)
        uc.reg_write(UC_ARM_REG_PC,lr&~1)
        if lr&1: uc.reg_write(UC_ARM_REG_CPSR,uc.reg_read(UC_ARM_REG_CPSR)|0x20)
AFE={}
for a in STUB: mu.hook_add(UC_HOOK_CODE,hk_stub,None,a,a)
mu.reg_write(UC_ARM_REG_PC,0xb9e0)
N=int(sys.argv[1]) if len(sys.argv)>1 else 2000000
trace=[]
def hk_code(uc,addr,size,ud):
    trace.append(addr)
    if len(trace)>200000: trace.pop(0)
#mu.hook_add(UC_HOOK_CODE,hk_code)

def run(start,cnt,thumb=None):
    if thumb is None: thumb=start&1
    mu.reg_write(UC_ARM_REG_CPSR,(mu.reg_read(UC_ARM_REG_CPSR)&~0x20)|(0x20 if thumb else 0))
    try: mu.emu_start(start|(1 if thumb else 0),0xffffff00,count=cnt)
    except UcError as e: print('stop',e)
    return mu.reg_read(UC_ARM_REG_PC)
pc=run(0xb9e0,3000000,thumb=0)
T=(mu.reg_read(UC_ARM_REG_CPSR)>>5)&1
print('after boot pc',hex(pc),'calls',len(calls)); 
log.clear(); reads.clear(); calls.clear()
# save main-loop state and call set-report like the host dispatcher does
def setreport(rid,data):
    buf=0x400f00
    mu.mem_write(buf,bytes(data))
    sv={r:mu.reg_read(r) for r in (UC_ARM_REG_R0,UC_ARM_REG_R1,UC_ARM_REG_R2,UC_ARM_REG_R3,UC_ARM_REG_R4,UC_ARM_REG_R5,UC_ARM_REG_R6,UC_ARM_REG_R7,UC_ARM_REG_LR,UC_ARM_REG_SP,UC_ARM_REG_PC,UC_ARM_REG_CPSR)}
    mu.reg_write(UC_ARM_REG_R0,rid);mu.reg_write(UC_ARM_REG_R1,buf);mu.reg_write(UC_ARM_REG_R2,len(data))
    mu.reg_write(UC_ARM_REG_LR,0xa000|1)  # trap: a harmless Thumb addr we stop at
    mu.reg_write(UC_ARM_REG_CPSR,mu.reg_read(UC_ARM_REG_CPSR)|0x20)
    try: mu.emu_start(0x6ee0|1,0xa000,count=200000)
    except UcError as e: print('stop',e)
    print('setreport',hex(rid),'ret',hex(mu.reg_read(UC_ARM_REG_R0)))
    for r,v in sv.items(): mu.reg_write(r,v)
import sys
if len(sys.argv)>2:
    for sp in sys.argv[2].split(';'):
        rid,dat=sp.split(':'); setreport(int(rid,16),bytes.fromhex(dat))

import pickle
_seen,_funcs=pickle.load(open('/tmp/fw/rd.pkl','rb'))
fhits=collections.Counter(); order=[]
def hk_f(uc,addr,size,ud):
    fhits[addr]+=1
    if len(order)<400 and (not order or order[-1]!=addr): order.append(addr)
for f in _funcs: mu.hook_add(UC_HOOK_CODE,hk_f,None,f,f)
import os
for kv in os.environ.get('FORCE','').split(','):
    if kv:
        a,v=kv.split('='); mu.mem_write(int(a,16),bytes([int(v,16)]))
VEC=0xfffff030

def irq(handler):
    cur=mu.reg_read(UC_ARM_REG_CPSR)
    if cur&0x80: return False
    pc=mu.reg_read(UC_ARM_REG_PC)
    mu.mem_write(VEC,struct.pack('<I',handler))
    mu.reg_write(UC_ARM_REG_CPSR,(cur&~0xff)|0x92)
    mu.reg_write(UC_ARM_REG_LR,0xa104)
    try: mu.emu_start(handler,0xa100,count=20000)
    except UcError as e: print('irq stop',hex(handler),e,hex(mu.reg_read(UC_ARM_REG_PC)))
    mu.reg_write(UC_ARM_REG_CPSR,cur)
    mu.reg_write(UC_ARM_REG_PC,pc|((cur>>5)&1))
    return True
H={'i23':0xba54,'tick':0x9b50,'sync37':0x9af0,'sync3b':0x9aa0,'sync3d':0x9a74,'i22':0xa0b8,'i24':0xa0d8,'i25':0x9870,'i31':0x8ae0,'i32':0x8d5c,'i33':0x8dd0,'i34':0x8e94,'i35':0x8ec8}
sched=sys.argv[4].split(',') if len(sys.argv)>4 else ['tick']
period={'tick':2000}
cur_pc=pc
total=int(sys.argv[3]) if len(sys.argv)>3 else 3000000
step=1000
done=0; nirq=collections.Counter()
while done<total:
    th=(mu.reg_read(UC_ARM_REG_CPSR)>>5)&1
    cur_pc=run(mu.reg_read(UC_ARM_REG_PC)&~1,step,thumb=th) if done else run(pc,step,thumb=T)
    done+=step
    for nm in sched:
        n,_,per=nm.partition('@'); per=int(per or 4000)
        if (done//step)%(per//step)==0:
            if irq(H[n]): nirq[n]+=1
print('irqs',dict(nirq))
print('end pc',hex(mu.reg_read(UC_ARM_REG_PC)))
print('afe calls',len(calls))
for c in calls[:80]: print(c[0],hex(c[1]),hex(c[2]),hex(c[3]),'lr',hex(c[4]))
print('writes after:')
seen=set()
for (a,v,p),n in list(log.items())[:200]:
    print(hex(a),hex(v),hex(p),n)

print('watch');
for (a,p,acc),n in sorted(watch.items()): print(hex(a),hex(p),'W' if acc==UC_MEM_WRITE else 'R',n)

print('funcs hit',len(fhits)); print(' '.join('%x'%a for a in order[:150]))

def dump(a,n):
    return [hex(x) for x in struct.unpack('<%dI'%n,mu.mem_read(a,4*n))]
print('table1',dump(0x408bf4,14)); print('table2',dump(0x408c28,8))
print('sm1 idx',hex(struct.unpack('<I',mu.mem_read(0x400124,4))[0]),'sm2 idx',mu.mem_read(0x400130,2).hex())
print('0x4000f4..',mu.mem_read(0x4000f4,16).hex())
print('hits',{hex(a):n for a,n in sorted(fhits.items())})
