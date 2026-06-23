/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (C) 2026 Intel Corporation. All rights reserved.
 */

#ifndef SPDK_NVMF_IOSPLIT_H
#define SPDK_NVMF_IOSPLIT_H

#include "spdk/stdinc.h"

struct spdk_nvmf_request;
struct iosplit_ctx;

/* Default config (bytes). chunk_size 16 KiB; split only commands strictly larger than 2x. */
#define IOSPLIT_DEFAULT_CHUNK_SIZE	(16 * 1024)
#define IOSPLIT_DEFAULT_THRESHOLD	(2 * IOSPLIT_DEFAULT_CHUNK_SIZE)

/* Transport primitives the module calls. rdma.c provides one instance; unit tests mock it.
 * `cookie` is the opaque transport request handle, passed back to every op unchanged. All
 * submit/post ops are asynchronous: on completion the transport MUST invoke the matching
 * iosplit_child_*_complete() with the same (ctx, idx). Return 0 on accept, negative errno on
 * synchronous failure (the module treats that child as failed).
 *
 * `buffers` is an opaque per-chunk token array, sized NVMF_REQ_MAX_BUFFERS, that the module
 * never interprets: get_chunk_buffer may use it to track its own allocation (e.g. the raw
 * mempool element pointers behind each iov), and the module passes the same array back
 * unchanged to put_chunk_buffer so the transport can release exactly what it allocated.
 *
 * `finish_parent` is called once on the normal path to post the parent's CQE. `drained` is
 * called INSTEAD of finish_parent on the teardown path (after iosplit_drain) when the last
 * in-flight child of a draining parent completes: the transport tears down the parent request
 * without posting a CQE (the qpair teardown owns the abort completion). */
struct iosplit_transport_ops {
	int  (*get_chunk_buffer)(void *cookie, uint32_t length, struct iovec *iov, int *iovcnt,
				 void **buffers);
	void (*put_chunk_buffer)(void *cookie, struct iovec *iov, int iovcnt, void **buffers);
	int  (*submit_child_bdev)(void *cookie, uint32_t idx, bool is_read,
				  uint64_t offset_blocks, uint32_t num_blocks,
				  struct iovec *iov, int iovcnt);
	int  (*post_child_rdma)(void *cookie, uint32_t idx, bool to_host,
				uint64_t offset_bytes, uint32_t length,
				struct iovec *iov, int iovcnt);
	void (*finish_parent)(void *cookie, uint16_t sct, uint16_t sc);
	/* Called INSTEAD of finish_parent when a draining parent's last child completes: the
	 * transport frees/tears down the parent request WITHOUT posting a CQE (qpair teardown owns
	 * the abort completion). After this returns the cookie is dead. */
	void (*drained)(void *cookie);
};

/* Global config. chunk_size/split_threshold are stored verbatim here; chunk_size is converted
 * to a >= 1 block count at split start (iosplit_start). set_config rejects a zero chunk_size or
 * split_threshold (-EINVAL). */
int  iosplit_set_config(bool enable, uint32_t chunk_size, uint32_t split_threshold,
			bool latency_enable);
void iosplit_get_config(bool *enable, uint32_t *chunk_size, uint32_t *split_threshold,
			bool *latency_enable);
void iosplit_config_cleanup(void);

/* Per-direction child-latency accumulator (raw TSC ticks). min_tsc is seeded on the first
 * sample via the count==0 guard in iosplit_lat_record, so a zero-initialised instance is valid
 * (no UINT64_MAX sentinel needed). The RPC layer converts ticks to microseconds. */
struct iosplit_lat {
	uint64_t count;		/* timed children in this direction */
	uint64_t sum_tsc;	/* sum of per-child deltas (ticks) */
	uint64_t min_tsc;	/* min per-child delta (ticks); valid once count > 0 */
	uint64_t max_tsc;	/* max per-child delta (ticks); valid once count > 0 */
};

struct iosplit_stats {
	uint64_t commands_split;	/* parents that began splitting (iosplit_start) */
	uint64_t sub_ios_issued;	/* child chunks created across all splits */
	uint64_t sub_ios_completed;	/* child chunks that reached DONE (buffer reclaimed) */
	uint64_t commands_completed;	/* parents fully aggregated (all children done; CQE emitted or drained) */
	struct iosplit_lat read_lat;	/* read children: buffer-alloc -> buffer-free latency */
	struct iosplit_lat write_lat;	/* write children: buffer-alloc -> buffer-free latency */
};
void iosplit_get_stats(struct iosplit_stats *out);

/* True if this command should be split given the current config: enabled, READ/WRITE opcode,
 * carries data, and length > threshold. Fused/DIF/in-capsule exclusion is enforced at the
 * transport hook before calling this (those fields are not reachable from the generic req). */
bool iosplit_should_split(struct spdk_nvmf_request *req);

/* Pure split math (block-based — single source of truth). blocks_per_chunk >= 1. */
uint32_t iosplit_num_children(uint64_t total_blocks, uint32_t blocks_per_chunk);
void iosplit_child_range(uint32_t idx, uint64_t total_blocks, uint32_t blocks_per_chunk,
			 uint32_t block_size,
			 uint64_t *rel_offset_blocks, uint32_t *num_blocks,
			 uint64_t *offset_bytes, uint32_t *length);

/* Begin splitting. Allocates ctx + N children, stores the ctx pointer on req (reachable via
 * iosplit_req_get_ctx), and kicks stage 1 of each child. Returns 0 on success (children launched),
 * or negative errno if ctx/child allocation failed (caller fails the request; nothing launched). */
int iosplit_start(struct spdk_nvmf_request *req, uint64_t total_length, uint64_t start_lba,
		  uint32_t block_size, bool is_read,
		  const struct iosplit_transport_ops *ops, void *cookie);

/* Completion callbacks invoked by the transport when a child's bdev IO / RDMA transfer finishes. */
void iosplit_child_bdev_complete(struct iosplit_ctx *ctx, uint32_t idx, bool success);
void iosplit_child_rdma_complete(struct iosplit_ctx *ctx, uint32_t idx, bool success);

/* Teardown: stop launching, free ctx when the last in-flight child drains. No finish_parent. */
void iosplit_drain(struct iosplit_ctx *ctx);

/* Accessor for the ctx stored on a parent request (NULL if not splitting). */
struct iosplit_ctx *iosplit_req_get_ctx(struct spdk_nvmf_request *req);

#endif /* SPDK_NVMF_IOSPLIT_H */
