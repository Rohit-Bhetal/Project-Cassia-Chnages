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

static bool media_is(u32 lba, u8 fill)
{
	return media[lba] == fill;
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

int main(void)
{
	test_staging_and_full_page();
	test_cost_against_no_cache();
	test_eviction();
	test_eviction_prefers_a_full_page();
	test_flush_is_ordered();
	test_refusals();

	printf("\n%d checks passed, %d failed\n", checks_passed, checks_failed);
	return checks_failed ? 1 : 0;
}
