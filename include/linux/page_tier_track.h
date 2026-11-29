/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_PAGE_TIER_TRACK_H
#define __LINUX_PAGE_TIER_TRACK_H

#include <linux/jump_label.h>

struct page;
struct folio;

#ifdef CONFIG_PAGE_TIER_TRACK
extern struct static_key_false page_tier_track_inited;
extern struct page_ext_operations page_tier_track_ops;

extern void __page_tier_track_migrate(struct folio *src, struct folio *dst);
extern void __page_tier_track_swapout(struct folio *folio);
extern void __page_tier_track_split(struct page *page, int old_order,
				    int new_order);
extern void __page_tier_track_free(struct page *page);

/* @src was successfully migrated to @dst (both still locked) */
static inline void page_tier_track_migrate(struct folio *src,
					   struct folio *dst)
{
	if (static_branch_unlikely(&page_tier_track_inited))
		__page_tier_track_migrate(src, dst);
}

/* Reclaim is writing @folio out to zswap or a swap device */
static inline void page_tier_track_swapout(struct folio *folio)
{
	if (static_branch_unlikely(&page_tier_track_inited))
		__page_tier_track_swapout(folio);
}

/* The folio headed by @page is being split from @old_order to @new_order */
static inline void page_tier_track_split(struct page *page, int old_order,
					 int new_order)
{
	if (static_branch_unlikely(&page_tier_track_inited))
		__page_tier_track_split(page, old_order, new_order);
}

/* @page (the first page of a block being freed) goes back to the buddy */
static inline void page_tier_track_free(struct page *page)
{
	if (static_branch_unlikely(&page_tier_track_inited))
		__page_tier_track_free(page);
}
#else
static inline void page_tier_track_migrate(struct folio *src,
					   struct folio *dst)
{
}
static inline void page_tier_track_swapout(struct folio *folio)
{
}
static inline void page_tier_track_split(struct page *page, int old_order,
					 int new_order)
{
}
static inline void page_tier_track_free(struct page *page)
{
}
#endif /* CONFIG_PAGE_TIER_TRACK */

#endif /* __LINUX_PAGE_TIER_TRACK_H */
