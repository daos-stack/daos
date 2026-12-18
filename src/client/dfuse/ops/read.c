/**
 * (C) Copyright 2016-2024 Intel Corporation.
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include "dfuse_common.h"
#include "dfuse.h"

static void
dfuse_cb_read_complete(struct dfuse_event *ev)
{
	struct dfuse_obj_hdl *oh = ev->de_oh;

	if (ev->de_ev.ev_error != 0) {
		DFUSE_REPLY_ERR_RAW(oh, ev->de_req, ev->de_ev.ev_error);
		D_GOTO(release, 0);
	}

	if (oh->doh_linear_read) {
		if (oh->doh_linear_read_pos != ev->de_req_position) {
			oh->doh_linear_read = false;
		} else {
			oh->doh_linear_read_pos = ev->de_req_position + ev->de_len;
			if (ev->de_len < ev->de_req_len) {
				oh->doh_linear_read_eof = true;
			}
		}
	}

	if (ev->de_len == 0) {
		DFUSE_TRA_DEBUG(oh, "%#zx-%#zx requested (EOF)", ev->de_req_position,
				ev->de_req_position + ev->de_req_len - 1);

		DFUSE_REPLY_BUFQ(oh, ev->de_req, ev->de_iov.iov_buf, ev->de_len);
		D_GOTO(release, 0);
	}

	if (ev->de_len == ev->de_req_len)
		DFUSE_TRA_DEBUG(oh, "%#zx-%#zx read", ev->de_req_position,
				ev->de_req_position + ev->de_req_len - 1);
	else
		DFUSE_TRA_DEBUG(oh, "%#zx-%#zx read %#zx-%#zx not read (truncated)",
				ev->de_req_position, ev->de_req_position + ev->de_len - 1,
				ev->de_req_position + ev->de_len,
				ev->de_req_position + ev->de_req_len - 1);

	DFUSE_REPLY_BUFQ(oh, ev->de_req, ev->de_iov.iov_buf, ev->de_len);
release:
	daos_event_fini(&ev->de_ev);
	d_slab_restock(ev->de_eqt->de_read_slab);
	d_slab_release(ev->de_eqt->de_read_slab, ev);
}

#define K128 (1024 * 128)

struct read_req {
	d_list_t              list;
	fuse_req_t            req;
	size_t                len;
	off_t                 position;
	struct dfuse_obj_hdl *oh;
};

static void
readahead_actual_reply(struct active_inode *active, struct read_req *rr)
{
	size_t reply_len;
	size_t readahead_len = active->readahead->dra_ev->de_readahead_len;

	/* Reads can be requested at/after EOF (e.g. speculative or readahead probes).
	 * In this case do not dereference beyond the pre-read buffer.
	 */
	if (rr->position >= readahead_len) {
		DFUSE_TRA_DEBUG(rr->oh, "%#zx-%#zx requested (EOF)", rr->position,
				rr->position + rr->len - 1);
		DFUSE_REPLY_BUFQ(rr->oh, rr->req, NULL, 0);
		return;
	}

	/* At this point there is a buffer of known length that contains the data, and a read
	 * request.
	 * If the attempted read is bigger than the data then it will be truncated.
	 * It the attempted read is smaller than the buffer it will be met in full.
	 */

	if (rr->len < readahead_len - rr->position) {
		reply_len = rr->len;
		DFUSE_TRA_DEBUG(rr->oh, "%#zx-%#zx read", rr->position,
				rr->position + reply_len - 1);
	} else {
		/* The read will be truncated */
		reply_len = readahead_len - rr->position;
		DFUSE_TRA_DEBUG(rr->oh, "%#zx-%#zx read %#zx-%#zx not read (truncated)",
				rr->position, rr->position + reply_len - 1,
				rr->position + reply_len, rr->position + rr->len - 1);
	}

	DFUSE_IE_STAT_ADD(rr->oh->doh_ie, DS_PRE_READ);
	DFUSE_REPLY_BUFQ(rr->oh, rr->req, active->readahead->dra_ev->de_iov.iov_buf + rr->position,
			 reply_len);
}

