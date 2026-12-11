# iPad mini 1: 32 GB NAND beside iOS 9.3.5

This profile is for **iPad2,5 / P105AP**, iOS **9.3.5 (13G36)**, and the exact
SanDisk `040471P_SNDSK_19` NAND package with four CAUs and eight FTL banks.
The package firmware, geometry, and iOS build are checked independently. A
different 32 GB package or iOS build must not inherit this profile merely
because the advertised capacity matches.

## What was measured

| Property | Observed value |
| --- | ---: |
| LwVM media size | 32,000,000,000 bytes |
| LwVM chunk size | 32 MiB (8192 logical 4 KiB blocks) |
| LwVM backup header | LBA 8191 |
| FTL bank geometry | 8 banks, 1056 blocks/bank, 256 MLC pages/block |
| FTL logical capacity | 7,812,516 LBAs |
| iOS Data volume before shrink | 7,160,235 HFS blocks |
| Linux volume made | 4 GiB |

The 32 GB SanDisk VFL describes 1052 superblocks. Its context reserves 312
LBAs, and the BTOC/tree layout differs from the four-bank 16 GB profile. The
driver chooses the eight-bank profile from the PPN geometry; physical writes
require the exact firmware and geometry plus the separate full-write gate.
The Linux block driver writes only to the LwVM volume named `Linux`.

The copied 13G36 kernelcache is matched by SHA-256 before its LwVM CRC and
validator functions run under Unicorn. The stock LwVM header, the 4 GiB
three-volume plan, and the committed header passed that validator. The media
geometry is derived from the header: 16, 32, and 64 GB have 16, 32, and 64
MiB chunks respectively, and backup headers at LBAs 4095, 8191, and 16383.
This geometry support does **not** enable a 64 GB physical install; that needs
its own PPN and SFTL profile. [PR #68](https://github.com/rzxvx/Project-Cascadia/pull/68)
supplied the general LwVM calculation; the maintainer asked for that piece to
be separated from the 64 GB driver work.

## Device result

On one iPad2,5 running 13G36, Data's HFS was shrunk by 4 GiB with iOS's
`HFSIOC_RESIZE_VOLUME`. A clean iOS restart and read-only `fsck_hfs` followed.
Linux wrote the planned LwVM header to backup LBA 8191 and then primary LBA
0, read both back, checkpointed the FTL, and remounted. iOS booted on that
context, accepted the header, and passed read-only System and Data fsck.

The Linux volume was formatted ext4 and filled with the desktop root. Ext4
`e2fsck -fn` was clean. A later Linux boot mounted `/dev/ftl0p2` read-write
with labwc running; iOS booted again afterwards. The on-device helper reported
the correct model/build, a 4096 MiB Linux volume, and five matching boot-file
hashes. The patched iBEC and helper boot path were exercised without a host
bundle upload. The automated `install` path below is new and has not yet been
run from a clean checkout on another device.

## Installer path

From the repository root, run `./cascadia a5 install` with the iPad in its
jailbroken iOS and the cable connected. Choose NAND. The installer first reads
both LwVM header copies using the backup LBA derived from the actual media
size. For the 32 GB 13G36 profile it:

1. Builds the kernel from this checkout; the 16 GB prebuilt kernel is refused.
2. Copies the installed 13G36 kernelcache from iOS, verifies its exact hash,
   and uses it only for offline LwVM validation.
3. Builds three boot bundles: read-only header preflight, Linux-volume fill,
   and daily NAND root. The preflight checks that this exact NAND package
   binds and that the FTL exposes both existing iOS partitions before Data is
   resized.
4. Prepares a 13G36 Cascadia app before Data is resized. On a Mac with Xcode,
   it builds from source. On Linux it patches the hash-pinned release app and
   signs the two modified executables with `ldid` on the jailbroken iPad. A
   changed release is refused; `DECK=/path/to/verified-13G36.deb` can supply a
   separately built package.
5. Asks for the Linux volume size and for every device write. A stopped run
   can be resumed with the same `./cascadia a5 install` command.

`NAND_SIZE=4 ./cascadia a5 install` selects 4 GiB without the size prompt. The
size is constrained by Data's free space, with 1 GiB left free, and the plan
preserves at least 2 GiB of Data. The 16 GB 12H321 route retains its existing
prebuilt/source behavior. Unsupported build/media pairs stop before the
installer can resize Data. A 64 GB header can be inspected with
`./cascadia a5 nand-volume status`, but `install` refuses it until a physical
64 GB profile is verified.

The 13G36 **remove/grow-back path remains gated**. Back up the Linux root with
`./cascadia a5 nand-volume backup` before work that would replace it. The
32 GB install adds a new tested route; it does not make other iOS 9 devices
safe for NAND writes.

## Reproducible offline checks

The C LwVM geometry test in `tests/test-lwvm-geometry.c` covers 16, 32, and
64 GB backup locations, partition translation, and refusal when an FTL is
smaller than the claimed media. `tools/nand-volume/lwvm.py` computes the same
geometries and validates plans with the exact installed iOS kernelcache.
The eight-bank `nand-offline` harness has read, writer, fault, recovery, and
LwVM tests against the captured 32 GB package; its overlay changes no device
data. The 16 GB reference tests must continue to pass when changing common
FTL code.
