// SPDX-License-Identifier: GPL-2.0-only
/*
 * The write cache (sftl_cache.c) on its own, with no media.
 *
 * sftl_cache.c calls nothing but sftl_write(), so the whole of it can be
 * checked against a stand-in that keeps one byte per LBA and counts what the
 * real one would have cost: one program per page touched, and a sibling read
 * for every mapped slot of that page the caller did not supply.  Unlike
 * nandtest this needs no dump, so it runs on any machine.
 *
 *     make cachetest && ./cachetest
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sftl.h"
#include "sftl_port.h"

static int checks_failed, checks_passed;

#define CHECK(cond, fmt, ...) do {					\
		if (cond) {						\
			checks_passed++;				\
			printf("  ok   " fmt "\n", ##__VA_ARGS__);	\
		} else {						\
			checks_failed++;				\
			printf("  FAIL " fmt "\n", ##__VA_ARGS__);	\
		}							\
	} while (0)

/* ---- stand-in for the media ------------------------------------------- */

#define NLBA		4096u
#define PROG_LOG	512u

static u8 media[NLBA];		/* fill byte per LBA; 0 = never written */
static unsigned long programs, sibling_reads;
static u32 prog_order[PROG_LOG];
static unsigned int n_prog;
static int write_errno;		/* non-zero: every sftl_write fails with it */

static void media_reset(void)
{
	memset(media, 0, sizeof(media));
	programs = sibling_reads = 0;
	n_prog = 0;
	write_errno = 0;
}

static void counters_reset(void)
{
	programs = sibling_reads = 0;
	n_prog = 0;
}

int sftl_write(struct sftl *fs, u32 lba, u32 count, const u8 *src)
{
	(void)fs;
	if (write_errno)
		return write_errno;
	if (lba + count > NLBA || lba + count < lba)
		return -EINVAL;

	while (count) {
		u32 base = lba & ~(SFTL_LBAS_PER_PAGE - 1);
		u32 n = SFTL_LBAS_PER_PAGE - (lba - base);
		u32 s;

		if (n > count)
			n = count;
		/* What the real writer pays to rebuild the rest of the page. */
		for (s = 0; s < SFTL_LBAS_PER_PAGE; s++) {
			u32 l = base + s;

			if (l < lba || l >= lba + n)
				if (media[l])
					sibling_reads++;
		}
		for (s = 0; s < n; s++)
			media[lba + s] = src[(size_t)s * SFTL_LBA_SIZE];
		if (n_prog < PROG_LOG)
			prog_order[n_prog++] = base;
		programs++;
		src += (size_t)n * SFTL_LBA_SIZE;
		lba += n;
		count -= n;
	}
	return 0;
}

/* ---- a writer with nothing in it but the cache ------------------------ */

static struct sftl *fs_new(bool with_cache)
{
	struct sftl *fs = calloc(1, sizeof(*fs));

	fs->reported_lbas = NLBA;
	fs->total_lbas = NLBA;
	fs->wr = calloc(1, sizeof(*fs->wr));
	if (with_cache && sftl_cache_init(fs)) {
		printf("  FAIL cache_init\n");
		checks_failed++;
	}
	return fs;
}

static void fs_free(struct sftl *fs)
{
	sftl_cache_exit(fs);
	free(fs->wr);
	free(fs);
}

/* A whole page of one byte, so it serves a write of one LBA or of four. */
static u8 *lba_buf(u8 fill)
{
	static u8 buf[SFTL_PAGE_SIZE];

	memset(buf, fill, sizeof(buf));
	return buf;
}

/*
 * A buffer whose LBAs differ from one another, so a run written at the wrong
 * offset cannot pass for one written at the right one.  Never 0: the media
 * model uses 0 for "never written".
 */
#define MAX_RUN		16u

static u8 stamp(u32 lba, u8 tag)
{
	u8 v = (u8)(lba * 31u + tag * 131u);

	return v ? v : 1;
}