static bool
dfuse_readahead_reply(fuse_req_t req, size_t len, off_t position, struct dfuse_obj_hdl *oh)
{
	struct active_inode *active = oh->doh_ie->ie_active;

	/* The pre-read buffer may predate a write or truncate through any handle. */
	if (atomic_load_relaxed(&active->read_cache_invalidated)) {
		DFUSE_TRA_DEBUG(oh, "Pre read invalidated");
		return false;
	}

	D_SPIN_LOCK(&active->lock);
	if (!active->readahead->complete) {
		struct read_req *rr;

		D_ALLOC_PTR(rr);
		if (!rr) {
			D_SPIN_UNLOCK(&active->lock);
			return false;
		}
		rr->req      = req;
		rr->len      = len;
		rr->position = position;
		rr->oh       = oh;
		d_list_add_tail(&rr->list, &active->readahead->req_list);
		D_SPIN_UNLOCK(&active->lock);
		return true;
	}
	D_SPIN_UNLOCK(&active->lock);

	if (active->readahead->dra_rc) {
		DFUSE_REPLY_ERR_RAW(oh, req, active->readahead->dra_rc);
		return true;
	}

	if (!oh->doh_linear_read || active->readahead->dra_ev == NULL) {
		DFUSE_TRA_DEBUG(oh, "Pre read disabled");
		return false;
	}

	if (((position % K128) == 0) && ((len % K128) == 0)) {
		DFUSE_TRA_DEBUG(oh, "allowing out-of-order pre read");
		/* Do not closely track the read position in this case, just the maximum,
		 * later checks will determine if the file is read to the end.
		 */
		oh->doh_linear_read_pos = max(oh->doh_linear_read_pos, position + len);
	} else if (oh->doh_linear_read_pos != position) {
		DFUSE_TRA_DEBUG(oh, "disabling pre read");
		return false;
	} else {
		oh->doh_linear_read_pos = position + len;
	}

	size_t readahead_len = active->readahead->dra_ev->de_readahead_len;

	/* eof pairs with the position just advanced; must agree with readahead_actual_reply's
	 * truncation split.  The first arm guards the unsigned subtraction.
	 */
	if (position >= (off_t)readahead_len || len >= readahead_len - position)
		oh->doh_linear_read_eof = true;

	struct read_req rr;

	rr.req      = req;
	rr.len      = len;
	rr.position = position;
	rr.oh       = oh;

	readahead_actual_reply(active, &rr);
	return true;
}

static struct dfuse_eq *
pick_eqt(struct dfuse_info *dfuse_info)
{
	uint64_t eqt_idx;

	eqt_idx = atomic_fetch_add_relaxed(&dfuse_info->di_eqt_idx, 1);
	return &dfuse_info->di_eqt[eqt_idx % dfuse_info->di_eq_count];
}

/* Chunk read and coalescing
 *
 * This code attempts to predict application and kernel I/O patterns and preemptively read file
 * data ahead of when it's requested.
 *
 * For some kernels read I/O size is limited to 128k when using the page cache or 1Mb when using
 * direct I/O.  To get around the performance impact of them detect when well aligned 128k reads
 * are received and read an entire buffers worth, then for future requests the data should already
 * be in cache.
 *
 * This code is entered when caching is enabled and reads are correctly size/aligned and not in the
 * last CHUNK_SIZE of a file.  When open then the inode contains a list of read_chunk_data entries,
 * one for each bucket.  Buckets where all slots have been requested are removed from the list, as
 * are buckets overlapping a write or truncate, so later reads fetch fresh data.
 *
 * A bucket is reference counted: one reference while on the list, one for the in-flight fetch and
 * one per request using it.  References are dropped after replying without touching the inode, as
 * once a reply is sent the file may be closed and the active inode freed.
 *
 * TODO: Currently there is no code to remove partially read buckets from the list so reading
 * one slot every chunk would leave the entire file contents in memory until close and mean long
 * list traversal times.
 */

#define CHUNK_SIZE      (1024 * 1024)
#define SLOTS_PER_CHUNK (CHUNK_SIZE / K128)

struct read_chunk_data {
	struct dfuse_event   *ev;
	struct active_inode  *ia;
	fuse_req_t            reqs[SLOTS_PER_CHUNK];
	struct dfuse_obj_hdl *ohs[SLOTS_PER_CHUNK];
	d_list_t              list;
	uint64_t              bucket;
	struct dfuse_eq      *eqt;
	uint32_t              stream;
	struct dfuse_inode_entry *ie;
	struct dfuse_info    *di;
	int                   rc;
	int                   entered;
	ATOMIC int            ref;
	bool                  complete;
	/** Fetched ahead of the reader rather than for a request: holds a reference on the open
	 * inode until the fetch completes and counts against the global budget until freed.
	 */
	bool                  prefetch;
	bool                  used;
};

