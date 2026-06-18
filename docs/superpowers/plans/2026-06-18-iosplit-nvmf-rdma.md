# iosplit (NVMe-oF/RDMA large-IO splitting) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Split a large NVMe-oF/RDMA read/write command into N independent sub-IOs (each: own buffer + own bdev sub-IO + own RDMA transfer, freed on complete), tracked by a completion counter/bitmap, emitting one CQE — reducing large-IO tail latency via pipelining.

**Architecture:** A standalone `lib/nvmf/iosplit.{c,h}` module owns all orchestration (split math, per-child mini state machine, completion aggregation, single-CQE gate, teardown drain). Everything touching RDMA/bdev/buffers is reached through a `struct iosplit_transport_ops` callback table that `rdma.c` fills in — keeping the module decoupled, portable across SPDK versions, and unit-testable without RDMA. One command = one `rdma_request` (parent); children are lightweight structs reusing the existing `data_wr_pool`. qdlimit admits the whole command first (unchanged); iosplit splits downstream — zero coupling.

**Tech Stack:** C, SPDK NVMe-oF target (`lib/nvmf`), RDMA transport, CUnit unit tests, soft-RoCE (rxe) integration, Python RPC + `scripts/rpc.py` CLI.

**Spec:** `docs/superpowers/specs/2026-06-18-iosplit-nvmf-rdma-design.md`

**Branch:** `iosplit` (already created, off the qdlimit head).

---

## File Structure

| File | Responsibility | Action |
|------|----------------|--------|
| `lib/nvmf/iosplit.h` | Public module API: config, should_split, split math, ops vtable, start/complete/drain | Create |
| `lib/nvmf/iosplit.c` | All orchestration logic (pure of RDMA/bdev specifics) | Create |
| `lib/nvmf/Makefile` | Add `iosplit.c` to the RDMA-conditional source list | Modify |
| `include/spdk/nvmf_transport.h` | Add `void *iosplit_ctx` field to `struct spdk_nvmf_request` | Modify |
| `lib/nvmf/rdma.c` | Provide `iosplit_transport_ops` impl + thin marked hooks (NEED_BUFFER, free, teardown) | Modify |
| `lib/nvmf/nvmf_rpc.c` | `nvmf_iosplit_set_config` / `get_config` / `get_stats` RPCs | Modify |
| `python/spdk/rpc/nvmf.py` | Python bindings for the 3 RPCs | Modify |
| `scripts/rpc.py` | CLI subparsers for the 3 RPCs | Modify |
| `test/unit/lib/nvmf/iosplit.c/iosplit_ut.c` | CUnit tests for the module (mocked ops) | Create |
| `test/unit/lib/nvmf/iosplit.c/Makefile` | Unit test build | Create |
| `test/unit/lib/nvmf/Makefile` | Register `iosplit.c` in the unit-test DIRS list | Modify |
| `test/nvmf/target/iosplit.sh` | rxe integration test (data integrity + stats) | Create |

The module is deliberately split so the orchestration core (`iosplit.c`) holds no RDMA types and can be compiled + tested against a mocked `iosplit_transport_ops`. The RDMA/bdev glue lives only in `rdma.c`.

---

## Task 1: Module skeleton — header API, global config, split math, should_split

**Files:**
- Create: `lib/nvmf/iosplit.h`
- Create: `lib/nvmf/iosplit.c`
- Modify: `lib/nvmf/Makefile:15`
- Create: `test/unit/lib/nvmf/iosplit.c/iosplit_ut.c`
- Create: `test/unit/lib/nvmf/iosplit.c/Makefile`
- Modify: `test/unit/lib/nvmf/Makefile:11`

- [ ] **Step 1: Create the header with the full public API**

Create `lib/nvmf/iosplit.h`:

```c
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
 * synchronous failure (the module treats that child as failed). */
struct iosplit_transport_ops {
	int  (*get_chunk_buffer)(void *cookie, uint32_t length, struct iovec *iov, int *iovcnt);
	void (*put_chunk_buffer)(void *cookie, struct iovec *iov, int iovcnt);
	int  (*submit_child_bdev)(void *cookie, uint32_t idx, bool is_read,
				  uint64_t offset_blocks, uint32_t num_blocks,
				  struct iovec *iov, int iovcnt);
	int  (*post_child_rdma)(void *cookie, uint32_t idx, bool to_host,
				uint64_t offset_bytes, uint32_t length,
				struct iovec *iov, int iovcnt);
	void (*finish_parent)(void *cookie, uint16_t sct, uint16_t sc);
};

/* Global config. chunk_size and split_threshold are clamped to >= 1 block worth at start time. */
int  iosplit_set_config(bool enable, uint32_t chunk_size, uint32_t split_threshold);
void iosplit_get_config(bool *enable, uint32_t *chunk_size, uint32_t *split_threshold);
void iosplit_config_cleanup(void);

struct iosplit_stats {
	uint64_t commands_split;
	uint64_t sub_ios_issued;
};
void iosplit_get_stats(struct iosplit_stats *out);

/* True if this command should be split given the current config. Pure function of req fields
 * (READ/WRITE, not fused, has data, length > threshold) + global config. */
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
```

- [ ] **Step 2: Create `lib/nvmf/iosplit.c` with config + split math + should_split only**

Create `lib/nvmf/iosplit.c` (later tasks append the ctx/child orchestration):

```c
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
```

- [ ] **Step 3: Add `iosplit.c` to the library build**

Modify `lib/nvmf/Makefile` line 15. Change:

```make
C_SRCS-$(CONFIG_RDMA) += rdma.c qdlimit.c
```
to:
```make
C_SRCS-$(CONFIG_RDMA) += rdma.c qdlimit.c iosplit.c
```

- [ ] **Step 4: Create the unit test Makefile**

Create `test/unit/lib/nvmf/iosplit.c/Makefile`:

```make
#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (C) 2026 Intel Corporation.
#  All rights reserved.

SPDK_ROOT_DIR := $(abspath $(CURDIR)/../../../../..)

SPDK_LIB_LIST = json
TEST_FILE = iosplit_ut.c

include $(SPDK_ROOT_DIR)/mk/spdk.unittest.mk
```

- [ ] **Step 5: Register the unit test directory**

Modify `test/unit/lib/nvmf/Makefile` line 11. Change:

```make
DIRS-$(CONFIG_RDMA) += rdma.c transport.c qdlimit.c
```
to:
```make
DIRS-$(CONFIG_RDMA) += rdma.c transport.c qdlimit.c iosplit.c
```

- [ ] **Step 6: Write the failing unit test for config + split math + should_split**

Create `test/unit/lib/nvmf/iosplit.c/iosplit_ut.c`:

```c
/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (C) 2026 Intel Corporation. All rights reserved.
 */

#include "spdk/stdinc.h"
#include "spdk_cunit.h"
#include "common/lib/test_env.c"
#include "nvmf/iosplit.c"

static void
test_config_set_get(void)
{
	bool en = true;
	uint32_t cs = 0, th = 0;

	/* Defaults: disabled, 16 KiB / 32 KiB. */
	iosplit_get_config(&en, &cs, &th);
	CU_ASSERT(en == false);
	CU_ASSERT(cs == IOSPLIT_DEFAULT_CHUNK_SIZE);
	CU_ASSERT(th == IOSPLIT_DEFAULT_THRESHOLD);

	/* Set and read back. */
	CU_ASSERT(iosplit_set_config(true, 8192, 16384) == 0);
	iosplit_get_config(&en, &cs, &th);
	CU_ASSERT(en == true);
	CU_ASSERT(cs == 8192);
	CU_ASSERT(th == 16384);

	/* Zero chunk/threshold rejected. */
	CU_ASSERT(iosplit_set_config(true, 0, 16384) == -EINVAL);
	CU_ASSERT(iosplit_set_config(true, 8192, 0) == -EINVAL);

	iosplit_config_cleanup();
	iosplit_get_config(&en, NULL, NULL);
	CU_ASSERT(en == false);
}

static void
test_split_math(void)
{
	uint64_t rel_off, off_bytes;
	uint32_t nb, len;

	/* 10 blocks, 4 per chunk -> 3 children (4,4,2). */
	CU_ASSERT(iosplit_num_children(10, 4) == 3);

	iosplit_child_range(0, 10, 4, 512, &rel_off, &nb, &off_bytes, &len);
	CU_ASSERT(rel_off == 0 && nb == 4 && off_bytes == 0 && len == 2048);

	iosplit_child_range(2, 10, 4, 512, &rel_off, &nb, &off_bytes, &len);
	CU_ASSERT(rel_off == 8 && nb == 2 && off_bytes == 8 * 512 && len == 2 * 512);

	/* Exact multiple: 8 blocks, 4 per chunk -> 2 children. */
	CU_ASSERT(iosplit_num_children(8, 4) == 2);
	/* blocks_per_chunk 0 is clamped to 1. */
	CU_ASSERT(iosplit_num_children(5, 0) == 5);
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int num_failures;

	CU_set_error_action(CUEA_ABORT);
	CU_initialize_registry();

	suite = CU_add_suite("iosplit", NULL, NULL);
	CU_ADD_TEST(suite, test_config_set_get);
	CU_ADD_TEST(suite, test_split_math);

	CU_basic_set_mode(CU_BRM_VERBOSE);
	CU_basic_run_tests();
	num_failures = CU_get_number_of_failures();
	CU_cleanup_registry();
	return num_failures;
}
```

- [ ] **Step 7: Run the unit test — expect it to build and pass**

Run: `cd /Users/warren/GitHub/spdk-RDSA && ./test/unit/lib/nvmf/iosplit.c/iosplit_ut` after building via `make -C test/unit/lib/nvmf/iosplit.c`.
Expected: 2 tests, 0 failures. (Build on the Linux VM — macOS cannot compile SPDK/RDMA; see the project memory.)

- [ ] **Step 8: Commit**

```bash
git add lib/nvmf/iosplit.h lib/nvmf/iosplit.c lib/nvmf/Makefile \
        test/unit/lib/nvmf/iosplit.c/ test/unit/lib/nvmf/Makefile
git commit -m "module/nvmf/iosplit: skeleton — config, split math, should_split + unit test"
```

---

## Task 2: ctx/child structures, iosplit_start, completion gate (read happy path)

**Files:**
- Modify: `lib/nvmf/iosplit.c` (append orchestration)
- Modify: `include/spdk/nvmf_transport.h:81` (add `iosplit_ctx` field)
- Test: `test/unit/lib/nvmf/iosplit.c/iosplit_ut.c`

- [ ] **Step 1: Add the `iosplit_ctx` field to the request struct**

Modify `include/spdk/nvmf_transport.h`. After the `qdlimit_charged` line (`:81`), add:

```c
	bool				qdlimit_charged; /* holds a qdlimit slot, released exactly once */
	void				*iosplit_ctx;	/* opaque iosplit parent ctx; NULL when not splitting */
```

- [ ] **Step 2: Write the failing test for read happy path (mocked ops)**

Append to `iosplit_ut.c` (before `main`). This mock records op calls and lets the test drive completions:

```c
/* ---- mock transport ops ---- */
struct mock_call {
	enum { OP_GETBUF, OP_PUTBUF, OP_BDEV, OP_RDMA, OP_FINISH } kind;
	uint32_t idx;
	bool flag;		/* is_read for BDEV, to_host for RDMA */
	uint64_t off;
	uint32_t len;
};
static struct mock_call g_calls[64];
static int g_ncalls;
static int g_fail_op_idx = -1;	/* idx whose submit/post returns failure; -1 = none */
static uint16_t g_finish_sct, g_finish_sc;
static bool g_finished;

static void mock_reset(void)
{
	g_ncalls = 0;
	g_fail_op_idx = -1;
	g_finished = false;
	g_finish_sct = g_finish_sc = 0xffff;
}

static int mock_getbuf(void *cookie, uint32_t length, struct iovec *iov, int *iovcnt)
{
	g_calls[g_ncalls++] = (struct mock_call){.kind = OP_GETBUF, .len = length};
	iov[0].iov_base = (void *)0x1000;
	iov[0].iov_len = length;
	*iovcnt = 1;
	return 0;
}
static void mock_putbuf(void *cookie, struct iovec *iov, int iovcnt)
{
	g_calls[g_ncalls++] = (struct mock_call){.kind = OP_PUTBUF};
}
static int mock_bdev(void *cookie, uint32_t idx, bool is_read, uint64_t off, uint32_t nb,
		     struct iovec *iov, int iovcnt)
{
	g_calls[g_ncalls++] = (struct mock_call){.kind = OP_BDEV, .idx = idx, .flag = is_read, .off = off, .len = nb};
	return ((int)idx == g_fail_op_idx) ? -EIO : 0;
}
static int mock_rdma(void *cookie, uint32_t idx, bool to_host, uint64_t off, uint32_t len,
		     struct iovec *iov, int iovcnt)
{
	g_calls[g_ncalls++] = (struct mock_call){.kind = OP_RDMA, .idx = idx, .flag = to_host, .off = off, .len = len};
	return ((int)idx == g_fail_op_idx) ? -EIO : 0;
}
static void mock_finish(void *cookie, uint16_t sct, uint16_t sc)
{
	g_calls[g_ncalls++] = (struct mock_call){.kind = OP_FINISH};
	g_finished = true;
	g_finish_sct = sct;
	g_finish_sc = sc;
}
static const struct iosplit_transport_ops g_mock_ops = {
	.get_chunk_buffer = mock_getbuf,
	.put_chunk_buffer = mock_putbuf,
	.submit_child_bdev = mock_bdev,
	.post_child_rdma = mock_rdma,
	.finish_parent = mock_finish,
};

static int count_kind(int kind)
{
	int i, n = 0;
	for (i = 0; i < g_ncalls; i++) { if (g_calls[i].kind == kind) { n++; } }
	return n;
}

static void
test_read_happy_path(void)
{
	struct spdk_nvmf_request req = {};
	struct iosplit_ctx *ctx;
	uint32_t i;

	mock_reset();
	/* 10 blocks * 512 = 5120 bytes, chunk 4 blocks (2048 bytes) -> 3 children. */
	CU_ASSERT(iosplit_set_config(true, 2048, 1024) == 0);
	CU_ASSERT(iosplit_start(&req, 5120, 100, 512, true /*read*/, &g_mock_ops, &req) == 0);

	ctx = iosplit_req_get_ctx(&req);
	CU_ASSERT(ctx != NULL);
	/* Read: each child gets a buffer then a bdev read; no RDMA yet. */
	CU_ASSERT(count_kind(OP_GETBUF) == 3);
	CU_ASSERT(count_kind(OP_BDEV) == 3);
	CU_ASSERT(count_kind(OP_RDMA) == 0);

	/* Complete each bdev read -> triggers RDMA WRITE to host. */
	for (i = 0; i < 3; i++) { iosplit_child_bdev_complete(ctx, i, true); }
	CU_ASSERT(count_kind(OP_RDMA) == 3);
	CU_ASSERT(!g_finished);

	/* Complete each RDMA -> frees buffer, marks done; last one finishes parent (success). */
	for (i = 0; i < 3; i++) { iosplit_child_rdma_complete(ctx, i, true); }
	CU_ASSERT(count_kind(OP_PUTBUF) == 3);
	CU_ASSERT(g_finished);
	CU_ASSERT(g_finish_sct == SPDK_NVME_SCT_GENERIC);
	CU_ASSERT(g_finish_sc == SPDK_NVME_SC_SUCCESS);
	/* ctx freed: req pointer cleared. */
	CU_ASSERT(iosplit_req_get_ctx(&req) == NULL);

	iosplit_config_cleanup();
}
```

Add `CU_ADD_TEST(suite, test_read_happy_path);` in `main`.

- [ ] **Step 3: Run the test to verify it fails**

Run: build + run `iosplit_ut`.
Expected: FAIL/compile error — `iosplit_start`, `iosplit_child_*_complete`, `iosplit_req_get_ctx` not yet defined.

- [ ] **Step 4: Implement ctx/child structures + start + read completion gate**

Append to `lib/nvmf/iosplit.c`:

```c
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
	bool				buf_held;
};

struct iosplit_ctx {
	struct spdk_nvmf_request	*req;
	const struct iosplit_transport_ops *ops;
	void				*cookie;
	bool				is_read;
	uint64_t			start_lba;
	uint32_t			n_children;
	uint32_t			remaining;	/* children not yet CHILD_DONE */
	bool				draining;
	uint16_t			err_sct;	/* aggregated status (first error wins) */
	uint16_t			err_sc;
	bool				has_err;
	struct iosplit_child		children[];
};

struct iosplit_ctx *
iosplit_req_get_ctx(struct spdk_nvmf_request *req)
{
	return req ? (struct iosplit_ctx *)req->iosplit_ctx : NULL;
}

/* Release a child's buffer (once) and mark it done; decrement the parent counter. */
static void
iosplit_child_finish(struct iosplit_ctx *ctx, struct iosplit_child *c)
{
	if (c->buf_held) {
		ctx->ops->put_chunk_buffer(ctx->cookie, c->iov, c->iovcnt);
		c->buf_held = false;
	}
	c->state = CHILD_DONE;
	assert(ctx->remaining > 0);
	ctx->remaining--;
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

/* All children done. Free ctx; if not draining, emit the single CQE with aggregated status. */
static void
iosplit_try_complete(struct iosplit_ctx *ctx)
{
	struct spdk_nvmf_request *req = ctx->req;
	const struct iosplit_transport_ops *ops = ctx->ops;
	void *cookie = ctx->cookie;
	bool draining = ctx->draining;
	uint16_t sct = ctx->has_err ? ctx->err_sct : SPDK_NVME_SCT_GENERIC;
	uint16_t sc  = ctx->has_err ? ctx->err_sc  : SPDK_NVME_SC_SUCCESS;

	if (ctx->remaining != 0) {
		return;
	}
	req->iosplit_ctx = NULL;
	free(ctx);
	if (!draining) {
		ops->finish_parent(cookie, sct, sc);
	}
}

/* Kick stage 1 for a child: read -> bdev read; write -> RDMA read (write path in Task 4). */
static void
iosplit_child_start(struct iosplit_ctx *ctx, struct iosplit_child *c)
{
	int rc;

	rc = ctx->ops->get_chunk_buffer(ctx->cookie, c->length, c->iov, &c->iovcnt);
	if (rc != 0) {
		iosplit_set_error(ctx);
		iosplit_child_finish(ctx, c);
		return;
	}
	c->buf_held = true;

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

	iosplit_get_config(NULL, &chunk_size, NULL);
	if (block_size == 0) {
		return -EINVAL;
	}
	blocks_per_chunk = chunk_size / block_size;
	if (blocks_per_chunk == 0) {
		blocks_per_chunk = 1;
	}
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

	/* Launch all children (no window — QP send budget is the only cap, enforced by ops). */
	for (i = 0; i < n; i++) {
		iosplit_child_start(ctx, &ctx->children[i]);
	}
	/* A synchronous all-error path may have already driven remaining to 0. */
	iosplit_try_complete(ctx);
	return 0;
}

void
iosplit_child_bdev_complete(struct iosplit_ctx *ctx, uint32_t idx, bool success)
{
	struct iosplit_child *c = &ctx->children[idx];
	int rc;

	if (ctx->is_read) {
		/* Read: bdev done -> post RDMA WRITE to host. */
		if (!success) {
			iosplit_set_error(ctx);
			iosplit_child_finish(ctx, c);
			goto done;
		}
		c->state = CHILD_RDMA;
		rc = ctx->ops->post_child_rdma(ctx->cookie, idx, true /*to host*/,
					       c->offset_bytes, c->length, c->iov, c->iovcnt);
		if (rc != 0) {
			iosplit_set_error(ctx);
			iosplit_child_finish(ctx, c);
		}
	} else {
		/* Write: bdev write done -> child complete (Task 4). */
		if (!success) {
			iosplit_set_error(ctx);
		}
		iosplit_child_finish(ctx, c);
	}
done:
	iosplit_try_complete(ctx);
}

void
iosplit_child_rdma_complete(struct iosplit_ctx *ctx, uint32_t idx, bool success)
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
		/* Write: RDMA READ (pull) done -> submit bdev write (Task 4). */
		if (!success) {
			iosplit_set_error(ctx);
			iosplit_child_finish(ctx, c);
			goto done;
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
done:
	iosplit_try_complete(ctx);
}
```

