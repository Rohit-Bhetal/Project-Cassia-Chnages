# Offline tests for the Swiss FTL core

Spec section 8.1 against a raw NAND dump, plus the writer on an in-memory
overlay of the dump. The dump is only ever read.

    make
    ./nandtest "<dump-dir>" --write "<nand-backup>/I1"

`make check` runs `cachetest`, which needs no dump: the write cache
(`sftl_cache.c`) calls nothing but `sftl_write()`, so it is checked against a
stand-in that counts what the real one would have cost — one program per page
touched, one sibling read per mapped slot the caller did not supply. Staging,
read-your-writes, the full page at one program and no sibling read, eviction
and its preference for a page it can write for free, flush order, a failed
write-back, a wedged writer, and `write_cache=0`.

Its last test is the one that matters: 4000 random operations are run twice,
once through the cache and once straight through `sftl_write()`, and the two
must leave **byte-identical media** -- the cache has to be invisible. Every
read along the way is checked against a reference, and the cache's own
invariants after every operation. It prints what each pass cost, which is
also where the gain is characterised: sequential one-LBA writes come out at
1191 programs against 4000, scattered ones at 3763 against 4000.

`<dump-dir>` holds `bus{N}-cau{C}.b{S}.bin` + `.st` for S = 0, 500, 1000 (the
`w0c` dump). The third argument is optional: a prefix of saved LwVM headers,
parsed as a check. Without `--write`, only the read-side tests run.

The writer tests enforce on the overlay what the hardware requires: erase before
program, ascending pages in a block, no touching of non-FTL blocks. The tests
cover partial pages and siblings, close and BTOC, commit, crash replay, reclaim,
tree compaction and remount, and the write cache: staging, read-your-writes
before a flush, a full page costing one program and no sibling read, and
eviction when more pages are staged than it holds.

Credit: the format and the first write path on this package are the work of
crystal-lized.