/* Prefetched buckets alive across all files, each holds a CHUNK_SIZE buffer */
#define RA_TOTAL_DEFAULT 256
static ATOMIC uint32_t ra_live;

static void
chunk_put(struct read_chunk_data *cd)
{
	if (atomic_fetch_sub(&cd->ref, 1) != 1)
		return;

	if (cd->ev)
		d_slab_release(cd->eqt->de_read_slab, cd->ev);
	if (cd->prefetch)
		atomic_fetch_sub_relaxed(&ra_live, 1);
	D_FREE(cd);
}

/* Remove a bucket from the active list, must be called with the active inode lock held. */
static void
chunk_unlink(struct read_chunk_data *cd)
{
	if (d_list_empty(&cd->list))
		return;
	d_list_del_init(&cd->list);
	chunk_put(cd);
}

/* Mark a chunk complete and answer every request parked on it with cd->rc / cd->ev. */
static void
chunk_complete(struct read_chunk_data *cd)
{
	fuse_req_t            reqs[SLOTS_PER_CHUNK];
	struct dfuse_obj_hdl *ohs[SLOTS_PER_CHUNK];
	int                   i;

	/* A request is still parked here or being failed by its submitter, so the inode is live */
	D_SPIN_LOCK(&cd->ia->lock);
	cd->complete = true;
	memcpy(reqs, cd->reqs, sizeof(reqs));
	memcpy(ohs, cd->ohs, sizeof(ohs));
	memset(cd->reqs, 0, sizeof(cd->reqs));
	D_SPIN_UNLOCK(&cd->ia->lock);

	for (i = 0; i < SLOTS_PER_CHUNK; i++) {
		size_t position = (cd->bucket * CHUNK_SIZE) + (i * K128);

		if (!reqs[i])
			continue;

		if (cd->rc != 0) {
			DFUSE_REPLY_ERR_RAW(ohs[i], reqs[i], cd->rc);
		} else {
			DFUSE_TRA_DEBUG(ohs[i], "%#zx-%#zx read", position, position + K128 - 1);
			DFUSE_REPLY_BUFQ(ohs[i], reqs[i], cd->ev->de_iov.iov_buf + (i * K128),
					 K128);
		}
		chunk_put(cd);
	}

	/* The fetch reference */
	chunk_put(cd);
}

/* Called before a write or truncate changes [position, position + len).  Cached data for any
 * bucket overlapping that range is dropped so later reads fetch it again from DAOS.
 * Cached EOF replies are also disabled for the remaining open handles.
 */
void
read_chunk_invalidate(struct dfuse_inode_entry *ie, off_t position, size_t len)
{
	struct active_inode    *active = ie->ie_active;
	struct read_chunk_data *cd, *cdn;
	uint64_t                first = position / CHUNK_SIZE;
	uint64_t                last  = (position + len - 1) / CHUNK_SIZE;

	if (len == 0)
		return;

	atomic_store_relaxed(&active->read_cache_invalidated, true);

	if (!dfuse_cont_data_caching(ie->ie_dfs))
		return;

	D_SPIN_LOCK(&active->lock);
	d_list_for_each_entry_safe(cd, cdn, &active->chunks, list) {
		if (cd->bucket >= first && cd->bucket <= last)
			chunk_unlink(cd);
	}
	D_SPIN_UNLOCK(&active->lock);
}

/* Called when the last open file handle on a inode is closed.
 *
 * Returns true if the feature was used.
 */
bool
read_chunk_close(struct dfuse_inode_entry *ie)
{
	struct read_chunk_data *cd, *cdn;
	bool                    rcb;

	D_SPIN_LOCK(&ie->ie_active->lock);
	rcb = !d_list_empty(&ie->ie_active->chunks);
	d_list_for_each_entry_safe(cd, cdn, &ie->ie_active->chunks, list)
		chunk_unlink(cd);
	D_SPIN_UNLOCK(&ie->ie_active->lock);
	return rcb;
}

