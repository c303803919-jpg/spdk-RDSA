/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (C) 2026 Intel Corporation. All rights reserved.
 */

#include "iosplit.h"
#include "spdk/nvme_spec.h"
#include "spdk/nvmf_transport.h"
#include "spdk/log.h"
#include "spdk/util.h"
#include "spdk/env.h"		/* spdk_get_ticks */
#include "nvmf_internal.h"

/* Global config, guarded by a mutex (set from the RPC thread, read at NEED_BUFFER). The hot
 * path reads a snapshot under the lock; this is off the per-IO fast path only at split start. */
static struct {
	bool		enable;
	uint32_t	chunk_size;
	uint32_t	split_threshold;
	bool		latency_enable;
} g_iosplit_cfg = {
	.enable = false,
	.chunk_size = IOSPLIT_DEFAULT_CHUNK_SIZE,
	.split_threshold = IOSPLIT_DEFAULT_THRESHOLD,
	.latency_enable = false,
};
static pthread_mutex_t g_iosplit_cfg_lock = PTHREAD_MUTEX_INITIALIZER;

static struct iosplit_stats g_iosplit_stats;

int
iosplit_set_config(bool enable, uint32_t chunk_size, uint32_t split_threshold,
		   bool latency_enable)
{
	if (chunk_size == 0 || split_threshold == 0) {
		return -EINVAL;
	}
	pthread_mutex_lock(&g_iosplit_cfg_lock);
	g_iosplit_cfg.enable = enable;
	g_iosplit_cfg.chunk_size = chunk_size;
	g_iosplit_cfg.split_threshold = split_threshold;
	g_iosplit_cfg.latency_enable = latency_enable;
	pthread_mutex_unlock(&g_iosplit_cfg_lock);
	return 0;
}

void
iosplit_get_config(bool *enable, uint32_t *chunk_size, uint32_t *split_threshold,
		   bool *latency_enable)
{
	pthread_mutex_lock(&g_iosplit_cfg_lock);
	if (enable) { *enable = g_iosplit_cfg.enable; }
	if (chunk_size) { *chunk_size = g_iosplit_cfg.chunk_size; }
	if (split_threshold) { *split_threshold = g_iosplit_cfg.split_threshold; }
	if (latency_enable) { *latency_enable = g_iosplit_cfg.latency_enable; }
	pthread_mutex_unlock(&g_iosplit_cfg_lock);
}

void
iosplit_config_cleanup(void)
{
	pthread_mutex_lock(&g_iosplit_cfg_lock);
	g_iosplit_cfg.enable = false;
	g_iosplit_cfg.chunk_size = IOSPLIT_DEFAULT_CHUNK_SIZE;
	g_iosplit_cfg.split_threshold = IOSPLIT_DEFAULT_THRESHOLD;
	g_iosplit_cfg.latency_enable = false;
	pthread_mutex_unlock(&g_iosplit_cfg_lock);
	memset(&g_iosplit_stats, 0, sizeof(g_iosplit_stats));
}

void
iosplit_get_stats(struct iosplit_stats *out)
{
	if (out == NULL) {
		return;
	}
	*out = g_iosplit_stats;
}

uint32_t
iosplit_num_children(uint64_t total_blocks, uint32_t blocks_per_chunk)
{
	if (blocks_per_chunk == 0) {
		blocks_per_chunk = 1;
	}
	return (uint32_t)((total_blocks + blocks_per_chunk - 1) / blocks_per_chunk);
}

void
iosplit_child_range(uint32_t idx, uint64_t total_blocks, uint32_t blocks_per_chunk,
		    uint32_t block_size,
		    uint64_t *rel_offset_blocks, uint32_t *num_blocks,
		    uint64_t *offset_bytes, uint32_t *length)
{
	/* nb <= blocks_per_chunk, so length == nb * block_size <= chunk_size, which is itself a
	 * uint32_t config value — the 32-bit product below cannot overflow. */
	uint64_t off = (uint64_t)idx * blocks_per_chunk;
	uint64_t remain = (off < total_blocks) ? (total_blocks - off) : 0;
	uint32_t nb = (uint32_t)spdk_min(remain, (uint64_t)blocks_per_chunk);

	*rel_offset_blocks = off;
	*num_blocks = nb;
	*offset_bytes = off * block_size;
	*length = nb * block_size;
}

