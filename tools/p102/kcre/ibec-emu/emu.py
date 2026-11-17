import struct,sys
from unicorn import *
from unicorn.arm_const import *
d=open('/tmp/ib/ibec.bin','rb').read()
BASE=0xbff00000
mu=Uc(UC_ARCH_ARM,UC_MODE_THUMB)
mu.mem_map(BASE,0x100000)           # image + bss
mu.mem_write(BASE,d)
mu.mem_map(0x70000000,0x100000)     # stack/heap
mu.mem_map(0x31200000,0x100000*1)   # FMI0 .. (fmi 0x312.., fmc +0x40000, seq +0xc0000)
mu.mem_map(0x30000000,0x1000000)    # misc mmio (aic etc.)
mu.mem_map(0x3f200000,0x100000)
tick=[0]
def tmr_r(uc,access,addr,size,val,ud):
    tick[0]+=1000; mu.mem_write(addr,struct.pack('<I',tick[0]&0xffffffff))
mu.hook_add(UC_HOOK_MEM_READ,tmr_r,begin=0x3f200000,end=0x3f300000)
log=[]
def mmio_w(uc,access,addr,size,val,ud):
    log.append(('W',addr,val))
def mmio_r(uc,access,addr,size,val,ud):
    off=addr-0x31200000
    v=0
    if off in (0xc0004,0xc0018): v=0
    elif off==0x0c: v=0xffffffff       # FMI status done
    elif off==0x40044: v=0xffffffff
    elif off==0x40048: v=0x40
    else: v=0
    mu.mem_write(addr,struct.pack('<I',v))
    log.append(('R',addr,v))
mu.hook_add(UC_HOOK_MEM_WRITE,mmio_w,begin=0x31200000,end=0x31300000)
mu.hook_add(UC_HOOK_MEM_READ,mmio_r,begin=0x31200000,end=0x31300000)
def rd32(a): return struct.unpack('<I',mu.mem_read(a,4))[0]
def wr32(a,v): mu.mem_write(a,struct.pack('<I',v&0xffffffff))