static void
chunk_cb(struct dfuse_event *ev)
{
	struct read_chunk_data   *cd         = ev->de_cd;
	struct dfuse_info        *dfuse_info = cd->di;
	struct dfuse_inode_entry *ie         = cd->ie;
	bool                      prefetch   = cd->prefetch;

	cd->rc = ev->de_ev.ev_error;

	if (cd->rc == 0 && (ev->de_len != CHUNK_SIZE)) {
		cd->rc = EIO;
		DS_WARN(cd->rc, "Unexpected short read bucket %ld (%#zx) expected %i got %zi",
			cd->bucket, cd->bucket * CHUNK_SIZE, CHUNK_SIZE, ev->de_len);
	}

	daos_event_fini(&ev->de_ev);

	/* Nobody is waiting on a failed prefetch, drop it so a later read fetches it again */
	if (prefetch && cd->rc != 0) {
		D_SPIN_LOCK(&cd->ia->lock);
		chunk_unlink(cd);
		D_SPIN_UNLOCK(&cd->ia->lock);
	}

	/* cd may be freed by this */
	chunk_complete(cd);

	/* Release the reference that kept the inode open for a prefetch.  This can free the active
	 * inode, so it must be the last access.
	 */
	if (prefetch)
		active_ie_decref(dfuse_info, ie);
}

/* Submit a read to dfs.
 *
 * Returns true on success.  On failure the caller falls back to a plain read for its own request,
 * any other requests parked on the chunk meanwhile are failed.
 */
static bool
chunk_fetch(struct dfuse_info *dfuse_info, fuse_req_t req, struct dfuse_obj_hdl *oh,
	    struct read_chunk_data *cd, int slot)
{
	struct dfuse_inode_entry *ie         = oh->doh_ie;
	struct dfuse_event       *ev;
	struct dfuse_eq          *eqt;
	int                       rc;
	daos_off_t                position = cd->bucket * CHUNK_SIZE;

	eqt = pick_eqt(dfuse_info);

	ev = d_slab_acquire(eqt->de_read_slab);
	if (ev == NULL)
		D_GOTO(err, rc = ENOMEM);

	ev->de_iov.iov_len = CHUNK_SIZE;
	ev->de_req         = req;
	ev->de_cd          = cd;
	ev->de_sgl.sg_nr   = 1;
	ev->de_len         = 0;
	ev->de_complete_cb = chunk_cb;

	cd->ev  = ev;
	cd->eqt = eqt;
	cd->di  = dfuse_info;
	cd->ie  = ie;

	/* Writes acked to the kernel under write-back may still be in flight. */
	DFUSE_IE_WFLUSH(ie);

	/* The reader that triggered a prefetch has the file open now, but may close it before the
	 * fetch completes.
	 */
	if (slot < 0)
		atomic_fetch_add_relaxed(&ie->ie_open_count, 1);

	rc = dfs_read(ie->ie_dfs->dfs_ns, ie->ie_obj, &ev->de_sgl, position, &ev->de_len,
		      &ev->de_ev);
	if (rc != 0) {
		daos_event_fini(&ev->de_ev);
		if (slot < 0)
			atomic_fetch_sub_relaxed(&ie->ie_open_count, 1);
		goto err;
	}

	/* Send a message to the async thread to wake it up and poll for events */
	dfuse_eq_wakeup(eqt);

	/* Now ensure there are more descriptors for the next request */
	d_slab_restock(eqt->de_read_slab);

	return true;

err:
	D_SPIN_LOCK(&ie->ie_active->lock);
	cd->rc = rc;
	if (slot >= 0)
		cd->reqs[slot] = 0;
	chunk_unlink(cd);
	D_SPIN_UNLOCK(&ie->ie_active->lock);

	chunk_complete(cd);
	/* A prefetch has no request, so no request reference to drop */
	if (slot >= 0)
		chunk_put(cd);
	return false;
}

/* Try and do a bulk read.
 *
 * Returns true if it was able to handle the read.
 */