Add the include needed for `NVMF_REQ_MAX_BUFFERS` — it is declared in `spdk/nvmf_transport.h` (already included). If the macro name differs in this tree, use the value from that header (verify: `grep -n "MAX_BUFFERS\|SPDK_NVMF_MAX_SGL" include/spdk/nvmf_transport.h`).

- [ ] **Step 5: Run the test to verify it passes**

Run: build + run `iosplit_ut`.
Expected: PASS (3 tests).

- [ ] **Step 6: Commit**

```bash
git add lib/nvmf/iosplit.c include/spdk/nvmf_transport.h test/unit/lib/nvmf/iosplit.c/iosplit_ut.c
git commit -m "module/nvmf/iosplit: ctx/child model, start + read pipeline completion gate"
```

---

## Task 3: Write-direction pipeline test

The write path code already exists (added in Task 2's completion callbacks). This task locks it with a dedicated test.

**Files:**
- Test: `test/unit/lib/nvmf/iosplit.c/iosplit_ut.c`

- [ ] **Step 1: Write the failing test for write happy path**

Append to `iosplit_ut.c` (before `main`):

```c
static void
test_write_happy_path(void)
{
	struct spdk_nvmf_request req = {};
	struct iosplit_ctx *ctx;
	uint32_t i;

	mock_reset();
	/* 4 blocks * 512 = 2048 bytes, chunk 2 blocks (1024) -> 2 children. */
	CU_ASSERT(iosplit_set_config(true, 1024, 512) == 0);
	CU_ASSERT(iosplit_start(&req, 2048, 50, 512, false /*write*/, &g_mock_ops, &req) == 0);

	ctx = iosplit_req_get_ctx(&req);
	CU_ASSERT(ctx != NULL);
	/* Write: each child gets a buffer then an RDMA READ (pull); no bdev yet. */
	CU_ASSERT(count_kind(OP_GETBUF) == 2);
	CU_ASSERT(count_kind(OP_RDMA) == 2);
	CU_ASSERT(count_kind(OP_BDEV) == 0);
	/* RDMA was a pull (to_host == false). */
	CU_ASSERT(g_calls[1].kind == OP_RDMA && g_calls[1].flag == false);

	/* Complete each RDMA read -> triggers bdev WRITE. */
	for (i = 0; i < 2; i++) { iosplit_child_rdma_complete(ctx, i, true); }
	CU_ASSERT(count_kind(OP_BDEV) == 2);
	/* bdev op was a write (is_read == false). */
	CU_ASSERT(!g_finished);

	/* Complete each bdev write -> frees buffer, finishes parent. */
	for (i = 0; i < 2; i++) { iosplit_child_bdev_complete(ctx, i, true); }
	CU_ASSERT(count_kind(OP_PUTBUF) == 2);
	CU_ASSERT(g_finished);
	CU_ASSERT(g_finish_sc == SPDK_NVME_SC_SUCCESS);
	CU_ASSERT(iosplit_req_get_ctx(&req) == NULL);

	iosplit_config_cleanup();
}
```

Add `CU_ADD_TEST(suite, test_write_happy_path);` in `main`.

- [ ] **Step 2: Run the test to verify it passes (code already present)**

Run: build + run `iosplit_ut`.
Expected: PASS (4 tests). If it fails, the bug is in the Task 2 write-path branches — fix there.

- [ ] **Step 3: Commit**

```bash
git add test/unit/lib/nvmf/iosplit.c/iosplit_ut.c
git commit -m "test/nvmf/iosplit: lock write-direction pipeline (RDMA-read then bdev-write)"
```

---

## Task 4: Error aggregation test (first error wins, no buffer leak)

**Files:**
- Test: `test/unit/lib/nvmf/iosplit.c/iosplit_ut.c`

- [ ] **Step 1: Write the failing test**

Append to `iosplit_ut.c` (before `main`):

```c
static void
test_read_bdev_error_aggregates(void)
{
	struct spdk_nvmf_request req = {};
	struct iosplit_ctx *ctx;

	mock_reset();
	CU_ASSERT(iosplit_set_config(true, 2048, 1024) == 0);
	CU_ASSERT(iosplit_start(&req, 5120, 100, 512, true, &g_mock_ops, &req) == 0); /* 3 children */
	ctx = iosplit_req_get_ctx(&req);
	CU_ASSERT(ctx != NULL);

	/* Child 1 bdev read fails: no RDMA for it, buffer freed, error recorded. */
	iosplit_child_bdev_complete(ctx, 1, false);
	/* Children 0 and 2 succeed -> RDMA write posted (2 of them). */
	iosplit_child_bdev_complete(ctx, 0, true);
	iosplit_child_bdev_complete(ctx, 2, true);
	CU_ASSERT(count_kind(OP_RDMA) == 2);
	CU_ASSERT(!g_finished);

	iosplit_child_rdma_complete(ctx, 0, true);
	iosplit_child_rdma_complete(ctx, 2, true);
	CU_ASSERT(g_finished);
	/* First error wins -> internal device error. */
	CU_ASSERT(g_finish_sct == SPDK_NVME_SCT_GENERIC);
	CU_ASSERT(g_finish_sc == SPDK_NVME_SC_INTERNAL_DEVICE_ERROR);
	/* Every child freed its buffer exactly once (3 gets, 3 puts). */
	CU_ASSERT(count_kind(OP_GETBUF) == 3);
	CU_ASSERT(count_kind(OP_PUTBUF) == 3);

	iosplit_config_cleanup();
}
```

Add `CU_ADD_TEST(suite, test_read_bdev_error_aggregates);` in `main`.

- [ ] **Step 2: Run the test to verify it passes (code already present)**

Run: build + run `iosplit_ut`.
Expected: PASS (5 tests). The error paths were implemented in Task 2; if it fails, fix `iosplit_set_error` / `iosplit_child_finish` buffer accounting.

- [ ] **Step 3: Commit**

```bash
git add test/unit/lib/nvmf/iosplit.c/iosplit_ut.c
git commit -m "test/nvmf/iosplit: error aggregation (first error wins, no buffer leak)"
```

---

## Task 5: Teardown / drain

**Files:**
- Modify: `lib/nvmf/iosplit.c` (`iosplit_drain` already declared; implement)
- Test: `test/unit/lib/nvmf/iosplit.c/iosplit_ut.c`

- [ ] **Step 1: Write the failing test**

Append to `iosplit_ut.c` (before `main`):

```c
static void
test_drain_no_finish(void)
{
	struct spdk_nvmf_request req = {};
	struct iosplit_ctx *ctx;

	mock_reset();
	CU_ASSERT(iosplit_set_config(true, 2048, 1024) == 0);
	CU_ASSERT(iosplit_start(&req, 5120, 100, 512, true, &g_mock_ops, &req) == 0); /* 3 children */
	ctx = iosplit_req_get_ctx(&req);
	CU_ASSERT(ctx != NULL);

	/* One bdev read already came back and posted its RDMA write. */
	iosplit_child_bdev_complete(ctx, 0, true);
	CU_ASSERT(count_kind(OP_RDMA) == 1);

	/* Teardown begins: stop launching, do not finish parent. */
	iosplit_drain(ctx);

	/* In-flight children drain: their completions just reclaim buffers, never finish_parent. */
	iosplit_child_rdma_complete(ctx, 0, true);	/* child 0 done */
	iosplit_child_bdev_complete(ctx, 1, true);	/* posts RDMA for child 1 */
	iosplit_child_rdma_complete(ctx, 1, true);	/* child 1 done */
	iosplit_child_bdev_complete(ctx, 2, true);
	iosplit_child_rdma_complete(ctx, 2, true);	/* child 2 done -> ctx freed */

	CU_ASSERT(!g_finished);				/* never called finish_parent */
	CU_ASSERT(count_kind(OP_PUTBUF) == 3);		/* all buffers reclaimed */
	CU_ASSERT(iosplit_req_get_ctx(&req) == NULL);	/* ctx freed after last child */

	iosplit_config_cleanup();
}
```

Add `CU_ADD_TEST(suite, test_drain_no_finish);` in `main`.

- [ ] **Step 2: Run the test to verify it fails**

Run: build + run `iosplit_ut`.
Expected: FAIL — `iosplit_drain` not yet defined (link error).

- [ ] **Step 3: Implement `iosplit_drain`**

Append to `lib/nvmf/iosplit.c`:

```c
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
```

- [ ] **Step 4: Run the test to verify it passes**

Run: build + run `iosplit_ut`.
Expected: PASS (6 tests).

- [ ] **Step 5: Commit**

```bash
git add lib/nvmf/iosplit.c test/unit/lib/nvmf/iosplit.c/iosplit_ut.c
git commit -m "module/nvmf/iosplit: teardown/drain (free ctx on last child, no CQE)"
```

---

## Task 6: rdma.c integration — transport_ops impl + marked hooks

This task is integration glue verified by the rxe test (Task 9); there is no unit test for rdma.c. Mirror the qdlimit hook style exactly (marked comments).

**Files:**
- Modify: `lib/nvmf/rdma.c` (include, ops impl, NEED_BUFFER hook, free hook, teardown hooks)

- [ ] **Step 1: Include the header**

In `lib/nvmf/rdma.c`, after the qdlimit include (`:23`), add:

```c
#include "iosplit.h"
```

- [ ] **Step 2: Implement the `iosplit_transport_ops` instance**

Add a new section in `rdma.c` (near the other request helpers, before `nvmf_rdma_request_process`). Implement the five ops against the parent `rdma_req`. The cookie is the `struct spdk_nvmf_rdma_request *`. Each child's bdev IO uses `spdk_bdev_readv_blocks`/`writev_blocks` on the namespace desc + the poll group's io_channel; each RDMA transfer posts one WR built from the parent's parsed host SGL at `offset_bytes`. On completion the bdev/RDMA callbacks call `iosplit_child_bdev_complete` / `iosplit_child_rdma_complete` with `(ctx, idx, success)`.

```c
/* ===== iosplit transport ops (large-IO splitting; see lib/nvmf/iosplit.c) ===== */

struct iosplit_child_cb_arg {
	struct spdk_nvmf_rdma_request	*rdma_req;	/* parent */
	uint32_t			idx;
};

static int
rdma_iosplit_get_chunk_buffer(void *cookie, uint32_t length, struct iovec *iov, int *iovcnt)
{
	struct spdk_nvmf_rdma_request *rdma_req = cookie;
	/* Allocate `length` bytes from the shared data_buf_pool for this chunk. Reuse the
	 * transport buffer-pool helper used by parse_sgl; fill iov/iovcnt. Return 0 / -ENOMEM. */
	/* IMPLEMENT: call the same pool path get_buffers uses, scoped to one chunk. */
	return nvmf_rdma_get_chunk_buffer(rdma_req, length, iov, iovcnt);
}

static void
rdma_iosplit_put_chunk_buffer(void *cookie, struct iovec *iov, int iovcnt)
{
	struct spdk_nvmf_rdma_request *rdma_req = cookie;
	nvmf_rdma_put_chunk_buffer(rdma_req, iov, iovcnt);
}

static int
rdma_iosplit_submit_child_bdev(void *cookie, uint32_t idx, bool is_read,
			       uint64_t offset_blocks, uint32_t num_blocks,
			       struct iovec *iov, int iovcnt)
{
	struct spdk_nvmf_rdma_request *rdma_req = cookie;
	/* Resolve ns desc + io_channel (as ctrlr_bdev does), allocate an iosplit_child_cb_arg with
	 * {rdma_req, idx}, and issue spdk_bdev_readv_blocks/writev_blocks on [offset_blocks,
	 * num_blocks) into iov. The bdev completion cb calls iosplit_child_bdev_complete(ctx, idx,
	 * status == SPDK_BDEV_IO_STATUS_SUCCESS). Return 0 / -errno. */
	return nvmf_rdma_iosplit_submit_bdev(rdma_req, idx, is_read, offset_blocks, num_blocks, iov, iovcnt);
}

static int
rdma_iosplit_post_child_rdma(void *cookie, uint32_t idx, bool to_host,
			     uint64_t offset_bytes, uint32_t length,
			     struct iovec *iov, int iovcnt)
{
	struct spdk_nvmf_rdma_request *rdma_req = cookie;
	/* Build one ibv_send_wr (WRITE if to_host else READ) from a data_wr_pool entry, targeting
	 * the parent's host SGL at base+offset_bytes (same rkey), sg_list from iov. Respect
	 * current_send_depth/max_send_depth (writes) and max_read_depth (reads); queue on the
	 * existing pending queue if over budget. The send completion handler matches by wr_id and
	 * calls iosplit_child_rdma_complete(ctx, idx, success). Return 0 / -errno. */
	return nvmf_rdma_iosplit_post_rdma(rdma_req, idx, to_host, offset_bytes, length, iov, iovcnt);
}

static void
rdma_iosplit_finish_parent(void *cookie, uint16_t sct, uint16_t sc)
{
	struct spdk_nvmf_rdma_request *rdma_req = cookie;
	/* Children already moved all data. Set the parent response, post ONLY the response SEND
	 * (no data WR): mark data already transferred so request_transfer_out skips data. */
	rdma_req->req.rsp->nvme_cpl.status.sct = sct;
	rdma_req->req.rsp->nvme_cpl.status.sc = sc;
	rdma_req->req.iovcnt = 0;		/* no data WR in transfer_out */
	rdma_req->num_outstanding_data_wr = 0;
	rdma_req->state = RDMA_REQUEST_STATE_READY_TO_COMPLETE;
	/* The poll loop drives READY_TO_COMPLETE -> request_transfer_out (response SEND only). */
}

static const struct iosplit_transport_ops g_rdma_iosplit_ops = {
	.get_chunk_buffer	= rdma_iosplit_get_chunk_buffer,
	.put_chunk_buffer	= rdma_iosplit_put_chunk_buffer,
	.submit_child_bdev	= rdma_iosplit_submit_child_bdev,
	.post_child_rdma	= rdma_iosplit_post_child_rdma,
	.finish_parent		= rdma_iosplit_finish_parent,
};
```

> NOTE: the four `nvmf_rdma_*` helpers referenced above (`get_chunk_buffer`, `put_chunk_buffer`, `iosplit_submit_bdev`, `iosplit_post_rdma`) are the only genuinely new RDMA-side code. Implement them adjacent to the existing `nvmf_rdma_request_parse_sgl` / `request_transfer_out` so they share the buffer-pool, `data_wr_pool`, and send-depth helpers. Keep each under ~40 lines; factor common WR setup out of `request_transfer_out` rather than duplicating it.

- [ ] **Step 3: Add the NEED_BUFFER split hook (after the qdlimit admit, before parse_sgl)**

In `nvmf_rdma_request_process`, in `case RDMA_REQUEST_STATE_NEED_BUFFER`, the qdlimit admit hook is at `rdma.c:2086`. Immediately after the qdlimit `break;` block and before `/* Try to get a data buffer */`, insert:

```c
			/* iosplit: split eligible large IOs into independent sub-IOs that each take
			 * their own buffer + bdev IO + RDMA transfer, freeing as they complete. The
			 * parent stays in this in-progress state until iosplit finishes it. */
			if (iosplit_should_split(&rdma_req->req)) {
				uint64_t total_length = rdma_req->req.length;
				uint64_t start_lba = rdma_req->req.cmd->nvme_cmd.cdw10 |
						     ((uint64_t)rdma_req->req.cmd->nvme_cmd.cdw11 << 32);
				uint32_t block_size = nvmf_rdma_req_block_size(rdma_req); /* ns block size */
				bool is_read = (rdma_req->req.xfer == SPDK_NVME_DATA_CONTROLLER_TO_HOST);

				STAILQ_REMOVE_HEAD(&rgroup->group.pending_buf_queue, buf_link);
				if (iosplit_start(&rdma_req->req, total_length, start_lba, block_size,
						  is_read, &g_rdma_iosplit_ops, rdma_req) != 0) {
					/* Allocation failed: fail the command. */
					rdma_req->req.rsp->nvme_cpl.status.sct = SPDK_NVME_SCT_GENERIC;
					rdma_req->req.rsp->nvme_cpl.status.sc = SPDK_NVME_SC_INTERNAL_DEVICE_ERROR;
					rdma_req->req.iovcnt = 0;
					rdma_req->state = RDMA_REQUEST_STATE_READY_TO_COMPLETE;
				}
				break;
			}
```

Add the small helper `nvmf_rdma_req_block_size(rdma_req)` (resolves ns block size from the ctrlr/subsys, like qdlimit's ns resolution in `nvmf_qdlimit_admit`).

- [ ] **Step 4: Add the teardown drain hooks (mirror qdlimit's abort_dequeue sites)**

qdlimit calls `nvmf_qdlimit_abort_dequeue` at `rdma.c:2004` (request abort branch) and `rdma.c:4385` (qpair-error branch). At each of those two sites, also drain any in-progress iosplit parent before the request is force-completed. Immediately before each qdlimit abort_dequeue call, add:

```c
			{
				struct iosplit_ctx *ictx = iosplit_req_get_ctx(&rdma_req->req);
				if (ictx != NULL) {
					iosplit_drain(ictx);
				}
			}
```

(Use the correct `rdma_req` variable name in scope at each site — at `:4385` it iterates a different local; match it.)

- [ ] **Step 5: Build the full target**

Run (on the Linux VM): `cd /Users/warren/GitHub/spdk-RDSA && ./configure --with-rdma && make -j$(nproc)`
Expected: compiles cleanly; no warnings for `iosplit` symbols.

- [ ] **Step 6: Commit**

```bash
git add lib/nvmf/rdma.c
git commit -m "nvmf/rdma: wire iosplit ops + NEED_BUFFER split hook + teardown drain"
```

---

## Task 7: RPC + Python bindings + CLI

**Files:**
- Modify: `lib/nvmf/nvmf_rpc.c` (after qdlimit RPCs, ~`:2620`)
- Modify: `python/spdk/rpc/nvmf.py` (after qdlimit bindings, ~`:623`)
- Modify: `scripts/rpc.py` (after qdlimit subparsers, ~`:2615`)

- [ ] **Step 1: Add the include (if not already present)**

In `lib/nvmf/nvmf_rpc.c`, the qdlimit include is at `:20`. After it, add:

```c
#include "iosplit.h"
```

- [ ] **Step 2: Add the three RPCs**

Append after the `nvmf_qdlimit_get_stats` registration (`nvmf_rpc.c:2620`):

```c
struct rpc_iosplit_set_config {
	bool		enable;
	uint32_t	chunk_size;
	uint32_t	split_threshold;
};

static const struct spdk_json_object_decoder rpc_iosplit_set_config_decoders[] = {
	{"enable", offsetof(struct rpc_iosplit_set_config, enable), spdk_json_decode_bool},
	{"chunk_size", offsetof(struct rpc_iosplit_set_config, chunk_size), spdk_json_decode_uint32, true},
	{"split_threshold", offsetof(struct rpc_iosplit_set_config, split_threshold), spdk_json_decode_uint32, true},
};

static void
rpc_nvmf_iosplit_set_config(struct spdk_jsonrpc_request *request, const struct spdk_json_val *params)
{
	struct rpc_iosplit_set_config req = {
		.chunk_size = IOSPLIT_DEFAULT_CHUNK_SIZE,
		.split_threshold = IOSPLIT_DEFAULT_THRESHOLD,
	};
	int rc;

	if (spdk_json_decode_object(params, rpc_iosplit_set_config_decoders,
				    SPDK_COUNTOF(rpc_iosplit_set_config_decoders), &req)) {
		spdk_jsonrpc_send_error_response(request, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
		return;
	}
	rc = iosplit_set_config(req.enable, req.chunk_size, req.split_threshold);
	if (rc != 0) {
		spdk_jsonrpc_send_error_response(request, rc, spdk_strerror(-rc));
		return;
	}
	spdk_jsonrpc_send_bool_response(request, true);
}
SPDK_RPC_REGISTER("nvmf_iosplit_set_config", rpc_nvmf_iosplit_set_config, SPDK_RPC_RUNTIME)

static void
rpc_nvmf_iosplit_get_config(struct spdk_jsonrpc_request *request, const struct spdk_json_val *params)
{
	struct spdk_json_write_ctx *w;
	bool enable;
	uint32_t chunk_size, threshold;

	if (params != NULL) {
		spdk_jsonrpc_send_error_response(request, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "No parameters expected");
		return;
	}
	iosplit_get_config(&enable, &chunk_size, &threshold);
	w = spdk_jsonrpc_begin_result(request);
	spdk_json_write_object_begin(w);
	spdk_json_write_named_bool(w, "enable", enable);
	spdk_json_write_named_uint32(w, "chunk_size", chunk_size);
	spdk_json_write_named_uint32(w, "split_threshold", threshold);
	spdk_json_write_object_end(w);
	spdk_jsonrpc_end_result(request, w);
}
SPDK_RPC_REGISTER("nvmf_iosplit_get_config", rpc_nvmf_iosplit_get_config, SPDK_RPC_RUNTIME)

static void
rpc_nvmf_iosplit_get_stats(struct spdk_jsonrpc_request *request, const struct spdk_json_val *params)
{
	struct spdk_json_write_ctx *w;
	struct iosplit_stats stats;

	if (params != NULL) {
		spdk_jsonrpc_send_error_response(request, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "No parameters expected");
		return;
	}
	iosplit_get_stats(&stats);
	w = spdk_jsonrpc_begin_result(request);
	spdk_json_write_object_begin(w);
	spdk_json_write_named_uint64(w, "commands_split", stats.commands_split);
	spdk_json_write_named_uint64(w, "sub_ios_issued", stats.sub_ios_issued);
	spdk_json_write_object_end(w);
	spdk_jsonrpc_end_result(request, w);
}
SPDK_RPC_REGISTER("nvmf_iosplit_get_stats", rpc_nvmf_iosplit_get_stats, SPDK_RPC_RUNTIME)
```

- [ ] **Step 3: Add Python bindings**

Append after `nvmf_qdlimit_get_stats` (`python/spdk/rpc/nvmf.py:623`):

```python
def nvmf_iosplit_set_config(client, enable, chunk_size=None, split_threshold=None):
    """Configure NVMe-oF/RDMA large-IO splitting (global)."""
    params = {'enable': enable}
    if chunk_size is not None:
        params['chunk_size'] = chunk_size
    if split_threshold is not None:
        params['split_threshold'] = split_threshold
    return client.call('nvmf_iosplit_set_config', params)


def nvmf_iosplit_get_config(client):
    """Get the current iosplit config (enable, chunk_size, split_threshold)."""
    return client.call('nvmf_iosplit_get_config')


def nvmf_iosplit_get_stats(client):
    """Get iosplit stats (commands_split, sub_ios_issued)."""
    return client.call('nvmf_iosplit_get_stats')
```

- [ ] **Step 4: Add CLI subparsers**

Append after the `nvmf_qdlimit_get_stats` subparser (`scripts/rpc.py:2615`):

```python
    def nvmf_iosplit_set_config(args):
        print_dict(rpc.nvmf.nvmf_iosplit_set_config(args.client, enable=args.enable,
                                                    chunk_size=args.chunk_size,
                                                    split_threshold=args.split_threshold))

    p = subparsers.add_parser('nvmf_iosplit_set_config',
                              help='Configure NVMe-oF/RDMA large-IO splitting')
    p.add_argument('-e', '--enable', dest='enable', action='store_true', help='Enable splitting')
    p.add_argument('-d', '--disable', dest='enable', action='store_false', help='Disable splitting')
    p.set_defaults(enable=True)
    p.add_argument('-c', '--chunk-size', type=int, default=None, help='Chunk size in bytes')
    p.add_argument('-t', '--split-threshold', type=int, default=None, help='Split threshold in bytes')
    p.set_defaults(func=nvmf_iosplit_set_config)

    def nvmf_iosplit_get_config(args):
        print_dict(rpc.nvmf.nvmf_iosplit_get_config(args.client))

    p = subparsers.add_parser('nvmf_iosplit_get_config', help='Get iosplit config')
    p.set_defaults(func=nvmf_iosplit_get_config)

    def nvmf_iosplit_get_stats(args):
        print_dict(rpc.nvmf.nvmf_iosplit_get_stats(args.client))

    p = subparsers.add_parser('nvmf_iosplit_get_stats', help='Get iosplit stats')
    p.set_defaults(func=nvmf_iosplit_get_stats)
```

- [ ] **Step 5: Build + smoke-test the RPC**

Run (Linux VM): `make -j$(nproc)`, start `nvmf_tgt`, then:
```bash
scripts/rpc.py nvmf_iosplit_set_config -e -c 16384 -t 32768
scripts/rpc.py nvmf_iosplit_get_config
```
Expected: `get_config` prints `{"enable": true, "chunk_size": 16384, "split_threshold": 32768}`.

- [ ] **Step 6: Commit**

```bash
git add lib/nvmf/nvmf_rpc.c python/spdk/rpc/nvmf.py scripts/rpc.py
git commit -m "nvmf/iosplit: add set_config/get_config/get_stats RPC, Python bindings and CLI"
```

---

## Task 8: rxe (soft-RoCE) integration test — data integrity + split stats

**Files:**
- Create: `test/nvmf/target/iosplit.sh`

- [ ] **Step 1: Write the integration test script**

Create `test/nvmf/target/iosplit.sh` (model it on `test/nvmf/target/qdlimit.sh`):

```bash
#!/usr/bin/env bash
#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (C) 2026 Intel Corporation
#  All rights reserved.

testdir=$(readlink -f "$(dirname "$0")")
rootdir=$(readlink -f "$testdir/../../..")
source "$rootdir/test/common/autotest_common.sh"
source "$rootdir/test/nvmf/common.sh"

rpc_py="$rootdir/scripts/rpc.py"

nvmftestinit
nvmfappstart -m 0x2

# Backing store: a malloc bdev (data-integrity check end-to-end).
$rpc_py nvmf_create_transport $NVMF_TRANSPORT_OPTS
$rpc_py bdev_malloc_create 64 512 -b Malloc0
$rpc_py nvmf_create_subsystem nqn.2016-06.io.spdk:cnode1 -a -s SPDK00000000000001
$rpc_py nvmf_subsystem_add_ns nqn.2016-06.io.spdk:cnode1 Malloc0
$rpc_py nvmf_subsystem_add_listener nqn.2016-06.io.spdk:cnode1 \
	-t $TEST_TRANSPORT -a $NVMF_FIRST_TARGET_IP -s $NVMF_PORT

# Enable splitting with a small chunk so a modest IO splits into several sub-IOs.
$rpc_py nvmf_iosplit_set_config -e -c 16384 -t 32768
config=$($rpc_py nvmf_iosplit_get_config)
echo "$config" | grep -q '"enable": true'

# Connect initiator.
nvme connect -t $TEST_TRANSPORT -n nqn.2016-06.io.spdk:cnode1 \
	-a $NVMF_FIRST_TARGET_IP -s $NVMF_PORT
waitforserial "SPDK00000000000001"
nvme_dev=$(get_nvme_devname "SPDK00000000000001")

# Data integrity: write a 256 KiB pattern (> threshold, splits) and read it back.
dd if=/dev/urandom of=/tmp/iosplit_in bs=1024 count=256
dd if=/tmp/iosplit_in of="$nvme_dev" bs=1024 count=256 oflag=direct
dd if="$nvme_dev" of=/tmp/iosplit_out bs=1024 count=256 iflag=direct
cmp /tmp/iosplit_in /tmp/iosplit_out

# Stats: at least one command was split and sub-IOs were issued.
stats=$($rpc_py nvmf_iosplit_get_stats)
echo "$stats"
split_count=$(echo "$stats" | grep -o '"commands_split": [0-9]*' | awk '{print $2}')
sub_count=$(echo "$stats" | grep -o '"sub_ios_issued": [0-9]*' | awk '{print $2}')
[ "${split_count:-0}" -ge 1 ]
[ "${sub_count:-0}" -ge "${split_count:-0}" ]

# Fallback: tiny IO below threshold must NOT split (commands_split unchanged).
before=$split_count
dd if=/dev/zero of="$nvme_dev" bs=512 count=1 oflag=direct
stats2=$($rpc_py nvmf_iosplit_get_stats)
after=$(echo "$stats2" | grep -o '"commands_split": [0-9]*' | awk '{print $2}')
[ "${after:-0}" -eq "${before:-0}" ]

nvme disconnect -n nqn.2016-06.io.spdk:cnode1 || true
rm -f /tmp/iosplit_in /tmp/iosplit_out
$rpc_py nvmf_delete_subsystem nqn.2016-06.io.spdk:cnode1
trap - SIGINT SIGTERM EXIT
nvmftestfini
```

(If `get_nvme_devname` / `waitforserial` helper names differ in this tree, copy the exact connect/device-resolution idiom from `test/nvmf/target/qdlimit.sh`.)

- [ ] **Step 2: Make it executable and run it (Linux VM with rxe)**

Run:
```bash
chmod +x test/nvmf/target/iosplit.sh
TEST_TRANSPORT=rdma ./test/nvmf/target/iosplit.sh
```
Expected: `cmp` succeeds (byte-identical), stats show `commands_split >= 1`, sub-threshold IO does not increment the split count. Exit 0.

- [ ] **Step 3: Commit**

```bash
git add test/nvmf/target/iosplit.sh
git commit -m "test/nvmf/iosplit: rxe integration — data integrity + split stats + fallback"
```

---

## Self-Review (completed during plan authoring)

**Spec coverage:**
- §1–§2 goal/scope → Tasks 1–6 (split + pipeline, no window), Task 6 RDMA-only wiring. ✓
- §3 verified RDMA path facts → Task 6 reuses one rdma_request + data_wr_pool. ✓
- §4 architecture / transport_ops seam → Task 1 header, Task 6 ops impl. ✓
- §5 data structures → Task 2 ctx/child. ✓
- §6 eligibility → Task 1 `iosplit_should_split` (DIF/fused/ICD exclusion noted; length+opcode gate implemented; metadata/fused exclusion to be enforced in the should_split body — see note below). ✓
- §7 per-direction op table → Task 2 (read) + Task 3 (write). ✓
- §8 rdma.c hooks → Task 6. ✓
- §9 send budget / no window → Task 6 ops respect send/read depth; no window by design. ✓
- §10 teardown drain → Task 5 + Task 6 hooks. ✓
- §11 config/RPC → Task 1 config + Task 7 RPC/py/CLI. ✓
- §12 error handling → Task 4. ✓
- §13 ordering vs qdlimit → Task 6 hook placed AFTER the qdlimit admit at rdma.c:2086. ✓
- §14 testing → Tasks 1–5 unit, Task 8 integration. ✓

**Gap fix (fused/DIF/ICD exclusion):** `iosplit_should_split` in Task 1 gates on opcode + length only. Before merge, extend its body to also return false when `req->cmd->nvme_cmd.fuse != 0`, when the namespace has metadata/DIF enabled, and when the command carries in-capsule data. These checks need ns/transport fields available in `rdma.c`; if they are not reachable from the generic `req` in `iosplit.c`, perform them in the Task 6 NEED_BUFFER hook *before* calling `iosplit_should_split` (an extra `if (... ) goto native_path;`). Implement whichever keeps `iosplit.c` free of RDMA types.

**Placeholder scan:** The four `nvmf_rdma_*` helper bodies in Task 6 Step 2 are intentionally described, not coded, because they depend on internal rdma.c buffer-pool / WR-build statics that must be factored from `request_transfer_out` during implementation — this is flagged explicitly, not a silent TODO. All module + test + RPC code is complete.

**Type consistency:** `iosplit_ctx`, `iosplit_child`, the five ops signatures, `iosplit_start`/`iosplit_child_bdev_complete`/`iosplit_child_rdma_complete`/`iosplit_drain`/`iosplit_req_get_ctx`, and the config/stats API are identical across header (Task 1), implementation (Tasks 2/5), tests (Tasks 2–5), and RDMA glue (Task 6). ✓

---

## Execution Handoff

**Plan complete and saved to `docs/superpowers/plans/2026-06-18-iosplit-nvmf-rdma.md`.**
