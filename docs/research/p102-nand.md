# P102AP (iPad 4, A6X) NAND — first poking, read-only (2026-11-17)

Goal: a Linux storage driver for the iPad 4's NAND (32 GB, LwVM/HFS+ under iOS;
no Linux driver yet, so no disk swap and no Android install).

## What the A5 already gives us

The iPad mini has `patches/files/drivers/mtd/devices/mtd-apple-h2fmi.c` (read-only
MTD per die, PIO), `tools/nand/{ppn,nandctl,iosnand}.c` and `docs/research/p105-nand.md`
(whole read stack decoded from iBEC, FTL metadata layout, iosnand block devices).
`config/p102ap.config` already sets `CONFIG_MTD_APPLE_H2FMI=y`, but
`dts/p102ap.dts` has **no NAND node**, so nothing binds.

## A6X differences (ADT / ioreg)

| | A5 (p105) | A6X (p102) |
|---|---|---|
| FMI compatible | fmi,s5l8940x | fmi,s5l8955x / 8950x / 8920x |
| CAUs per CE | 2 | 4 (`caus-ce`) |
| blocks per CAU | 1064 | 2088 (`blocks-cau` 0x828) |
| pages per block | 256 MLC / 128 SLC | 128 MLC (`#block-pages`) |
| page | 16384 + 64 | same; `#ce` 2, one per channel (`ce-bitmap` 0x101) |
| ppn-spec-version | 1.5.5 | 0x05050100, `ppn-ftl-ver` 2 |
| extra | | `reg-dqs-delay` 0xc0000000, `enable-vref`, `enable-diff-dqs/re`, DLL training |

Same reg windows (FMI/FMC/ECC at 0x31200000/0x31300000, +0x40000, +0x80000),
IRQ 0x21/0x22, so the DT node can be copied.

## State left by the iOS -> kDFU -> Linux chain (userspace `nandctl`, read-only)

Built with docker `cascadia-build`, run over `/dev/mem`:

- **FMI0 clock gates are OFF** (PMGR 0x3f1010c4/c8 = 0x200 / 0x2ff); FMI1 gates on.
  `nandctl` refuses to touch FMI0. (A5: both on.)
- FMI1 FMC: ON=5 (DDR), +0x70/74/78 = `c0000000 08050301 05034c1e` (0xc0000000 is the
  ADT `reg-dqs-delay`, so iBoot/IOP did program it; A5 values were `00c40000 03020100 01011d0b`).
- `readid 1 0` answers, but the bytes are the PPN ID doubled **and shifted by one byte**
  (`50 50 50 4e 4e 01 01 05` = doubled `50 50 4e 01 05 05` starting at index 1). The device
  is there (ADT readid is `50 50 4e 01 05 05`); the capture timing is off.
- Every PPN status (`77 7D`) reads **0x50**, not 0x40; get-feature 0x9080, device params
  and page 0 all come back all-zero.  iBEC's `h2fmi_ppn_get_operation_status` (iBEC.dec
  0x9ff07a10) sends `77 7D` then tests **bit 0x10** of the status and records it as an
  error (`fmi->ppn` +0x264/+0x268 = "error pending", then the error list is read).
  So 0x50 = ready + error pending, not "ready".  iBEC's get_device_params requires exactly 0x40.

Reading: the bus is in the state the iOS IOP left it, not the state iBEC's init leaves.
The A5 read path works because iBoot leaves the NAND initialised; here we need to do the
init ourselves (or have our chain run it).

## iBEC reference (p102, build/firmware-p102/iBEC.dec, base 0x9ff00000, literals at 0xbff00000)

Tooling: `tools/p102/kcre/ibec-dis.py` (capstone Thumb, whole image -> ibec.s) and
`ibec-show.sh START END`.  Functions found:

| address | what |
|---|---|
| 0x9ff03060 | h2fmiInit (strings "PPN Device Detected", "missing or corrupted firmware") |
| 0x9ff03c64 area | h2fmiTrainDLL |
| 0x9ff08b30 | h2fmi_ppn_init_channel (allocs error list, then 0x9ff09f40) |
| 0x9ff08bd0 / 0x9ff08c18 / 0x9ff08ccc | per-CE: PPN debug flags (features 0xa0/0x1a0/0x480), `ppn15_enable_optional_signals` (diff DQS, feature 0x4080 ...) |
| 0x9ff07860 | PPN set-feature (fmi, ce, feature, data, len...) |
| 0x9ff0861c | h2fmi_ppn_get_device_params (92 97, status must be 0x40) |
| 0x9ff07a10 | get operation status (77 7D) incl. the 0x10 error bit |
| 0x9ff07a78 | single command byte |
| 0x9ff07c5c | command + address + second command |

## Next

1. Decode `h2fmi_ppn_init_channel` (0x9ff09f40 onwards), `h2fmiTrainDLL` and the PPN 1.5
   optional-signal features; compare to what ppn.c does (A5 had none of that).
2. Prove it from userspace with `nandctl` first (add the init), as read-only.
3. Then DT node + driver changes (4 CAUs, 2088 blocks, 128 pages, FMI0 clock gate), then the
   iosnand-style FTL read on top (A6X FTL is `AppleSwissPPNFTL`, ppn-ftl-ver 2, same family).
4. Alternative cheap route: patch the iBEC we boot Linux from so it runs its own NAND init
   before handoff (iBoot does that on A5); then ppn.c-style reads may work unchanged.