static bool
chunk_read_one(fuse_req_t req, size_t len, off_t position, struct dfuse_obj_hdl *oh)
{
	struct dfuse_inode_entry *ie = oh->doh_ie;
	struct read_chunk_data   *cd;
	off_t                     last;
	uint64_t                  bucket;
	int                       slot;
	bool                      submit = false;
	bool                      done;

	if (len != K128)
		return false;

	if ((position % K128) != 0)
		return false;

	last = D_ALIGNUP(position + len - 1, CHUNK_SIZE);

	if (last > oh->doh_ie->ie_stat.st_size)
		return false;

	bucket = D_ALIGNUP(position + len, CHUNK_SIZE);
	bucket = (bucket / CHUNK_SIZE) - 1;

	slot = (position / K128) % SLOTS_PER_CHUNK;

	DFUSE_TRA_DEBUG(oh, "read bucket %#zx-%#zx last %#zx size %#zx bucket %ld slot %d",
			position, position + len - 1, last, ie->ie_stat.st_size, bucket, slot);

	D_SPIN_LOCK(&ie->ie_active->lock);

	d_list_for_each_entry(cd, &ie->ie_active->chunks, list)
		if (cd->bucket == bucket) {
			/* Another read of this slot is already waiting for the fetch. */
			if (!cd->complete && cd->reqs[slot]) {
				DFUSE_TRA_DEBUG(
				    oh, "slot %d busy on bucket %ld, falling back to uncached read",
				    slot, bucket);
				goto err;
			}
			/* Remove from list to re-add again later. */
			d_list_del_init(&cd->list);
			goto found;
		}

	D_ALLOC_PTR(cd);
	if (cd == NULL)
		goto err;

	cd->ia     = ie->ie_active;
	cd->bucket = bucket;
	D_INIT_LIST_HEAD(&cd->list);
	/* The list and fetch references */
	atomic_init(&cd->ref, 2);
	submit = true;

found:
	atomic_fetch_add_relaxed(&cd->ref, 1);

	if (cd->prefetch && !cd->used) {
		cd->used = true;
		DFUSE_IE_STAT_ADD(ie, DS_PREFETCH_USED);
	}

	/* Put on front of list for efficient searching, once all slots are requested drop it */
	if (++cd->entered < SLOTS_PER_CHUNK)
		d_list_add(&cd->list, &ie->ie_active->chunks);
	else
		chunk_put(cd);

	done = cd->complete;
	if (!done) {
		cd->reqs[slot] = req;
		cd->ohs[slot]  = oh;
	}

	D_SPIN_UNLOCK(&ie->ie_active->lock);

	if (submit) {
		DFUSE_TRA_DEBUG(oh, "submit for bucket %ld[%d]", bucket, slot);
		return chunk_fetch(fuse_req_userdata(req), req, oh, cd, slot);
	}

	if (!done)
		return true;

	if (cd->rc != 0) {
		/* Don't pass fuse an error here, rather return false and the read will be tried
		 * over the network.
		 */
		chunk_put(cd);
		return false;
	}

	DFUSE_TRA_DEBUG(oh, "%#zx-%#zx read", position, position + K128 - 1);
	DFUSE_REPLY_BUFQ(oh, req, cd->ev->de_iov.iov_buf + (slot * K128), K128);
	chunk_put(cd);
	return true;

err:
	D_SPIN_UNLOCK(&ie->ie_active->lock);
	return false;
}

/* Adaptive read-ahead.
 *
 * chunk_read_one() only fetches the bucket a request falls in.  On top of that each open handle
 * tracks the bucket the reader is in and detects sequential streams.  Once a stream is confirmed
 * (two bucket advances) the window starts at one bucket and doubles for every further advance up to
 * a limit, and that many buckets ahead of the reader are fetched asynchronously, as separate dfs
 * reads that can be in flight at the same time.  A read that is not near the reader's bucket resets
 * the detector, so random access never prefetches.  Buckets this stream has left behind are dropped
 * even if only partially read, which bounds the memory used to the window.
 *
 * Kernel readahead issues the 128k reads of a window in parallel and so slightly out of order, so
 * the detector works on whole buckets: the same bucket or the one before it is ignored, the next
 * bucket (or up to the window ahead, as those are prefetched) is an advance, anything else a seek.
 *
 * DFUSE_READAHEAD_BUCKETS sets the maximum window in buckets (default 16), 0 disables prefetch.
 */
#define RA_DEFAULT_MAX 16
#define RA_LIMIT       64
#define RA_CONFIRM     2

static ATOMIC uint32_t ra_stream_ids;
static int             ra_max   = -1;
static int             ra_total = RA_TOTAL_DEFAULT;

static int
ra_max_window(void)
{
	if (ra_max < 0) {
		char *e = getenv("DFUSE_READAHEAD_BUCKETS");
		int   v = e ? atoi(e) : RA_DEFAULT_MAX;

		e = getenv("DFUSE_READAHEAD_TOTAL_BUCKETS");
		if (e && atoi(e) >= 0)
			ra_total = atoi(e);
		ra_max = v < 0 ? 0 : (v > RA_LIMIT ? RA_LIMIT : v);
	}
	return ra_max;
}

