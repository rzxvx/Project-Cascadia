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
try:
    mu.emu_start(0xb9e0,0xffffff00,count=N)
except UcError as e:
    print('stop',e,hex(mu.reg_read(UC_ARM_REG_PC)))
pc=mu.reg_read(UC_ARM_REG_PC)
print('pc',hex(pc),'cpsr',hex(mu.reg_read(UC_ARM_REG_CPSR)))
print('last pcs',[hex(x) for x in trace[-12:]])
c=collections.Counter(trace[-50000:])
print('hot',[(hex(a),n) for a,n in c.most_common(12)])
print('top mmio reads')
for (a,p),n in reads.most_common(15): print(hex(a),hex(p),n)
print('writes (first 60):')
for (a,v,p),n in list(log.items())[:60]: print(hex(a),hex(v),hex(p),n)
print('regs',{n:hex(mu.reg_read(r)) for n,r in (('r0',UC_ARM_REG_R0),('r1',UC_ARM_REG_R1),('r4',UC_ARM_REG_R4),('r5',UC_ARM_REG_R5),('r6',UC_ARM_REG_R6),('lr',UC_ARM_REG_LR),('sp',UC_ARM_REG_SP))})
sp=mu.reg_read(UC_ARM_REG_SP)
st=struct.unpack('<48I',mu.mem_read(sp,192))
print('stack',[hex(x) for x in st if 0x54<x<0xc2e0])

print('calls',len(calls))
for c in calls[:150]: print(c[0],hex(c[1]),hex(c[2]),hex(c[3]),'lr',hex(c[4]))