static u8 *run_buf(u32 lba, u32 count, u8 tag)
{
	static u8 buf[MAX_RUN * SFTL_LBA_SIZE];
	u32 i;

	for (i = 0; i < count; i++)
		memset(buf + (size_t)i * SFTL_LBA_SIZE, stamp(lba + i, tag),
		       SFTL_LBA_SIZE);
	return buf;
}

static bool media_is(u32 lba, u8 fill)
{
	return media[lba] == fill;
}

/*
 * A few tests want a working set to stay resident, so they need a cache of at
 * least this many entries.  They are skipped rather than failed if
 * SFTL_WCACHE_PAGES is tuned below it; the rest hold at any size.
 */
#define NEEDS_ENTRIES	8u

static bool too_small(const char *name, u32 need)
{
	if (SFTL_WCACHE_PAGES >= need)
		return false;
	printf("  skip %s: needs %u entries, built with %u\n", name, need,
	       SFTL_WCACHE_PAGES);
	return true;
}

/*
 * The eviction tests stage one page past capacity from their own base, so a
 * cache tuned very large outgrows the model's media rather than the driver.
 */
static bool wont_fit(const char *name, u32 base)
{
	if (base + (SFTL_WCACHE_PAGES + 1) * SFTL_LBAS_PER_PAGE <= NLBA)
		return false;
	printf("  skip %s: %u entries outgrow the model's %u LBAs\n", name,
	       SFTL_WCACHE_PAGES, NLBA);
	return true;
}

/* ---- the tests --------------------------------------------------------- */

static void test_staging_and_full_page(void)
{
	struct sftl *fs = fs_new(true);
	u8 out[SFTL_LBA_SIZE];
	unsigned int i, bad = 0;

	printf("== staging and the full page\n");
	media_reset();

	for (i = 0; i < SFTL_LBAS_PER_PAGE; i++)
		if (sftl_write_cached(fs, 100 * SFTL_LBAS_PER_PAGE + i, 1,
				      lba_buf(0x10 + i)))
			bad++;
	CHECK(!bad, "four single-LBA writes staged");
	CHECK(programs == 0, "staging programs nothing (%lu)", programs);
	CHECK(fs->wr->wc->used == 1, "one entry used (%u)", fs->wr->wc->used);

	/* Read-your-writes while it is still only in RAM. */
	CHECK(sftl_cache_lookup(fs, 100 * SFTL_LBAS_PER_PAGE + 2, out) &&
	      out[0] == 0x12, "cached LBA reads back before the flush");
	CHECK(!sftl_cache_lookup(fs, 999, out), "an LBA never written is not cached");

	CHECK(!sftl_cache_flush(fs), "flush");
	CHECK(programs == 1, "a full page is one program (%lu)", programs);
	CHECK(sibling_reads == 0, "a full page reads no sibling (%lu)", sibling_reads);
	CHECK(fs->wr->wc->used == 0, "the cache is empty again (%u)", fs->wr->wc->used);
	for (i = 0; i < SFTL_LBAS_PER_PAGE; i++)
		if (!media_is(100 * SFTL_LBAS_PER_PAGE + i, 0x10 + i))
			bad++;
	CHECK(!bad, "all four LBAs reached the media");

	/* Overwriting the same page costs no sibling read either. */
	counters_reset();
	for (i = 0; i < SFTL_LBAS_PER_PAGE; i++)
		sftl_write_cached(fs, 100 * SFTL_LBAS_PER_PAGE + i, 1, lba_buf(0x20 + i));
	CHECK(!sftl_cache_flush(fs), "flush of the overwrite");
	CHECK(programs == 1 && sibling_reads == 0,
	      "whole-page overwrite: %lu programs, %lu siblings", programs, sibling_reads);

	fs_free(fs);
}