static void
ra_update(struct dfuse_info *dfuse_info, struct dfuse_obj_hdl *oh, off_t position)
{
	struct dfuse_inode_entry *ie     = oh->doh_ie;
	struct active_inode      *active = ie->ie_active;
	struct read_chunk_data   *cd, *cdn;
	struct read_chunk_data   *pf[RA_LIMIT];
	uint64_t                  b       = position / CHUNK_SIZE;
	uint64_t                  nb      = ie->ie_stat.st_size / CHUNK_SIZE;
	uint64_t                  k, end;
	uint32_t                  maxw    = ra_max_window();
	int                       npf     = 0;
	int                       i;

	if (maxw == 0)
		return;

	D_SPIN_LOCK(&active->lock);

	if (oh->doh_ra_id == 0)
		oh->doh_ra_id = atomic_fetch_add_relaxed(&ra_stream_ids, 1) + 1;

	if (b == oh->doh_ra_hi || b + 1 == oh->doh_ra_hi) {
		D_SPIN_UNLOCK(&active->lock);
		return;
	}

	if (b < oh->doh_ra_hi || b > oh->doh_ra_hi + oh->doh_ra_win + 1) {
		DFUSE_TRA_DEBUG(oh, "read-ahead reset at bucket %lu", b);
		oh->doh_ra_hi  = b;
		oh->doh_ra_run = 0;
		oh->doh_ra_win = 0;
		oh->doh_ra_pf  = 0;
		D_SPIN_UNLOCK(&active->lock);
		return;
	}

	/* Advance */
	oh->doh_ra_hi = b;
	oh->doh_ra_run++;
	if (oh->doh_ra_run >= RA_CONFIRM)
		oh->doh_ra_win = oh->doh_ra_win ? min(oh->doh_ra_win * 2, maxw) : 1;

	/* Drop this stream's buckets that the reader has left behind */
	d_list_for_each_entry_safe(cd, cdn, &active->chunks, list) {
		if (cd->stream == oh->doh_ra_id && cd->bucket + 2 < b)
			chunk_unlink(cd);
	}

	if (oh->doh_ra_win == 0) {
		D_SPIN_UNLOCK(&active->lock);
		return;
	}

	k   = max(oh->doh_ra_pf, b + 1);
	end = min(b + oh->doh_ra_win, (uint64_t)(nb ? nb - 1 : 0));
	for (; nb && k <= end && npf < RA_LIMIT; k++) {
		bool exists = false;

		d_list_for_each_entry(cd, &active->chunks, list) {
			if (cd->bucket == k) {
				exists = true;
				break;
			}
		}
		if (exists)
			continue;

		/* Global budget, each prefetched bucket holds a CHUNK_SIZE buffer */
		if (atomic_load_relaxed(&ra_live) >= (uint32_t)ra_total)
			break;

		D_ALLOC_PTR(cd);
		if (cd == NULL)
			break;
		atomic_fetch_add_relaxed(&ra_live, 1);
		cd->prefetch = true;
		cd->ia       = active;
		cd->bucket   = k;
		cd->stream   = oh->doh_ra_id;
		D_INIT_LIST_HEAD(&cd->list);
		/* The list and fetch references */
		atomic_init(&cd->ref, 2);
		d_list_add(&cd->list, &active->chunks);
		pf[npf++] = cd;
	}
	oh->doh_ra_pf = k;
	D_SPIN_UNLOCK(&active->lock);

	DFUSE_TRA_DEBUG(oh, "read-ahead bucket %lu window %u prefetching %d", b, oh->doh_ra_win, npf);

	for (i = 0; i < npf; i++) {
		DFUSE_IE_STAT_ADD(ie, DS_PREFETCH);
		chunk_fetch(dfuse_info, 0, oh, pf[i], -1);
	}
}

static bool
chunk_read(fuse_req_t req, size_t len, off_t position, struct dfuse_obj_hdl *oh)
{
	/* Same eligibility as chunk_read_one().  Update the detector before the request is
	 * replied to as the handle may be released once that has happened.
	 */
	if (len == K128 && (position % K128) == 0 &&
	    D_ALIGNUP(position + len - 1, CHUNK_SIZE) <= oh->doh_ie->ie_stat.st_size)
		ra_update(fuse_req_userdata(req), oh, position);

	return chunk_read_one(req, len, position, oh);
}

