/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (C) 2026 Intel Corporation. All rights reserved.
 */

#include "iosplit.h"
#include "spdk/nvme_spec.h"
#include "spdk/nvmf_transport.h"
#include "spdk/log.h"
#include "spdk/util.h"
#include "nvmf_internal.h"

/* Global config, guarded by a mutex (set from the RPC thread, read at NEED_BUFFER). The hot
 * path reads a snapshot under the lock; this is off the per-IO fast path only at split start. */
static struct {
	bool		enable;
	uint32_t	chunk_size;
	uint32_t	split_threshold;
} g_iosplit_cfg = {
	.enable = false,
	.chunk_size = IOSPLIT_DEFAULT_CHUNK_SIZE,
	.split_threshold = IOSPLIT_DEFAULT_THRESHOLD,
};
static pthread_mutex_t g_iosplit_cfg_lock = PTHREAD_MUTEX_INITIALIZER;

static struct iosplit_stats g_iosplit_stats;

int
iosplit_set_config(bool enable, uint32_t chunk_size, uint32_t split_threshold)
{
	if (chunk_size == 0 || split_threshold == 0) {
		return -EINVAL;
	}
	pthread_mutex_lock(&g_iosplit_cfg_lock);
	g_iosplit_cfg.enable = enable;
	g_iosplit_cfg.chunk_size = chunk_size;
	g_iosplit_cfg.split_threshold = split_threshold;
	pthread_mutex_unlock(&g_iosplit_cfg_lock);
	return 0;
}

void
iosplit_get_config(bool *enable, uint32_t *chunk_size, uint32_t *split_threshold)
{
	pthread_mutex_lock(&g_iosplit_cfg_lock);
	if (enable) { *enable = g_iosplit_cfg.enable; }
	if (chunk_size) { *chunk_size = g_iosplit_cfg.chunk_size; }
	if (split_threshold) { *split_threshold = g_iosplit_cfg.split_threshold; }
	pthread_mutex_unlock(&g_iosplit_cfg_lock);
}

void
iosplit_config_cleanup(void)
{
	pthread_mutex_lock(&g_iosplit_cfg_lock);
	g_iosplit_cfg.enable = false;
	g_iosplit_cfg.chunk_size = IOSPLIT_DEFAULT_CHUNK_SIZE;
	g_iosplit_cfg.split_threshold = IOSPLIT_DEFAULT_THRESHOLD;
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

	iosplit_get_config(&enable, NULL, &threshold);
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