static void test_cost_against_no_cache(void)
{
	struct sftl *fs = fs_new(true);
	unsigned long cached_progs, cached_reads;
	unsigned int i;

	printf("== what the cache saves\n");

	/* With the cache: four slots of one mapped page, one at a time. */
	media_reset();
	for (i = 0; i < SFTL_LBAS_PER_PAGE; i++)
		media[200 * SFTL_LBAS_PER_PAGE + i] = 0xaa;	/* already mapped */
	counters_reset();
	for (i = 0; i < SFTL_LBAS_PER_PAGE; i++)
		sftl_write_cached(fs, 200 * SFTL_LBAS_PER_PAGE + i, 1, lba_buf(0x30 + i));
	sftl_cache_flush(fs);
	cached_progs = programs;
	cached_reads = sibling_reads;

	/* Without it: the same four writes straight through. */
	media_reset();
	for (i = 0; i < SFTL_LBAS_PER_PAGE; i++)
		media[200 * SFTL_LBAS_PER_PAGE + i] = 0xaa;
	counters_reset();
	for (i = 0; i < SFTL_LBAS_PER_PAGE; i++)
		sftl_write(fs, 200 * SFTL_LBAS_PER_PAGE + i, 1, lba_buf(0x30 + i));

	CHECK(cached_progs == 1 && cached_reads == 0,
	      "cached: %lu programs, %lu sibling reads", cached_progs, cached_reads);
	CHECK(programs == 4 && sibling_reads == 12,
	      "uncached: %lu programs, %lu sibling reads", programs, sibling_reads);

	/* A partial page still pays, but only once instead of per write. */
	media_reset();
	for (i = 0; i < SFTL_LBAS_PER_PAGE; i++)
		media[300 * SFTL_LBAS_PER_PAGE + i] = 0xaa;
	counters_reset();
	sftl_write_cached(fs, 300 * SFTL_LBAS_PER_PAGE + 1, 1, lba_buf(0x40));
	sftl_write_cached(fs, 300 * SFTL_LBAS_PER_PAGE + 2, 1, lba_buf(0x41));
	sftl_cache_flush(fs);
	CHECK(programs == 1 && sibling_reads == 2,
	      "partial page: %lu programs, %lu siblings (two slots left)",
	      programs, sibling_reads);

	fs_free(fs);
}

static void test_eviction(void)
{
	struct sftl *fs = fs_new(true);
	u32 p0 = 400 * SFTL_LBAS_PER_PAGE;
	unsigned int i, bad = 0;

	printf("== eviction\n");
	if (wont_fit("eviction", p0)) {
		fs_free(fs);
		return;
	}
	media_reset();

	/* Exactly as many distinct pages as the cache holds: nothing evicted. */
	for (i = 0; i < SFTL_WCACHE_PAGES; i++)
		if (sftl_write_cached(fs, p0 + i * SFTL_LBAS_PER_PAGE, 1, lba_buf(0x50)))
			bad++;
	CHECK(!bad, "%u pages staged", SFTL_WCACHE_PAGES);
	CHECK(programs == 0, "a full cache has still programmed nothing (%lu)", programs);
	CHECK(fs->wr->wc->used == SFTL_WCACHE_PAGES, "every entry used (%u)",
	      fs->wr->wc->used);

	/* One more has to push something out. */
	CHECK(!sftl_write_cached(fs, p0 + SFTL_WCACHE_PAGES * SFTL_LBAS_PER_PAGE, 1,
				 lba_buf(0x50)), "one page past capacity");
	CHECK(programs == 1, "exactly one page evicted (%lu)", programs);
	CHECK(fs->wr->wc->used == SFTL_WCACHE_PAGES, "still full (%u)", fs->wr->wc->used);
	CHECK(prog_order[0] == p0, "the oldest entry is the one evicted (%u)", prog_order[0]);

	CHECK(!sftl_cache_flush(fs), "flush the rest");
	for (i = 0; i <= SFTL_WCACHE_PAGES; i++)
		if (!media_is(p0 + i * SFTL_LBAS_PER_PAGE, 0x50))
			bad++;
	CHECK(!bad, "every staged page reached the media");
	CHECK(fs->wr->wc->used == 0, "the cache is empty (%u)", fs->wr->wc->used);

	fs_free(fs);
}