void
dfuse_cb_read(fuse_req_t req, fuse_ino_t ino, size_t len, off_t position, struct fuse_file_info *fi)
{
	struct dfuse_obj_hdl *oh         = (struct dfuse_obj_hdl *)fi->fh;
	struct active_inode  *active     = oh->doh_ie->ie_active;
	struct dfuse_info    *dfuse_info = fuse_req_userdata(req);
	bool                  mock_read  = false;
	struct dfuse_eq      *eqt;
	int                   rc;
	struct dfuse_event   *ev;

	DFUSE_IE_STAT_ADD(oh->doh_ie, DS_READ);

	/* A write or truncate through another handle also invalidates a cached EOF. */
	if (!atomic_load_relaxed(&active->read_cache_invalidated) && oh->doh_linear_read &&
	    oh->doh_linear_read_eof && position == oh->doh_linear_read_pos) {
		DFUSE_TRA_DEBUG(oh, "Returning EOF early without round trip %#zx", position);
		oh->doh_linear_read_eof = false;
		oh->doh_linear_read     = false;

		if (active->readahead)
			DFUSE_IE_STAT_ADD(oh->doh_ie, DS_PRE_READ);
		DFUSE_REPLY_BUFQ(oh, req, NULL, 0);
		return;
	}

	if (active->readahead && dfuse_readahead_reply(req, len, position, oh))
		return;

	if (oh->doh_caching && chunk_read(req, len, position, oh))
		return;

	eqt = pick_eqt(dfuse_info);

	ev = d_slab_acquire(eqt->de_read_slab);
	if (ev == NULL)
		D_GOTO(err, rc = ENOMEM);

	/* Take one snapshot of the written range. Concurrent writes must not lose an extent or
	 * let this read synthesize zeros over data from a completed write.  ie_truncated is only
	 * set with data caching, so skip the lock otherwise.
	 */
	if (dfuse_cont_data_caching(oh->doh_ie->ie_dfs)) {
		D_SPIN_LOCK(&active->lock);
		if (oh->doh_ie->ie_truncated && position + len < oh->doh_ie->ie_stat.st_size &&
		    ((oh->doh_ie->ie_start_off == 0 && oh->doh_ie->ie_end_off == 0) ||
		     position >= oh->doh_ie->ie_end_off ||
		     position + len <= oh->doh_ie->ie_start_off)) {
			DFUSE_TRA_DEBUG(oh, "Returning zeros");
			mock_read = true;
		}
		D_SPIN_UNLOCK(&active->lock);
	}

	/* DFuse requests a buffer size of "0" which translates to 1024*1024 at the time of writing
	 * however this may change over time.  If the kernel ever starts requesting larger reads
	 * then dfuse will need to be updated to pre-allocate larger buffers.  Add a warning here,
	 * not that DFuse won't function correctly but if this value ever changes then DFuse will
	 * need updating to make full use of larger buffer sizes.
	 */
	if (len > ev->de_iov.iov_buf_len) {
		D_WARN("Fuse read buffer not large enough %zx > %zx\n", len,
		       ev->de_iov.iov_buf_len);
	}

	ev->de_iov.iov_len  = len;
	ev->de_req          = req;
	ev->de_sgl.sg_nr    = 1;
	ev->de_oh           = oh;
	ev->de_req_len      = len;
	ev->de_req_position = position;

	if (mock_read) {
		DFUSE_TRA_DEBUG(
		    oh,
		    "handled mock_read synthetic zero reply: pos=%#zx len=%#zx (dfs_read bypassed)",
		    position, len);
		memset(ev->de_iov.iov_buf, 0, len);
		ev->de_len = len;
		dfuse_cb_read_complete(ev);
		return;
	}

	ev->de_complete_cb = dfuse_cb_read_complete;

	DFUSE_IE_WFLUSH(oh->doh_ie);

	rc = dfs_read(oh->doh_dfs, oh->doh_obj, &ev->de_sgl, position, &ev->de_len, &ev->de_ev);
	if (rc != 0) {
		D_GOTO(err, rc);
		return;
	}

	/* Send a message to the async thread to wake it up and poll for events */
	dfuse_eq_wakeup(eqt);

	/* Now ensure there are more descriptors for the next request */
	d_slab_restock(eqt->de_read_slab);

	return;
err:
	DFUSE_REPLY_ERR_RAW(oh, req, rc);
	if (ev) {
		daos_event_fini(&ev->de_ev);
		d_slab_release(eqt->de_read_slab, ev);
	}
}

