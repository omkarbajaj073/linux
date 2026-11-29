// SPDX-License-Identifier: GPL-2.0
/*
 * Per-page memory tier movement history, enabled with page_tier_track=on.
 *
 * For every folio that moves between the top memory tier and a lower tier,
 * remember (in the page_ext of its first page) when it was last promoted and
 * when it was last demoted.  The record follows the folio across migration
 * and splitting, and is cleared when the folio is freed.  When the folio is
 * then demoted, promoted or swapped out, the time since its previous tier
 * move is accounted.  This exposes pages bouncing between tiers (promotion
 * followed by demotion and vice versa) and pages that paid for a demotion
 * only to be swapped out afterwards.
 *
 * Counters, in pages, in /proc/vmstat:
 *   tier_demote_promoted - demoted; its last tier move was a promotion
 *   tier_promote_demoted - promoted; its last tier move was a demotion
 *   tier_swpout_demoted  - swapped out; its last tier move was a demotion
 *   tier_swpout_promoted - swapped out; its last tier move was a promotion
 * and the distribution of the time since that previous move, in log2
 * buckets of milliseconds, in <debugfs>/page_tier_track/age_hist.
 *
 * A "promotion" is any successful migration from a node outside the top
 * tier into the top tier, and a "demotion" any successful migration out of
 * the top tier: reclaim demotion and NUMA balancing promotion, but also e.g.
 * move_pages().  hugetlb folios are not tracked.  History does not survive
 * swap: a page that is swapped back in starts with an empty record.
 */
#include <linux/mm.h>
#include <linux/page_ext.h>
#include <linux/memory-tiers.h>
#include <linux/jiffies.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/vmstat.h>
#include <linux/page_tier_track.h>

struct page_tier_rec {
	u32 promote_ms;	/* jiffies_to_msecs() at the last promotion, 0: never */
	u32 demote_ms;	/* jiffies_to_msecs() at the last demotion, 0: never */
};

/* Keep in sync with the TIER_* entries of enum vm_event_item */
enum page_tier_track_event {
	PTT_DEMOTE_PROMOTED,
	PTT_PROMOTE_DEMOTED,
	PTT_SWPOUT_DEMOTED,
	PTT_SWPOUT_PROMOTED,
	PTT_NR_EVENTS,
};

/* bucket 0: age 0 ms; bucket b > 0: [2^(b-1), 2^b) ms; the last is open */
#define PTT_AGE_BUCKETS	32

struct page_tier_track_hist {
	unsigned long nr_pages[PTT_NR_EVENTS][PTT_AGE_BUCKETS];
};
static DEFINE_PER_CPU(struct page_tier_track_hist, ptt_hist);

static bool page_tier_track_enabled __initdata;
DEFINE_STATIC_KEY_FALSE(page_tier_track_inited);

static int __init early_page_tier_track_param(char *buf)
{
	return kstrtobool(buf, &page_tier_track_enabled);
}
early_param("page_tier_track", early_page_tier_track_param);

static __init bool need_page_tier_track(void)
{
	return page_tier_track_enabled;
}

static __init void init_page_tier_track(void)
{
	BUILD_BUG_ON(TIER_PROMOTE_DEMOTED - TIER_DEMOTE_PROMOTED !=
		     PTT_PROMOTE_DEMOTED);
	BUILD_BUG_ON(TIER_SWPOUT_DEMOTED - TIER_DEMOTE_PROMOTED !=
		     PTT_SWPOUT_DEMOTED);
	BUILD_BUG_ON(TIER_SWPOUT_PROMOTED - TIER_DEMOTE_PROMOTED !=
		     PTT_SWPOUT_PROMOTED);

	if (!page_tier_track_enabled)
		return;
	static_branch_enable(&page_tier_track_inited);
}

struct page_ext_operations page_tier_track_ops = {
	.size = sizeof(struct page_tier_rec),
	.need = need_page_tier_track,
	.init = init_page_tier_track,
};

static inline struct page_tier_rec *get_rec(struct page_ext *page_ext)
{
	return page_ext_data(page_ext, &page_tier_track_ops);
}

static inline bool rec_empty(const struct page_tier_rec *rec)
{
	return !rec->promote_ms && !rec->demote_ms;
}

static inline u32 ptt_now(void)
{
	u32 now = jiffies_to_msecs(jiffies);

	return now ? now : 1;	/* 0 means "never" */
}

static void ptt_account(enum page_tier_track_event event, u32 age_ms, long nr)
{
	int b = min_t(int, fls(age_ms), PTT_AGE_BUCKETS - 1);

	this_cpu_add(ptt_hist.nr_pages[event][b], nr);
	count_vm_events(TIER_DEMOTE_PROMOTED + event, nr);
}