static void test_eviction_prefers_a_full_page(void)
{
	struct sftl *fs = fs_new(true);
	u32 p0 = 500 * SFTL_LBAS_PER_PAGE;
	u32 partial = p0;		/* staged first, so also the oldest */
	unsigned int i;

	printf("== eviction prefers a page it can write for free\n");
	if (too_small("eviction preference", 2) ||	/* one entry: no choice */
	    wont_fit("eviction preference", p0)) {
		fs_free(fs);
		return;
	}
	media_reset();

	/* The oldest entry is partial; every other one is complete. */
	sftl_write_cached(fs, partial + 1, 1, lba_buf(0x60));
	for (i = 1; i < SFTL_WCACHE_PAGES; i++)
		sftl_write_cached(fs, p0 + i * SFTL_LBAS_PER_PAGE, SFTL_LBAS_PER_PAGE,
				  lba_buf(0x61));

	counters_reset();
	sftl_write_cached(fs, p0 + SFTL_WCACHE_PAGES * SFTL_LBAS_PER_PAGE, 1, lba_buf(0x62));
	CHECK(programs == 1, "one page evicted (%lu)", programs);
	CHECK(prog_order[0] != partial,
	      "the partial page was kept, not evicted (evicted %u, partial %u)",
	      prog_order[0], partial);
	CHECK(sftl_cache_lookup(fs, partial + 1, lba_buf(0)),
	      "the partial page is still in the cache");

	fs_free(fs);
}

static void test_flush_is_ordered(void)
{
	struct sftl *fs = fs_new(true);
	u32 p0 = 600 * SFTL_LBAS_PER_PAGE;
	unsigned int i, bad = 0;

	printf("== flush order\n");
	if (too_small("flush order", NEEDS_ENTRIES)) {
		fs_free(fs);
		return;
	}
	media_reset();

	/* Stage eight pages newest-first, so LRU order is the reverse of LBA order. */
	for (i = 8; i-- > 0; )
		sftl_write_cached(fs, p0 + i * SFTL_LBAS_PER_PAGE, 1, lba_buf(0x70));
	counters_reset();
	CHECK(!sftl_cache_flush(fs), "flush");
	CHECK(programs == 8, "eight programs (%lu)", programs);
	for (i = 1; i < n_prog; i++)
		if (prog_order[i] <= prog_order[i - 1])
			bad++;
	CHECK(!bad, "written back lowest LBA first");

	fs_free(fs);
}

static void test_refusals(void)
{
	struct sftl *fs = fs_new(true);
	u8 out[SFTL_LBA_SIZE];

	printf("== refusals and the off switch\n");
	media_reset();

	CHECK(sftl_write_cached(fs, NLBA - 1, 4, lba_buf(0x80)) == -EINVAL,
	      "a write past the end is refused");
	CHECK(sftl_write_cached(fs, 0xfffffff0u, 0x20, lba_buf(0x80)) == -EINVAL,
	      "a wrapping write is refused");
	CHECK(programs == 0, "a refused write programs nothing (%lu)", programs);

	/* A failing media write leaves the entry dirty and reports it. */
	sftl_write_cached(fs, 700 * SFTL_LBAS_PER_PAGE, SFTL_LBAS_PER_PAGE, lba_buf(0x81));
	write_errno = -ENOSPC;
	CHECK(sftl_cache_flush(fs) == -ENOSPC, "a failed write-back is reported");
	CHECK(fs->wr->wc->used == 1, "the entry stays dirty (%u)", fs->wr->wc->used);
	write_errno = 0;
	CHECK(!sftl_cache_flush(fs) && fs->wr->wc->used == 0, "and flushes once it can");

	/* A wedged writer takes nothing more. */
	fs->wr->wedged = true;
	CHECK(sftl_write_cached(fs, 0, 1, lba_buf(0x82)) == -EIO, "wedged: write refused");
	CHECK(sftl_cache_flush(fs) == 0, "wedged: flush of an empty cache is fine");
	sftl_cache_lookup(fs, 0, out);	/* must not crash */
	fs->wr->wedged = false;

	fs_free(fs);

	/* apple_ftl.write_cache=0: no cache, every write goes straight through. */
	fs = fs_new(false);
	counters_reset();
	CHECK(!fs->wr->wc, "no cache allocated");
	CHECK(!sftl_write_cached(fs, 800 * SFTL_LBAS_PER_PAGE, 1, lba_buf(0x90)),
	      "write without a cache");
	CHECK(programs == 1, "it programmed at once (%lu)", programs);
	CHECK(!sftl_cache_lookup(fs, 800 * SFTL_LBAS_PER_PAGE, out),
	      "nothing is ever cached");
	CHECK(!sftl_cache_flush(fs), "flush without a cache is a no-op");
	fs_free(fs);
}

