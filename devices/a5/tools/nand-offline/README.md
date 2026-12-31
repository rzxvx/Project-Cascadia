# Offline tests for the Swiss FTL core

Spec section 8.1 against a raw NAND dump, plus the writer on an in-memory
overlay of the dump. The dump is only ever read.

    make
    ./nandtest "<dump-dir>" --write "<nand-backup>/I1"

`<dump-dir>` holds `bus{N}-cau{C}.b{S}.bin` + `.st` for S = 0, 500, 1000 (the
`w0c` dump). The third argument is optional: a prefix of saved LwVM headers,
parsed as a check. Without `--write`, only the read-side tests run.

The writer tests enforce on the overlay what the hardware requires: erase before
program, ascending pages in a block, no touching of non-FTL blocks. The tests
cover partial pages and siblings, close and BTOC, commit, crash replay, reclaim,
tree compaction and remount. They start with a context whose tree section is 16
LBAs, the length iOS writes on a freshly restored disk (#59): the writer's
padding forced to 16 for one commit, the remount has to take it back with the
same map, and the same context with its tree cut short has to be refused. On a
dump whose tree needs more than 16 LBAs, the top of the LBA space is unmapped
in memory first so that it fits.

`make test` builds and runs `vfltest`, a synthetic 030800P regression that needs
no NAND dump or hardware. It checks per-profile geometry and last-superblock
mapping, both ordinary VFL pointers into block 2087 and the post-rollover
`0x8001`..`0x8004` pointers into block 2086, plus out-of-range pages, wrong
table sections and tables that are not older than their header. The current
`sftl_load_vfl()` path is exercised entirely with synthetic data.

Credit: the format and the first write path on this package are the work of
crystal-lized.
