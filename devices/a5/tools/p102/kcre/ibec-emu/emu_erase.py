exec(open('/tmp/ib/emu.py').read())
FMI=0x70010000; PPN=0x70020000; REQ=0x70030000; STK=0x700f0000
wr32(FMI+4,0x31200000); mu.mem_write(FMI+0x1e8,struct.pack('<H',0xffff)); wr32(FMI+0x1e4,PPN)
wr32(PPN+0xe8,8); mu.mem_write(PPN+0x260,bytes([4,8])); 
# request: group0 -> ce 0, 2 entries starting at 0; group1 empty
mu.mem_write(REQ+0xe,struct.pack('<HHH',0,2,0)); mu.mem_write(REQ+0xe+6,struct.pack('<HHH',0,0,0))
for i,blk in enumerate((100,101)):
    mu.mem_write(REQ+0x20+12*i,struct.pack('<III',blk<<7,0,0))
STATUS_BYTE=[0x40]
def stub_status(uc,addr,size,ud):
    r1=uc.reg_read(UC_ARM_REG_R1)
    uc.mem_write(r1,bytes([STATUS_BYTE[0]]))
    uc.reg_write(UC_ARM_REG_R0,1)
    uc.reg_write(UC_ARM_REG_PC,uc.reg_read(UC_ARM_REG_LR))
    log.append(('S',0,0))
mu.hook_add(UC_HOOK_CODE,stub_status,begin=0xbff08270,end=0xbff08270)
mu.reg_write(UC_ARM_REG_SP,STK); mu.reg_write(UC_ARM_REG_R0,FMI); mu.reg_write(UC_ARM_REG_R1,REQ)
mu.reg_write(UC_ARM_REG_LR,0x70000001)
mu.mem_write(0x70000000,b'\x00\xbf\x00\xbf')
try:
    mu.emu_start(0xbff080f1,0x70000000,count=200000)
except UcError as e: print("ERR",e, hex(mu.reg_read(UC_ARM_REG_PC)))
print("r0=",hex(mu.reg_read(UC_ARM_REG_R0)))
names={0x40000:'FMC_ON',0x40008:'IF',0x4000c:'CE',0x40010:'RW',0x40014:'CMD',0x40018:'ADDR0',0x4001c:'ADDR1',0x40020:'ADDRNUM',0x40024:'DATANUM',0x40040:'INTMASK',0x40044:'STATUS',0x40048:'NSTATUS',0x4004c:'SMASK',0:'FMI_CFG',4:'FMI_CTL',0xc:'FMI_STAT',0x10:'FMI_INTEN',0x34:'PIOCFG'}
for k,a,v in log:
    if k=='S': print('--- status poll (77 7D done by 0x8270) ---')
    if k=='W': print('W %-9s %08x'%(names.get(a-0x31200000,hex(a-0x31200000)),v))