/* ---- the deep one: the cache must be invisible ------------------------- */

#define NOPS	4000u

struct op {
	u32 lba, count;
	u8 tag;
	bool flush;
};

static struct op ops[NOPS];

static u32 rnd_state = 12345;

static u32 rnd(void)
{
	rnd_state = rnd_state * 1103515245u + 12345u;
	return rnd_state >> 8;
}

enum where { SCATTERED, SEQUENTIAL };

static void ops_build(u32 max_run, enum where w)
{
	unsigned int i;
	u32 next = 0;

	rnd_state = 12345;
	for (i = 0; i < NOPS; i++) {
		ops[i].count = rnd() % max_run + 1;
		if (w == SCATTERED) {
			/*
			 * A small span, so pages are revisited often and the
			 * cache is exercised rather than merely filled.
			 */
			ops[i].lba = rnd() % (600 - MAX_RUN);
		} else {
			/* What a filesystem's writeback looks like. */
			ops[i].lba = next;
			next += ops[i].count;
			if (next > NLBA - MAX_RUN)
				next = 0;
		}
		ops[i].tag = (u8)(rnd() & 0xff);
		ops[i].flush = (rnd() % 16) == 0;
	}
}

/* used must equal the entries in use, and no base may appear twice. */
static bool cache_consistent(struct sftl *fs)
{
	struct sftl_wcache *c = fs->wr->wc;
	unsigned int i, j, n = 0;

	for (i = 0; i < SFTL_WCACHE_PAGES; i++) {
		if (c->ent[i].base == SFTL_UNMAPPED)
			continue;
		n++;
		if (c->ent[i].base % SFTL_LBAS_PER_PAGE)
			return false;
		if (!c->ent[i].valid)
			return false;	/* in use but holding nothing */
		for (j = i + 1; j < SFTL_WCACHE_PAGES; j++)
			if (c->ent[j].base == c->ent[i].base)
				return false;
	}
	return n == c->used;
}

