exec(open('/tmp/ib/emu.py').read())
import sys
FMI=0x70010000; PPN=0x70020000; REQ=0x70030000; STK=0x700f0000; DATA=0x70040000; META=0x70050000; ERRL=0x70060000
wr32(FMI+4,0x31200000); mu.mem_write(FMI+0x1e8,struct.pack('<H',0xffff)); wr32(FMI+0x1e4,PPN)
wr32(FMI+0x34,1); wr32(FMI+0x38,1); wr32(FMI+0x3c,0x10)   # guesses: counts
wr32(PPN+0xe0,16); wr32(PPN+0xe8,8); wr32(PPN+0xec,16); mu.mem_write(PPN+0x260,bytes([4,8]))
for ce in range(8): wr32(PPN+0x280+4*ce,ERRL+0x1000*ce)
NPG=int(sys.argv[1]) if len(sys.argv)>1 else 1
mu.mem_write(REQ+8,struct.pack('<H',NPG))
mu.mem_write(REQ+0xe,struct.pack('<HHH',0,NPG,0)); mu.mem_write(REQ+0xe+6,struct.pack('<HHH',0,0,0))
for i in range(NPG):
    mu.mem_write(REQ+0x20+12*i,struct.pack('<III',(100<<7)|i,0,0))
mu.mem_write(DATA,b'\xaa'*0x4000); mu.mem_write(META,b'\x55'*0x40)
STATUS_BYTE=[0x40]
def ret(uc,v):
    uc.reg_write(UC_ARM_REG_R0,v); uc.reg_write(UC_ARM_REG_PC,uc.reg_read(UC_ARM_REG_LR))
def stub_status(uc,addr,size,ud):
    uc.mem_write(uc.reg_read(UC_ARM_REG_R1),bytes([STATUS_BYTE[0]])); log.append(('S',0,0)); ret(uc,1)
def stub_dma(uc,addr,size,ud):
    log.append(('D',addr,uc.reg_read(UC_ARM_REG_R0))); ret(uc,1)
def stub_ident(uc,addr,size,ud): ret(uc,uc.reg_read(UC_ARM_REG_R0))
def stub_ok(uc,addr,size,ud): ret(uc,1)
mu.hook_add(UC_HOOK_CODE,stub_status,begin=0xbff08270,end=0xbff08270)
mu.hook_add(UC_HOOK_CODE,stub_dma,begin=0xbff06cb0,end=0xbff06cb0)   # dma setup
mu.hook_add(UC_HOOK_CODE,stub_ok,begin=0xbff06d14,end=0xbff06d14)    # dma wait
mu.hook_add(UC_HOOK_CODE,stub_ident,begin=0xbff21c68,end=0xbff21c68) # v2p
mu.hook_add(UC_HOOK_CODE,stub_ok,begin=0xbff29b50,end=0xbff29b50)    # cache op
mu.hook_add(UC_HOOK_CODE,stub_ok,begin=0xbff0ae04,end=0xbff0ae04)
mu.reg_write(UC_ARM_REG_SP,STK)
mu.reg_write(UC_ARM_REG_R0,FMI); mu.reg_write(UC_ARM_REG_R1,REQ); mu.reg_write(UC_ARM_REG_R2,DATA); mu.reg_write(UC_ARM_REG_R3,META)
mu.reg_write(UC_ARM_REG_LR,0x70000001); mu.mem_write(0x70000000,b'\x00\xbf\x00\xbf')
try: mu.emu_start(0xbff0af09,0x70000000,count=400000)
except UcError as e: print("ERR",e,hex(mu.reg_read(UC_ARM_REG_PC)),'lr',hex(mu.reg_read(UC_ARM_REG_LR)))
print("r0=",hex(mu.reg_read(UC_ARM_REG_R0)))
names={0x40000:'FMC_ON',0x40008:'IF',0x4000c:'CE',0x40010:'RW',0x40014:'CMD',0x40018:'ADDR0',0x4001c:'ADDR1',0x40020:'ADDRNUM',0x40024:'DATANUM',0x40040:'INTMASK',0x40044:'STATUS',0x40048:'NSTATUS',0x4004c:'SMASK',0:'FMI_CFG',4:'FMI_CTL',0xc:'FMI_STAT',0x10:'FMI_INTEN',0x34:'PIOCFG',0xc0000:'SQ_CE',0xc0004:'SQ4',0xc0014:'SQ_FIFO',0xc0018:'SQ18',0xc0020:'SQ20',0xc002c:'SQ2c'}
for k,a,v in log:
    if k=='S': print('--- status poll')
    elif k=='D': print('--- dma setup', hex(v))
    elif k=='W': print('W %-8s %08x'%(names.get(a-0x31200000,hex(a-0x31200000)),v))