bool
iosplit_should_split(struct spdk_nvmf_request *req)
{
	bool enable;
	uint32_t threshold;
	uint8_t opc;

	iosplit_get_config(&enable, NULL, &threshold, NULL);
	if (!enable) {
		return false;
	}
	if (req == NULL || req->cmd == NULL) {
		return false;
	}
	if (req->xfer != SPDK_NVME_DATA_HOST_TO_CONTROLLER &&
	    req->xfer != SPDK_NVME_DATA_CONTROLLER_TO_HOST) {
		return false;
	}
	opc = req->cmd->nvme_cmd.opc;
	if (opc != SPDK_NVME_OPC_READ && opc != SPDK_NVME_OPC_WRITE) {
		return false;
	}
	/* Exclude fused commands and metadata/DIF — handled by later tasks' eligibility, but the
	 * length gate already excludes the common small-IO case. */
	if (req->length <= threshold) {
		return false;
	}
	return true;
}

enum iosplit_child_state {
	CHILD_INIT = 0,
	CHILD_BDEV,	/* bdev IO in flight */
	CHILD_RDMA,	/* RDMA transfer in flight */
	CHILD_DONE,
};

struct iosplit_child {
	uint32_t			idx;
	enum iosplit_child_state	state;
	uint64_t			rel_offset_blocks;
	uint32_t			num_blocks;
	uint64_t			offset_bytes;
	uint32_t			length;
	struct iovec			iov[NVMF_REQ_MAX_BUFFERS];
	int				iovcnt;
	/* Opaque per-chunk buffer tokens owned by the transport for this child's lifetime; the
	 * module passes them unchanged from get_chunk_buffer to put_chunk_buffer. */
	void				*buffers[NVMF_REQ_MAX_BUFFERS];
	bool				buf_held;
	uint64_t			start_tsc;	/* TSC at get_chunk_buffer success; 0 if untimed */
};

struct iosplit_ctx {
	struct spdk_nvmf_request	*req;
	const struct iosplit_transport_ops *ops;
	void				*cookie;
	bool				is_read;
	bool				latency_enabled;	/* snapshot of cfg at split start */
	uint64_t			start_lba;
	uint32_t			n_children;
	uint32_t			remaining;	/* children not yet CHILD_DONE */
	bool				draining;
	uint16_t			err_sct;	/* aggregated status (first error wins) */
	uint16_t			err_sc;
	bool				has_err;
	uint32_t			dispatch_depth;	/* >0 while launching/advancing children on the stack */
	struct iosplit_child		children[];
};

struct iosplit_ctx *
iosplit_req_get_ctx(struct spdk_nvmf_request *req)
{
	return req ? (struct iosplit_ctx *)req->iosplit_ctx : NULL;
}

/* Fold one child's latency (ticks) into a per-direction accumulator. The count==0 guard seeds
 * min on the first sample, so a zero-initialised accumulator needs no sentinel. */
static void
iosplit_lat_record(struct iosplit_lat *l, uint64_t delta)
{
	if (l->count == 0 || delta < l->min_tsc) { l->min_tsc = delta; }
	if (delta > l->max_tsc) { l->max_tsc = delta; }
	l->count++;
	l->sum_tsc += delta;
}

/* Release a child's buffer (once) and mark it done; decrement the parent counter. */
static void
iosplit_child_finish(struct iosplit_ctx *ctx, struct iosplit_child *c)
{
	if (c->buf_held) {
		if (ctx->latency_enabled) {
			uint64_t delta = spdk_get_ticks() - c->start_tsc;
			iosplit_lat_record(ctx->is_read ? &g_iosplit_stats.read_lat
					   : &g_iosplit_stats.write_lat, delta);
		}
		ctx->ops->put_chunk_buffer(ctx->cookie, c->iov, c->iovcnt, c->buffers);
		c->buf_held = false;
	}
	c->state = CHILD_DONE;
	assert(ctx->remaining > 0);
	ctx->remaining--;
	g_iosplit_stats.sub_ios_completed++;
}

/* Record the first child error as the parent's NVMe status. */
static void
iosplit_set_error(struct iosplit_ctx *ctx)
{
	if (!ctx->has_err) {
		ctx->has_err = true;
		ctx->err_sct = SPDK_NVME_SCT_GENERIC;
		ctx->err_sc = SPDK_NVME_SC_INTERNAL_DEVICE_ERROR;
	}
}