static void test_cache_is_invisible(const char *what, u32 max_run, enum where w)
{
	static u8 ref[NLBA];		/* what every LBA should hold */
	static u8 with_cache[NLBA];
	struct sftl *fs;
	unsigned long cached_progs, cached_reads, plain_progs, plain_reads;
	unsigned int i, j;
	unsigned int bad_read = 0, bad_consistent = 0, bad_err = 0;

	printf("== the cache is invisible: %s (%u random operations)\n", what, NOPS);
	ops_build(max_run, w);

	/* Pass one: through the cache, checking every read as it goes. */
	memset(ref, 0, sizeof(ref));
	media_reset();
	fs = fs_new(true);
	for (i = 0; i < NOPS; i++) {
		const struct op *o = &ops[i];
		u8 out[SFTL_LBA_SIZE];

		if (sftl_write_cached(fs, o->lba, o->count, run_buf(o->lba, o->count, o->tag)))
			bad_err++;
		for (j = 0; j < o->count; j++)
			ref[o->lba + j] = stamp(o->lba + j, o->tag);
		if (o->flush && sftl_cache_flush(fs))
			bad_err++;
		if (!cache_consistent(fs))
			bad_consistent++;

		/* Read-your-writes: the cache first, the media behind it. */
		for (j = 0; j < 8; j++) {
			u32 lba = rnd() % 600;
			u8 got = sftl_cache_lookup(fs, lba, out) ? out[0] : media[lba];

			if (got != ref[lba])
				bad_read++;
		}
	}
	CHECK(!bad_err, "no operation failed");
	CHECK(!bad_consistent, "the cache stayed consistent (%u bad)", bad_consistent);
	CHECK(!bad_read, "every read matched the reference (%u bad)", bad_read);

	CHECK(!sftl_cache_flush(fs), "final flush");
	CHECK(fs->wr->wc->used == 0, "the cache drained (%u left)", fs->wr->wc->used);
	memcpy(with_cache, media, sizeof(media));
	cached_progs = programs;
	cached_reads = sibling_reads;
	fs_free(fs);

	CHECK(!memcmp(with_cache, ref, sizeof(ref)),
	      "the media matches the reference after the flush");

	/* Pass two: the same stream straight through sftl_write(). */
	media_reset();
	fs = fs_new(false);
	for (i = 0; i < NOPS; i++) {
		const struct op *o = &ops[i];

		if (sftl_write_cached(fs, o->lba, o->count, run_buf(o->lba, o->count, o->tag)))
			bad_err++;
	}
	plain_progs = programs;
	plain_reads = sibling_reads;
	fs_free(fs);

	CHECK(!bad_err, "no uncached operation failed");
	CHECK(!memcmp(with_cache, media, sizeof(media)),
	      "cached and uncached leave byte-identical media");

	printf("  cached:   %lu programs, %lu sibling reads\n", cached_progs, cached_reads);
	printf("  uncached: %lu programs, %lu sibling reads\n", plain_progs, plain_reads);
	CHECK(cached_progs < plain_progs && cached_reads < plain_reads,
	      "the cache cost less on both counts");
}

/* Writes that span pages, straddle entries and overlap each other. */
static void test_spans_and_overlaps(void)
{
	struct sftl *fs = fs_new(true);
	u32 base = 900 * SFTL_LBAS_PER_PAGE;
	u8 out[SFTL_LBA_SIZE];
	unsigned int i, bad = 0;

	printf("== spans and overlaps\n");
	if (too_small("spans and overlaps", NEEDS_ENTRIES)) {
		fs_free(fs);
		return;
	}
	media_reset();

	/* One write across four pages, starting mid-page. */
	CHECK(!sftl_write_cached(fs, base + 2, 13, run_buf(base + 2, 13, 1)),
	      "a 13-LBA write starting mid-page");
	CHECK(fs->wr->wc->used == 4, "it took four entries (%u)", fs->wr->wc->used);
	for (i = 0; i < 13; i++)
		if (!sftl_cache_lookup(fs, base + 2 + i, out) ||
		    out[0] != stamp(base + 2 + i, 1))
			bad++;
	CHECK(!bad, "every LBA of the span is cached at its own offset");

	/* Overlap it, half in the cache and half past it. */
	CHECK(!sftl_write_cached(fs, base + 8, 8, run_buf(base + 8, 8, 2)),
	      "an overlapping write");
	for (i = 0; i < 8; i++)
		if (!sftl_cache_lookup(fs, base + 8 + i, out) ||
		    out[0] != stamp(base + 8 + i, 2))
			bad++;
	CHECK(!bad, "the overlap won");
	for (i = 2; i < 8; i++)
		if (!sftl_cache_lookup(fs, base + i, out) || out[0] != stamp(base + i, 1))
			bad++;
	CHECK(!bad, "what it did not cover is untouched");
	CHECK(cache_consistent(fs), "the cache is consistent");

	/* Rewriting the same slot many times still programs once. */
	counters_reset();
	for (i = 0; i < 50; i++)
		sftl_write_cached(fs, base + 40, 1, run_buf(base + 40, 1, (u8)i));
	CHECK(programs == 0, "50 rewrites of one LBA program nothing (%lu)", programs);
	CHECK(!sftl_cache_flush(fs), "flush");
	CHECK(media[base + 40] == stamp(base + 40, 49), "the last rewrite is the one kept");

	fs_free(fs);
}

