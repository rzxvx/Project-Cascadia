# iPad mini 1: Linux only, UBI on the NAND (`disk=ubi`)

iOS erased; the blocks the VFL gives Apple's FTL become one MTD device, UBI and
UBIFS on it in SLC mode, and stage 1 boots `root=ubi0:rootfs`. Boot, firmware,
NVRAM, syscfg, diag, the signature block, the VFL context and bad blocks are
never mapped, so nothing here can address them. Every cold boot is the Pico's
checkm8 and `./cascadia a5 flash` (iBoot finds no iOS and shows Recovery).
Checked on one iPad2,5 (040472P_HYNIX_B_) on 2026-12-03 `[THIS]`; nothing on
any other package.

## The driver: `apple_ftl.mtd` (`apple_mtd.c`, `CONFIG_APPLE_PPN_MTD`)

| parameter | meaning |
|---|---|
| `mtd=1` / `0` | create / remove the MTD device; refused while the FTL is mounted, and the FTL refuses to mount while it exists |
| `mtd_area=ftl` | usage `0x0000` below the superblock count, never block 0 (4213 blocks here) |
| `mtd_area=reserved` | the VFL's `0xbff0` spares only (six here): UBI tried beside a working iOS |
| `mtd_slc=1` | the package's SLC rows: 128 pages of 16 KiB, a 2 MiB eraseblock, no paired-page loss on a power cut; UBI refuses MLC |
| `mtd_write=1` | program and erase; also needs `apple_ppn.allow_write=1` |
| `mtd_confirm=erase-ios` | a writable `ftl` attach over whatever is there: the one-time install |
| `mtd_confirm=ubi-only` | a writable attach only if page 0 of every mapped block is blank or UBI's EC header (`UBI#`): the boot command line |
| `mtd_verify=1` | read back every programmed page (default on; the boot line turns it off) |
| `mtd_limit=N` | at most N eraseblocks, for bring-up |

The map is rebuilt from the VFL tables at every attach; they are only read.
Eraseblocks go block by block across the four banks. Pages carry metadata type
`0xa5` (no Apple layer uses it). Read status `0x40` is good, `0x42` (refresh
due) is `-EUCLEAN` so UBI scrubs the block, `0x49` reads as `0xff`, anything
else is `-EBADMSG`. A block whose page 0 reads retired (`0x45`) is bad; one UBI
marks bad stays bad until the next attach.

Why `ubi-only` on the boot line: on iOS's own media (this unit's dump, 8.4.1
freshly restored) page 0 of 3464 of the 4213 FTL blocks is blank and 749 hold
iOS data `[THIS: nandtest --vfl-map]`. With `erase-ios` on the command line, an
image booted by mistake on an iPad that still has iOS would let UBI write its
fastmap into a disk that is 82 % blank before the mount failed. `ubi-only`
refuses the attach there, stage 1 falls back to NFS / RAM, and iOS is untouched.

## Ladder `[THIS, 2026-12-03]`

1. **Map, offline.** `nandtest DUMP --vfl-map`: per bank 1053/1053/1053/1054 FTL
   blocks, 0 excluded; six `0xbff0` spares (bank 0 1054, bank 1 1054-1056,
   bank 3 1055-1056), all erased. Page-0 classification and the
   `ubi-only` verdict above.
2. **The six spares, beside iOS.** `ppn_rung2 action=survey` before;
   `mtd_area=reserved mtd_write=1`: 6 eraseblocks, 0 bad. `nandwrite` 2 MiB
   random 0.44 s (read-back verify on), `dd` back 0.21 s, sha256 equal.
   `ubiformat`, `ubiattach` (6 good PEBs), `ubimkvol`, `ubiupdatevol` 1 MiB,
   read back equal; MTD and UBI detached and attached again, equal. Erased; the
   survey after is byte-identical to the one before on the six and their
   neighbours (0/1053, 0/1055, 1/1053, 1/1057, 3/1054, 3/1057). Gates checked:
   `mtd_area=ftl mtd_write=1` without a confirm refused; FTL `mount=1` while the
   MTD device exists refused.
3. **The FTL area, read-only.** 4213 eraseblocks, 8426 MiB SLC, 0 bad, attach
   6.7 s; reads clean.
4. **Install.** `mtd_confirm=erase-ios`: `flash_erase /dev/mtd0 0 0` 12.5 s,
   `ubiformat` 34.5 s, `ubiattach` 13.3 s (4213 good, 0 bad, 0 corrupted, 83
   reserved for bad PEBs), one dynamic volume `rootfs`, UBIFS zstd: 7.5 GiB.
   The release's desktop root (556 MB tar) over the cable in 2 m 25 s, then the
   GPU pack and `p105-nand-init`; 393 MiB used. Detached and attached cold,
   mounted read-only: files and hashes as written.
5. **Boot.** Pico checkm8, `FLASH_OUT=... ./cascadia a5 flash --no-link
   --no-uart`: `root=ubi0:rootfs`, `ubifs rw,noatime,compr=zstd`; attach 13 s
   from stage 1's start; labwc, the GPU (`/dev/dri`), Wi-Fi; a 32 MiB file
   written, caches dropped, read back equal. No UBI, UBIFS or apple_mtd error.

Not shown yet: the boot with `ubi-only` (built, not booted), a boot attaching
by fastmap, a power cut while writing, wear over time, any package but this one.

## Doing it

On an iPad mini 1 whose data is backed up (and a raw dump kept: `nandctl
dump`), from the RAM boot of the `disk=ubi` image (stage 1 finds no UBI and
falls back; `ubi-only` keeps the attach off iOS's media):

    echo 0 > /sys/module/apple_ppn/parameters/hold_probe
    echo 31200000.ppn > /sys/bus/platform/drivers/apple-ppn/bind
    p=/sys/module/apple_ftl/parameters
    echo ftl > $p/mtd_area; echo 1 > $p/mtd_write; echo erase-ios > $p/mtd_confirm
    echo 1 > $p/mtd
    flash_erase /dev/mtd0 0 0      # first: ubiformat over iOS's data hangs (below)
    ubiformat /dev/mtd0 -y
    ubiattach -p /dev/mtd0 && ubimkvol /dev/ubi0 -N rootfs -m
    mount -t ubifs -o compr=zstd,noatime ubi0:rootfs /mnt
    # unpack the desktop root, the GPU pack, rootfs/nand/sbin/p105-nand-init

The image: `disk=ubi` in `build/install.conf`, then `./cascadia a5 build`
(`scripts/nand-ubi-dtb.sh` swaps the tree in). `ubiattach`, `ubiformat`,
`flash_erase` come from `mtd-utils-ubi` and `mtd-utils-flash` in the base
packages.

## Pitfalls met

- `ubiformat` straight over iOS's data never finished: every SLC read of an
  MLC-programmed page is status `0x61`, `-EBADMSG`, and libscan retries it
  (minutes on one block). `flash_erase` first, and it is quick.
- BusyBox `nandwrite` has no `-q`; Alpine's `mtd-utils-ubi` needs `lzo`.
- `scripts/add-apk-packages.sh` could not run twice: `cp -a` cannot overwrite
  the `mount.nfs` it had installed `4511`. It removes the file first now.