/* Free ctx and (unless draining) emit the single CQE. Called only at dispatch_depth 0 (the
 * public entry points below guarantee this via the launch/advance depth guard), so ctx is never
 * freed while an outer frame still holds it across a synchronous op completion. No-op until all
 * children are done. */
static void
iosplit_try_complete(struct iosplit_ctx *ctx)
{
	struct spdk_nvmf_request *req;
	const struct iosplit_transport_ops *ops;
	void *cookie;
	bool draining;
	uint16_t sct, sc;

	if (ctx->remaining != 0) {
		return;
	}
	req = ctx->req;
	ops = ctx->ops;
	cookie = ctx->cookie;
	draining = ctx->draining;
	sct = ctx->has_err ? ctx->err_sct : SPDK_NVME_SCT_GENERIC;
	sc  = ctx->has_err ? ctx->err_sc  : SPDK_NVME_SC_SUCCESS;

	req->iosplit_ctx = NULL;
	free(ctx);
	g_iosplit_stats.commands_completed++;
	if (draining) {
		ops->drained(cookie);
	} else {
		ops->finish_parent(cookie, sct, sc);
	}
}

/* Kick stage 1 for a child: read -> bdev read; write -> RDMA read (pull from host). */
static void
iosplit_child_start(struct iosplit_ctx *ctx, struct iosplit_child *c)
{
	int rc;

	rc = ctx->ops->get_chunk_buffer(ctx->cookie, c->length, c->iov, &c->iovcnt, c->buffers);
	if (rc != 0) {
		iosplit_set_error(ctx);
		iosplit_child_finish(ctx, c);
		return;
	}
	c->buf_held = true;
	if (ctx->latency_enabled) {
		c->start_tsc = spdk_get_ticks();
	}

	if (ctx->is_read) {
		c->state = CHILD_BDEV;
		rc = ctx->ops->submit_child_bdev(ctx->cookie, c->idx, true,
						 ctx->start_lba + c->rel_offset_blocks, c->num_blocks,
						 c->iov, c->iovcnt);
	} else {
		c->state = CHILD_RDMA;
		rc = ctx->ops->post_child_rdma(ctx->cookie, c->idx, false /*from host*/,
					       c->offset_bytes, c->length, c->iov, c->iovcnt);
	}
	if (rc != 0) {
		iosplit_set_error(ctx);
		iosplit_child_finish(ctx, c);
	}
}

int
iosplit_start(struct spdk_nvmf_request *req, uint64_t total_length, uint64_t start_lba,
	      uint32_t block_size, bool is_read,
	      const struct iosplit_transport_ops *ops, void *cookie)
{
	struct iosplit_ctx *ctx;
	uint32_t chunk_size, blocks_per_chunk, n, i;
	uint64_t total_blocks;
	bool latency_enabled = false;

	iosplit_get_config(NULL, &chunk_size, NULL, &latency_enabled);
	if (block_size == 0) {
		return -EINVAL;
	}
	blocks_per_chunk = chunk_size / block_size;
	if (blocks_per_chunk == 0) {
		blocks_per_chunk = 1;
	}
	/* total_length is a block multiple by construction (the transport derives it from a block
	 * count); integer division below would otherwise silently drop a partial trailing block. */
	total_blocks = total_length / block_size;
	n = iosplit_num_children(total_blocks, blocks_per_chunk);
	if (n == 0) {
		return -EINVAL;
	}

	ctx = calloc(1, sizeof(*ctx) + (size_t)n * sizeof(struct iosplit_child));
	if (ctx == NULL) {
		return -ENOMEM;
	}
	ctx->req = req;
	ctx->ops = ops;
	ctx->cookie = cookie;
	ctx->is_read = is_read;
	ctx->latency_enabled = latency_enabled;
	ctx->start_lba = start_lba;
	ctx->n_children = n;
	ctx->remaining = n;
	req->iosplit_ctx = ctx;

	for (i = 0; i < n; i++) {
		struct iosplit_child *c = &ctx->children[i];
		c->idx = i;
		iosplit_child_range(i, total_blocks, blocks_per_chunk, block_size,
				    &c->rel_offset_blocks, &c->num_blocks, &c->offset_bytes, &c->length);
	}

	g_iosplit_stats.commands_split++;
	g_iosplit_stats.sub_ios_issued += n;

	/* Launch all children (no window — QP send budget is the only cap, enforced by ops).
	 * dispatch_depth pins ctx for the whole launch: even if an op completes synchronously and
	 * re-enters a completion callback that drives remaining to 0, the free is deferred until
	 * this outermost frame unwinds below. */
	ctx->dispatch_depth++;
	for (i = 0; i < n; i++) {
		iosplit_child_start(ctx, &ctx->children[i]);
	}
	if (--ctx->dispatch_depth == 0) {
		iosplit_try_complete(ctx);
	}
	return 0;
}