static bool ptt_read(struct page *page, struct page_tier_rec *rec)
{
	struct page_ext *page_ext = page_ext_get(page);

	if (!page_ext)
		return false;
	*rec = *get_rec(page_ext);
	page_ext_put(page_ext);
	return true;
}

void __page_tier_track_migrate(struct folio *src, struct folio *dst)
{
	struct page_tier_rec rec;
	struct page_ext *page_ext;
	bool src_top, dst_top;

	if (!ptt_read(&src->page, &rec))
		return;

	src_top = node_is_toptier(folio_nid(src));
	dst_top = node_is_toptier(folio_nid(dst));
	if (src_top && !dst_top) {
		u32 now = ptt_now();

		if (rec.promote_ms)
			ptt_account(PTT_DEMOTE_PROMOTED, now - rec.promote_ms,
				    folio_nr_pages(src));
		rec.demote_ms = now;
	} else if (!src_top && dst_top) {
		u32 now = ptt_now();

		if (rec.demote_ms)
			ptt_account(PTT_PROMOTE_DEMOTED, now - rec.demote_ms,
				    folio_nr_pages(src));
		rec.promote_ms = now;
	}

	if (rec_empty(&rec))
		return;

	/* Carry the history over to the new folio, also within a tier */
	page_ext = page_ext_get(&dst->page);
	if (!page_ext)
		return;
	*get_rec(page_ext) = rec;
	page_ext_put(page_ext);
}

void __page_tier_track_swapout(struct folio *folio)
{
	struct page_tier_rec rec;
	u32 now, age_demote, age_promote;

	if (!ptt_read(&folio->page, &rec) || rec_empty(&rec))
		return;

	now = ptt_now();
	age_demote = now - rec.demote_ms;
	age_promote = now - rec.promote_ms;
	/* Attribute to the most recent tier move */
	if (rec.demote_ms && (!rec.promote_ms || age_demote <= age_promote))
		ptt_account(PTT_SWPOUT_DEMOTED, age_demote,
			    folio_nr_pages(folio));
	else
		ptt_account(PTT_SWPOUT_PROMOTED, age_promote,
			    folio_nr_pages(folio));
}

void __page_tier_track_split(struct page *page, int old_order, int new_order)
{
	unsigned long pfn = page_to_pfn(page);
	unsigned long nr = 1UL << old_order;
	unsigned long step = 1UL << new_order;
	struct page_tier_rec rec;
	unsigned long i;

	if (!ptt_read(page, &rec) || rec_empty(&rec))
		return;

	/* Every new folio inherits the history of the folio it came from */
	rcu_read_lock();
	for (i = step; i < nr; i += step) {
		struct page_ext *page_ext = page_ext_lookup(pfn + i);

		if (page_ext)
			*get_rec(page_ext) = rec;
	}
	rcu_read_unlock();
}

/*
 * Only the first page of a freed block can hold a record: records are only
 * ever written to the first page of folios, and those are cleared whenever
 * such a folio is freed, before buddy merging can make it a tail page.
 */
void __page_tier_track_free(struct page *page)
{
	struct page_ext *page_ext = page_ext_get(page);
	struct page_tier_rec *rec;

	if (!page_ext)
		return;
	rec = get_rec(page_ext);
	if (!rec_empty(rec))
		*rec = (struct page_tier_rec){};
	page_ext_put(page_ext);
}

/*
 * One line per age bucket: "<min_ms> <max_ms>" followed by the number of
 * pages for each event, in the order of the header line.
 */
static int age_hist_show(struct seq_file *m, void *v)
{
	int b, e, cpu;

	seq_puts(m, "# min_ms max_ms demote_promoted promote_demoted swpout_demoted swpout_promoted\n");
	for (b = 0; b < PTT_AGE_BUCKETS; b++) {
		unsigned long sum[PTT_NR_EVENTS] = {};
		u64 lo = b ? 1ULL << (b - 1) : 0;

		for_each_possible_cpu(cpu) {
			struct page_tier_track_hist *h = per_cpu_ptr(&ptt_hist, cpu);

			for (e = 0; e < PTT_NR_EVENTS; e++)
				sum[e] += READ_ONCE(h->nr_pages[e][b]);
		}
		if (b == PTT_AGE_BUCKETS - 1)
			seq_printf(m, "%llu inf", lo);
		else
			seq_printf(m, "%llu %llu", lo, b ? (1ULL << b) - 1 : 0);
		for (e = 0; e < PTT_NR_EVENTS; e++)
			seq_printf(m, " %lu", sum[e]);
		seq_putc(m, '\n');
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(age_hist);

static int __init page_tier_track_debugfs_init(void)
{
	struct dentry *dir;

	if (!static_branch_unlikely(&page_tier_track_inited))
		return 0;

	dir = debugfs_create_dir("page_tier_track", NULL);
	debugfs_create_file("age_hist", 0444, dir, NULL, &age_hist_fops);
	return 0;
}
late_initcall(page_tier_track_debugfs_init);
