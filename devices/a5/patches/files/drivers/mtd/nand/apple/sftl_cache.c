// SPDX-License-Identifier: GPL-2.0-only
/*
 * A write-back cache in front of sftl_write().
 *
 * sftl_write() builds whole 16 KiB pages: for every slot of the page it is not
 * given it reads the sibling LBA back off the media and rewrites it, then
 * programs the page before returning.  A 4 KiB write therefore costs up to
 * three page reads and one program, which is what makes a small fsync slow.
 *
 * This holds written LBAs in RAM, one entry per page-aligned group of four,
 * until the page is complete or the cache is flushed.  A complete entry writes
 * back with no sibling read at all; the rest take the old path.  Nothing here
 * touches the frontier, the BTOC or the context: a write-back is an ordinary
 * sftl_write(), so the on-media rules are the ones already proven.
 *
 * Durability is the block layer's usual contract: the disk declares a write
 * cache and REQ_OP_FLUSH drains this.  A checkpoint drains it first.
 */

#include "sftl.h"
#include "sftl_port.h"

/* Not page-aligned, so it can never be a real base. */
#define WC_FREE		SFTL_UNMAPPED

#define WC_FULL		((1u << SFTL_LBAS_PER_PAGE) - 1)

static u8 *wc_page(struct sftl_wcache *c, const struct sftl_wcache_ent *e)
{
	return c->data + (size_t)(e - c->ent) * SFTL_PAGE_SIZE;
}

static struct sftl_wcache_ent *wc_find(struct sftl_wcache *c, u32 base)
{
	unsigned int i;

	for (i = 0; i < SFTL_WCACHE_PAGES; i++)
		if (c->ent[i].base == base)
			return &c->ent[i];
	return NULL;
}

/* Program one entry's valid runs and free it.  On failure it stays dirty. */
static int wc_writeback(struct sftl *fs, struct sftl_wcache_ent *e)
{
	struct sftl_wcache *c = fs->wr->wc;
	const u8 *p = wc_page(c, e);
	u32 s = 0;

	while (s < SFTL_LBAS_PER_PAGE) {
		u32 n = 0;

		while (s + n < SFTL_LBAS_PER_PAGE && (e->valid & (1u << (s + n))))
			n++;
		if (n) {
			int ret = sftl_write(fs, e->base + s, n,
					     p + (size_t)s * SFTL_LBA_SIZE);

			if (ret)
				return ret;
			s += n;
		} else {
			s++;
		}
	}
	e->base = WC_FREE;
	e->valid = 0;
	c->used--;
	return 0;
}

/*
 * A free entry, or the one to reuse.  A complete page is evicted first: it
 * costs nothing extra to write, where a partial one still wants its siblings
 * and is the entry most likely to be completed by the next request.
 */
static struct sftl_wcache_ent *wc_take(struct sftl *fs, int *err)
{
	struct sftl_wcache *c = fs->wr->wc;
	struct sftl_wcache_ent *full = NULL, *any = NULL;
	unsigned int i;

	for (i = 0; i < SFTL_WCACHE_PAGES; i++) {
		struct sftl_wcache_ent *e = &c->ent[i];

		if (e->base == WC_FREE)
			return e;
		if (!any || e->seq < any->seq)
			any = e;
		if (e->valid == WC_FULL && (!full || e->seq < full->seq))
			full = e;
	}
	any = full ? full : any;
	*err = wc_writeback(fs, any);
	return *err ? NULL : any;
}

int sftl_cache_init(struct sftl *fs)
{
	struct sftl_wcache *c;
	unsigned int i;

	c = sftl_alloc(sizeof(*c));
	if (!c)
		return -ENOMEM;
	c->data = sftl_alloc((size_t)SFTL_WCACHE_PAGES * SFTL_PAGE_SIZE);
	if (!c->data) {
		sftl_free(c);
		return -ENOMEM;
	}
	for (i = 0; i < SFTL_WCACHE_PAGES; i++)
		c->ent[i].base = WC_FREE;
	fs->wr->wc = c;
	return 0;
}

void sftl_cache_exit(struct sftl *fs)
{
	struct sftl_wcache *c = fs->wr ? fs->wr->wc : NULL;

	if (!c)
		return;
	if (c->used)
		sftl_warn("write cache dropped with %u dirty pages", c->used);
	sftl_free(c->data);
	sftl_free(c);
	fs->wr->wc = NULL;
}

int sftl_write_cached(struct sftl *fs, u32 lba, u32 count, const u8 *src)
{
	struct sftl_wcache *c;

	if (!fs->wr)
		return -EROFS;
	if (fs->wr->wedged)
		return -EIO;
	c = fs->wr->wc;
	if (!c)
		return sftl_write(fs, lba, count, src);
	if (lba + count > fs->reported_lbas || lba + count < lba)
		return -EINVAL;

	while (count) {
		u32 base = lba & ~(SFTL_LBAS_PER_PAGE - 1);
		u32 s = lba - base;
		u32 n = SFTL_LBAS_PER_PAGE - s;
		struct sftl_wcache_ent *e;

		if (n > count)
			n = count;
		e = wc_find(c, base);
		if (!e) {
			int err = 0;

			e = wc_take(fs, &err);
			if (!e)
				return err;
			e->base = base;
			e->valid = 0;
			c->used++;
		}
		memcpy(wc_page(c, e) + (size_t)s * SFTL_LBA_SIZE, src,
		       (size_t)n * SFTL_LBA_SIZE);
		e->valid |= (u8)(((1u << n) - 1) << s);
		e->seq = ++c->seq;
		src += (size_t)n * SFTL_LBA_SIZE;
		lba += n;
		count -= n;
	}
	return 0;
}

bool sftl_cache_lookup(struct sftl *fs, u32 lba, u8 *out)
{
	struct sftl_wcache_ent *e;
	struct sftl_wcache *c;
	u32 slot = lba % SFTL_LBAS_PER_PAGE;

	if (!fs->wr || !fs->wr->wc)
		return false;
	c = fs->wr->wc;
	e = wc_find(c, lba - slot);
	if (!e || !(e->valid & (1u << slot)))
		return false;
	memcpy(out, wc_page(c, e) + (size_t)slot * SFTL_LBA_SIZE, SFTL_LBA_SIZE);
	return true;
}

/*
 * Write everything back, lowest LBA first: the FTL's map is a tree of runs, so
 * ascending order keeps it from fragmenting more than the writes themselves do.
 */
int sftl_cache_flush(struct sftl *fs)
{
	struct sftl_wcache *c;

	if (!fs->wr || !fs->wr->wc)
		return 0;
	c = fs->wr->wc;
	if (!c->used)
		return 0;
	if (fs->wr->wedged)
		return -EIO;

	while (c->used) {
		struct sftl_wcache_ent *low = NULL;
		unsigned int i;
		int ret;

		for (i = 0; i < SFTL_WCACHE_PAGES; i++)
			if (c->ent[i].base != WC_FREE &&
			    (!low || c->ent[i].base < low->base))
				low = &c->ent[i];
		if (!low) {		/* used disagrees with the entries */
			sftl_warn("write cache: %u dirty but none found", c->used);
			c->used = 0;
			return -EIO;
		}
		ret = wc_writeback(fs, low);
		if (ret)
			return ret;
	}
	return 0;
}