/* Advance one child after its bdev IO completes. Does NOT finalize the parent — the public
 * wrapper does that once the dispatch frame unwinds. */
static void
iosplit_advance_after_bdev(struct iosplit_ctx *ctx, uint32_t idx, bool success)
{
	struct iosplit_child *c = &ctx->children[idx];
	int rc;

	if (ctx->is_read) {
		/* Read: bdev done -> post RDMA WRITE to host. */
		if (!success) {
			iosplit_set_error(ctx);
			iosplit_child_finish(ctx, c);
			return;
		}
		c->state = CHILD_RDMA;
		rc = ctx->ops->post_child_rdma(ctx->cookie, idx, true /*to host*/,
					       c->offset_bytes, c->length, c->iov, c->iovcnt);
		if (rc != 0) {
			iosplit_set_error(ctx);
			iosplit_child_finish(ctx, c);
		}
	} else {
		/* Write: bdev write done -> child complete. */
		if (!success) {
			iosplit_set_error(ctx);
		}
		iosplit_child_finish(ctx, c);
	}
}

/* Advance one child after its RDMA transfer completes. Does NOT finalize the parent. */
static void
iosplit_advance_after_rdma(struct iosplit_ctx *ctx, uint32_t idx, bool success)
{
	struct iosplit_child *c = &ctx->children[idx];
	int rc;

	if (ctx->is_read) {
		/* Read: RDMA WRITE ACKed -> child complete. */
		if (!success) {
			iosplit_set_error(ctx);
		}
		iosplit_child_finish(ctx, c);
	} else {
		/* Write: RDMA READ (pull) done -> submit bdev write. */
		if (!success) {
			iosplit_set_error(ctx);
			iosplit_child_finish(ctx, c);
			return;
		}
		c->state = CHILD_BDEV;
		rc = ctx->ops->submit_child_bdev(ctx->cookie, idx, false /*write*/,
						 ctx->start_lba + c->rel_offset_blocks, c->num_blocks,
						 c->iov, c->iovcnt);
		if (rc != 0) {
			iosplit_set_error(ctx);
			iosplit_child_finish(ctx, c);
		}
	}
}

void
iosplit_child_bdev_complete(struct iosplit_ctx *ctx, uint32_t idx, bool success)
{
	assert(idx < ctx->n_children);
	/* Guard against synchronous (re-entrant) op completion freeing ctx mid-advance: bump the
	 * depth, advance, and finalize only when this is the outermost frame. */
	ctx->dispatch_depth++;
	iosplit_advance_after_bdev(ctx, idx, success);
	if (--ctx->dispatch_depth == 0) {
		iosplit_try_complete(ctx);
	}
}

void
iosplit_child_rdma_complete(struct iosplit_ctx *ctx, uint32_t idx, bool success)
{
	assert(idx < ctx->n_children);
	ctx->dispatch_depth++;
	iosplit_advance_after_rdma(ctx, idx, success);
	if (--ctx->dispatch_depth == 0) {
		iosplit_try_complete(ctx);
	}
}

void
iosplit_drain(struct iosplit_ctx *ctx)
{
	if (ctx == NULL) {
		return;
	}
	/* Stop the parent from being completed normally. In-flight children keep running; their
	 * completion callbacks reclaim resources and decrement remaining via iosplit_child_finish.
	 * When the last in-flight child drains, iosplit_try_complete frees ctx WITHOUT calling
	 * finish_parent (the transport teardown owns the CQE/abort for this request). */
	ctx->draining = true;
	/* If nothing is in flight (all children already DONE), complete the free now. */
	iosplit_try_complete(ctx);
}