static void
pre_read_mark_done(struct active_inode *active)
{
	struct read_req *rr, *rrn;
	int              rc;

	D_SPIN_LOCK(&active->lock);
	active->readahead->complete = true;
	rc                          = active->readahead->dra_rc;
	if (rc == 0 && active->readahead->dra_ev == NULL)
		rc = EIO;
	D_SPIN_UNLOCK(&active->lock);

	/* No lock is held here as after complete is set then nothing further is added */
	d_list_for_each_entry_safe(rr, rrn, &active->readahead->req_list, list) {
		d_list_del(&rr->list);
		if (rc != 0)
			DFUSE_REPLY_ERR_RAW(rr->oh, rr->req, rc);
		else
			readahead_actual_reply(active, rr);
		D_FREE(rr);
	}
}

static void
dfuse_cb_pre_read_complete(struct dfuse_event *ev)
{
	struct dfuse_info        *dfuse_info = ev->de_di;
	struct dfuse_inode_entry *ie         = ev->de_ie;
	struct active_inode      *active     = ie->ie_active;

	active->readahead->dra_rc = ev->de_ev.ev_error;

	if (ev->de_ev.ev_error != 0) {
		daos_event_fini(&ev->de_ev);
		d_slab_release(ev->de_eqt->de_pre_read_slab, ev);
		active->readahead->dra_ev = NULL;
		pre_read_mark_done(active);
		/* Drop the extra ref on active, the file could be closed before this read completes
		 */
		active_ie_decref(dfuse_info, ie);
		return;
	}

	/* If the length is not as expected then the file has been modified since the last stat so
	 * discard this cache and use regular reads.
	 *
	 * TODO: This validation is too weak. A length mismatch only detects one class of change,
	 * primarily shrink. It does not detect files that were rewritten at the same size,
	 * replaced by rename at the same size, or grown after the snapshot used for pre-read.
	 * Timed-cache write-through workloads can hit those patterns, so the open path currently
	 * disables pre-read there until this validation is strengthened.
	 */
	if (ev->de_len != ev->de_readahead_len) {
		daos_event_fini(&ev->de_ev);
		d_slab_release(ev->de_eqt->de_pre_read_slab, ev);
		active->readahead->dra_ev = NULL;
	}
	pre_read_mark_done(active);
	/* Drop the extra ref on active, the file could be closed before this read completes */
	active_ie_decref(dfuse_info, ie);
}

void
dfuse_pre_read(struct dfuse_info *dfuse_info, struct dfuse_inode_entry *ie)
{
	struct active_inode *active = ie->ie_active;
	struct dfuse_eq    *eqt;
	int                 rc;
	struct dfuse_event *ev;
	size_t               len = ie->ie_stat.st_size;

	eqt = pick_eqt(dfuse_info);
	ev = d_slab_acquire(eqt->de_pre_read_slab);
	if (ev == NULL)
		D_GOTO(err, rc = ENOMEM);

	ev->de_iov.iov_len   = len;
	ev->de_req           = 0;
	ev->de_sgl.sg_nr     = 1;
	ev->de_ie            = ie;
	ev->de_readahead_len = len;
	ev->de_req_position  = 0;
	ev->de_di            = dfuse_info;

	ev->de_complete_cb        = dfuse_cb_pre_read_complete;
	active->readahead->dra_ev = ev;

	rc = dfs_read(ie->ie_dfs->dfs_ns, ie->ie_obj, &ev->de_sgl, 0, &ev->de_len, &ev->de_ev);
	if (rc != 0)
		goto err;

	/* Send a message to the async thread to wake it up and poll for events */
	dfuse_eq_wakeup(eqt);

	/* Now ensure there are more descriptors for the next request */
	d_slab_restock(eqt->de_pre_read_slab);

	return;
err:
	active->readahead->dra_rc = rc;
	if (ev) {
		daos_event_fini(&ev->de_ev);
		d_slab_release(eqt->de_pre_read_slab, ev);
		active->readahead->dra_ev = NULL;
	}
	active_ie_decref(dfuse_info, ie);
	pre_read_mark_done(active);
}