/*
 * A full cache whose eviction fails: the staging write must report it and
 * leave the cache in a state a later flush can still drain, losing nothing
 * that was already accepted.
 */
static void test_eviction_failure(void)
{
	struct sftl *fs = fs_new(true);
	u32 p0 = 100 * SFTL_LBAS_PER_PAGE;
	u8 out[SFTL_LBA_SIZE];
	unsigned int i, bad = 0;

	printf("== an eviction that fails\n");
	if (wont_fit("a failed eviction", p0)) {
		fs_free(fs);
		return;
	}
	media_reset();

	for (i = 0; i < SFTL_WCACHE_PAGES; i++)
		if (sftl_write_cached(fs, p0 + i * SFTL_LBAS_PER_PAGE, 1,
				      run_buf(p0 + i * SFTL_LBAS_PER_PAGE, 1, 5)))
			bad++;
	CHECK(!bad, "the cache is full");

	/* The next new page must evict, and the eviction cannot write. */
	write_errno = -EIO;
	counters_reset();
	CHECK(sftl_write_cached(fs, p0 + SFTL_WCACHE_PAGES * SFTL_LBAS_PER_PAGE, 1,
				run_buf(0, 1, 6)) == -EIO,
	      "the staging write reports the failed eviction");
	CHECK(cache_consistent(fs), "the cache is still consistent");
	CHECK(fs->wr->wc->used == SFTL_WCACHE_PAGES, "nothing was dropped (%u)",
	      fs->wr->wc->used);
	for (i = 0; i < SFTL_WCACHE_PAGES; i++)
		if (!sftl_cache_lookup(fs, p0 + i * SFTL_LBAS_PER_PAGE, out) ||
		    out[0] != stamp(p0 + i * SFTL_LBAS_PER_PAGE, 5))
			bad++;
	CHECK(!bad, "every accepted write is still there");

	/* A write into a page already cached needs no eviction, so it works. */
	CHECK(!sftl_write_cached(fs, p0 + 1, 1, run_buf(p0 + 1, 1, 7)),
	      "a write into a cached page still goes in");

	/* Once the media takes writes again, the lot drains. */
	write_errno = 0;
	CHECK(!sftl_cache_flush(fs), "flush once the media recovers");
	CHECK(fs->wr->wc->used == 0, "the cache drained (%u)", fs->wr->wc->used);
	for (i = 0; i < SFTL_WCACHE_PAGES; i++)
		if (media[p0 + i * SFTL_LBAS_PER_PAGE] !=
		    stamp(p0 + i * SFTL_LBAS_PER_PAGE, 5))
			bad++;
	CHECK(!bad, "every accepted write reached the media");
	CHECK(media[p0 + 1] == stamp(p0 + 1, 7), "including the one taken after the failure");

	fs_free(fs);
}

int main(void)
{
	test_staging_and_full_page();
	test_cost_against_no_cache();
	test_eviction();
	test_eviction_prefers_a_full_page();
	test_flush_is_ordered();
	test_refusals();
	test_spans_and_overlaps();
	test_eviction_failure();
	test_cache_is_invisible("scattered, mixed runs", MAX_RUN, SCATTERED);
	test_cache_is_invisible("scattered, one LBA at a time", 1, SCATTERED);
	test_cache_is_invisible("sequential, one LBA at a time", 1, SEQUENTIAL);

	printf("\n%d checks passed, %d failed\n", checks_passed, checks_failed);
	return checks_failed ? 1 : 0;
}
