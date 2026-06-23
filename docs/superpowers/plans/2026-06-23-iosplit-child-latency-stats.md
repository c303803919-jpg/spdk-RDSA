# iosplit per-child latency statistics — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Measure average/min/max latency of iosplit child IOs (buffer-alloc → buffer-free), tracked separately for read and write, gated by an independent runtime toggle and read over RPC.

**Architecture:** Add a `latency_enable` config flag, snapshotted per-command into the ctx. Stamp `spdk_get_ticks()` when a child's chunk buffer is allocated and again when it is released, folding the raw-tick delta into a per-direction `{count, sum, min, max}` accumulator in the existing global stats. The module stores raw ticks only; the RPC layer converts ticks→microseconds via `spdk_get_ticks_hz()`.

**Tech Stack:** C (SPDK NVMe-oF/RDMA target), SPDK CUnit unit tests, Python RPC bindings + `scripts/rpc.py` CLI.

## Global Constraints

- License header on every file: `SPDX-License-Identifier: BSD-3-Clause` (already present in all files touched).
- Reported latency unit: **microseconds**, integer `uint64`. Conversion happens only in the RPC layer using `spdk_get_ticks_hz()`; the module stores raw TSC ticks.
- The `latency_enable` flag is **independent** of the split `enable` flag and defaults to **false**.
- `iosplit_set_config` validation is unchanged: zero `chunk_size` or `split_threshold` → `-EINVAL`.
- Latency accumulation is **non-atomic**, matching the existing `iosplit_stats` counters — do not add new locking.
- `min`/`max`/`avg` are reported as `0` for a direction whose `count == 0`.
- Spec: `docs/superpowers/specs/2026-06-23-iosplit-child-latency-stats-design.md`.

---

### Task 1: Core module — config flag, per-direction latency accumulator, timing hooks

**Files:**
- Modify: `lib/nvmf/iosplit.h` (config signatures, `struct iosplit_lat`, `struct iosplit_stats`)
- Modify: `lib/nvmf/iosplit.c` (config field, ctx snapshot, `start_tsc`, fold helper, timing in start/finish)
- Test: `test/unit/lib/nvmf/iosplit.c/iosplit_ut.c` (fix existing 3-arg calls; add 4 latency tests + mock getbuf-fail hook)

**Interfaces:**
- Produces:
  - `int iosplit_set_config(bool enable, uint32_t chunk_size, uint32_t split_threshold, bool latency_enable)`
  - `void iosplit_get_config(bool *enable, uint32_t *chunk_size, uint32_t *split_threshold, bool *latency_enable)` (each pointer NULL-tolerant)
  - `struct iosplit_lat { uint64_t count; uint64_t sum_tsc; uint64_t min_tsc; uint64_t max_tsc; }`
  - `struct iosplit_stats` gains `struct iosplit_lat read_lat; struct iosplit_lat write_lat;`
- Consumes: existing `struct iosplit_transport_ops`, `iosplit_child_*_complete`, `iosplit_get_stats`, `iosplit_config_cleanup` (unchanged signatures).

- [ ] **Step 1: Extend the header**

In `lib/nvmf/iosplit.h`, change the two config prototypes (currently lines 52-53):

```c
int  iosplit_set_config(bool enable, uint32_t chunk_size, uint32_t split_threshold,
			bool latency_enable);
void iosplit_get_config(bool *enable, uint32_t *chunk_size, uint32_t *split_threshold,
			bool *latency_enable);
```

Replace the `struct iosplit_stats { ... }` block (currently lines 56-61) with:

```c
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
```

- [ ] **Step 2: Write failing unit tests**

In `test/unit/lib/nvmf/iosplit.c/iosplit_ut.c`:

(a) Add a getbuf-failure hook to the mock. Replace the globals block (currently lines 67-72) and `mock_reset` (74-81) and `mock_getbuf` (83-91) with:

```c
static struct mock_call g_calls[64];
static int g_ncalls;
static int g_fail_op_idx = -1;	/* idx whose submit/post returns failure; -1 = none */
static int g_getbuf_fail_on_call = -1;	/* getbuf call ordinal that returns -ENOMEM; -1 = none */
static int g_getbuf_calls;	/* getbuf invocation counter (no idx is passed to getbuf) */
static uint16_t g_finish_sct, g_finish_sc;
static bool g_finished;
static bool g_drained;

static void mock_reset(void)
{
	g_ncalls = 0;
	g_fail_op_idx = -1;
	g_getbuf_fail_on_call = -1;
	g_getbuf_calls = 0;
	g_finished = false;
	g_drained = false;
	g_finish_sct = g_finish_sc = 0xffff;
}

static int mock_getbuf(void *cookie, uint32_t length, struct iovec *iov, int *iovcnt,
		       void **buffers)
{
	g_calls[g_ncalls++] = (struct mock_call){.kind = OP_GETBUF, .len = length};
	if (g_getbuf_calls++ == g_getbuf_fail_on_call) {
		return -ENOMEM;
	}
	iov[0].iov_base = (void *)0x1000;
	iov[0].iov_len = length;
	*iovcnt = 1;
	return 0;
}
```

(b) Update `test_config_set_get` to cover `latency_enable`. Replace the body (currently lines 13-35) with:

```c
	bool en = true, lat = true;
	uint32_t cs = 0, th = 0;

	/* Defaults: disabled, 16 KiB / 32 KiB, latency off. */
	iosplit_get_config(&en, &cs, &th, &lat);
	CU_ASSERT(en == false);
	CU_ASSERT(cs == IOSPLIT_DEFAULT_CHUNK_SIZE);
	CU_ASSERT(th == IOSPLIT_DEFAULT_THRESHOLD);
	CU_ASSERT(lat == false);

	/* Set and read back, latency on. */
	CU_ASSERT(iosplit_set_config(true, 8192, 16384, true) == 0);
	iosplit_get_config(&en, &cs, &th, &lat);
	CU_ASSERT(en == true);
	CU_ASSERT(cs == 8192);
	CU_ASSERT(th == 16384);
	CU_ASSERT(lat == true);

	/* latency_enable is independent of enable. */
	CU_ASSERT(iosplit_set_config(false, 8192, 16384, true) == 0);
	iosplit_get_config(&en, NULL, NULL, &lat);
	CU_ASSERT(en == false);
	CU_ASSERT(lat == true);

	/* Zero chunk/threshold rejected. */
	CU_ASSERT(iosplit_set_config(true, 0, 16384, false) == -EINVAL);
	CU_ASSERT(iosplit_set_config(true, 8192, 0, false) == -EINVAL);

	iosplit_config_cleanup();
	iosplit_get_config(&en, NULL, NULL, &lat);
	CU_ASSERT(en == false);
	CU_ASSERT(lat == false);
```

(c) Update the remaining existing 3-arg `iosplit_set_config(...)` calls to add a 4th `false` argument. These are at (original line numbers) 144, 180, 215, 248, 288:

```c
	CU_ASSERT(iosplit_set_config(true, 2048, 1024, false) == 0);   /* test_read_happy_path */
	CU_ASSERT(iosplit_set_config(true, 1024, 512, false) == 0);    /* test_write_happy_path */
	CU_ASSERT(iosplit_set_config(true, 2048, 1024, false) == 0);   /* test_read_bdev_error_aggregates */
	CU_ASSERT(iosplit_set_config(true, 2048, 1024, false) == 0);   /* test_drain_no_finish */
	CU_ASSERT(iosplit_set_config(true, 2048, 1024, false) == 0);   /* test_stats_completion_counters */
```

(d) Add four new tests immediately before `int main(...)` (original line 314):

```c
/* spdk_get_ticks_hz() is 1000000 in test_env (1 tick == 1 us), so a tick delta equals the
 * reported microsecond latency. We script spdk_get_ticks via MOCK_SET: one value while the
 * children's buffers are allocated (start_tsc), then a distinct value before each child's final
 * completion so per-child deltas differ and exercise min/max. */
static void
test_latency_read(void)
{
	struct spdk_nvmf_request req = {};
	struct iosplit_ctx *ctx;
	struct iosplit_stats st;
	uint32_t i;

	mock_reset();
	iosplit_config_cleanup();
	CU_ASSERT(iosplit_set_config(true, 2048, 1024, true /*latency*/) == 0);

	MOCK_SET(spdk_get_ticks, 1000);	/* start_tsc for all children */
	CU_ASSERT(iosplit_start(&req, 5120, 100, 512, true /*read*/, &g_mock_ops, &req) == 0); /* 3 children */
	ctx = iosplit_req_get_ctx(&req);
	CU_ASSERT(ctx != NULL);

	for (i = 0; i < 3; i++) { iosplit_child_bdev_complete(ctx, i, true); }	/* posts RDMA, no finish */

	/* Read children finish on rdma complete; deltas 500, 700, 600. */
	MOCK_SET(spdk_get_ticks, 1500); iosplit_child_rdma_complete(ctx, 0, true);
	MOCK_SET(spdk_get_ticks, 1700); iosplit_child_rdma_complete(ctx, 1, true);
	MOCK_SET(spdk_get_ticks, 1600); iosplit_child_rdma_complete(ctx, 2, true);

	iosplit_get_stats(&st);
	CU_ASSERT(st.read_lat.count == 3);
	CU_ASSERT(st.read_lat.sum_tsc == 1800);
	CU_ASSERT(st.read_lat.min_tsc == 500);
	CU_ASSERT(st.read_lat.max_tsc == 700);
	CU_ASSERT(st.write_lat.count == 0);

	MOCK_CLEAR(spdk_get_ticks);
	iosplit_config_cleanup();
}

static void
test_latency_write(void)
{
	struct spdk_nvmf_request req = {};
	struct iosplit_ctx *ctx;
	struct iosplit_stats st;
	uint32_t i;

	mock_reset();
	iosplit_config_cleanup();
	CU_ASSERT(iosplit_set_config(true, 1024, 512, true /*latency*/) == 0);

	MOCK_SET(spdk_get_ticks, 2000);	/* start_tsc for all children */
	CU_ASSERT(iosplit_start(&req, 2048, 50, 512, false /*write*/, &g_mock_ops, &req) == 0); /* 2 children */
	ctx = iosplit_req_get_ctx(&req);
	CU_ASSERT(ctx != NULL);

	for (i = 0; i < 2; i++) { iosplit_child_rdma_complete(ctx, i, true); }	/* posts bdev write, no finish */

	/* Write children finish on bdev complete; deltas 300, 800. */
	MOCK_SET(spdk_get_ticks, 2300); iosplit_child_bdev_complete(ctx, 0, true);
	MOCK_SET(spdk_get_ticks, 2800); iosplit_child_bdev_complete(ctx, 1, true);

	iosplit_get_stats(&st);
	CU_ASSERT(st.write_lat.count == 2);
	CU_ASSERT(st.write_lat.sum_tsc == 1100);
	CU_ASSERT(st.write_lat.min_tsc == 300);
	CU_ASSERT(st.write_lat.max_tsc == 800);
	CU_ASSERT(st.read_lat.count == 0);

	MOCK_CLEAR(spdk_get_ticks);
	iosplit_config_cleanup();
}

static void
test_latency_disabled(void)
{
	struct spdk_nvmf_request req = {};
	struct iosplit_ctx *ctx;
	struct iosplit_stats st;
	uint32_t i;

	mock_reset();
	iosplit_config_cleanup();
	CU_ASSERT(iosplit_set_config(true, 2048, 1024, false /*latency OFF*/) == 0);

	MOCK_SET(spdk_get_ticks, 1000);
	CU_ASSERT(iosplit_start(&req, 5120, 100, 512, true /*read*/, &g_mock_ops, &req) == 0); /* 3 children */
	ctx = iosplit_req_get_ctx(&req);
	for (i = 0; i < 3; i++) { iosplit_child_bdev_complete(ctx, i, true); }
	MOCK_SET(spdk_get_ticks, 5000);
	for (i = 0; i < 3; i++) { iosplit_child_rdma_complete(ctx, i, true); }

	iosplit_get_stats(&st);
	CU_ASSERT(st.read_lat.count == 0);
	CU_ASSERT(st.write_lat.count == 0);

	MOCK_CLEAR(spdk_get_ticks);
	iosplit_config_cleanup();
}

static void
test_latency_excludes_alloc_failure(void)
{
	struct spdk_nvmf_request req = {};
	struct iosplit_ctx *ctx;
	struct iosplit_stats st;

	mock_reset();
	iosplit_config_cleanup();
	CU_ASSERT(iosplit_set_config(true, 2048, 1024, true /*latency*/) == 0);

	g_getbuf_fail_on_call = 1;	/* child 1's buffer allocation fails -> never timed */
	MOCK_SET(spdk_get_ticks, 1000);
	CU_ASSERT(iosplit_start(&req, 5120, 100, 512, true /*read*/, &g_mock_ops, &req) == 0); /* 3 children */
	ctx = iosplit_req_get_ctx(&req);
	CU_ASSERT(ctx != NULL);

	/* Children 0 and 2 got buffers and a bdev read; child 1 failed alloc and is already DONE. */
	iosplit_child_bdev_complete(ctx, 0, true);
	iosplit_child_bdev_complete(ctx, 2, true);
	MOCK_SET(spdk_get_ticks, 1400);
	iosplit_child_rdma_complete(ctx, 0, true);
	iosplit_child_rdma_complete(ctx, 2, true);

	iosplit_get_stats(&st);
	CU_ASSERT(st.read_lat.count == 2);	/* only buffer-holding children timed */
	CU_ASSERT(st.read_lat.min_tsc == 400 && st.read_lat.max_tsc == 400);

	MOCK_CLEAR(spdk_get_ticks);
	iosplit_config_cleanup();
}
```

Register them in `main` (add after the `test_stats_completion_counters` line, original 330):

```c
	CU_ADD_TEST(suite, test_latency_read);
	CU_ADD_TEST(suite, test_latency_write);
	CU_ADD_TEST(suite, test_latency_disabled);
	CU_ADD_TEST(suite, test_latency_excludes_alloc_failure);
```

- [ ] **Step 3: Run the unit test to verify it fails**

Run: `make -C test/unit/lib/nvmf/iosplit.c 2>&1 | tail -20`
Expected: compile failure — `iosplit_set_config`/`iosplit_get_config` called with 4 args but declared/defined with 3, and `struct iosplit_stats` has no member `read_lat`. (This is the C "red".)

- [ ] **Step 4: Implement the module changes**

In `lib/nvmf/iosplit.c`:

(a) Add the env include near the top (after `#include "spdk/util.h"`, line 9):

```c
#include "spdk/env.h"		/* spdk_get_ticks */
```

(b) Add `latency_enable` to the config struct + initialiser (replace lines 14-22):

```c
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
```

(c) Update `iosplit_set_config` (replace lines 27-39):

```c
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
```

(d) Update `iosplit_get_config` (replace lines 41-49):

```c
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
```

(e) In `iosplit_config_cleanup` (lines 51-60), reset the new flag — add inside the lock, after `split_threshold` reset:

```c
	g_iosplit_cfg.latency_enable = false;
```

(The existing `memset(&g_iosplit_stats, 0, ...)` already zeroes `read_lat`/`write_lat`.)

(f) Update the two internal `iosplit_get_config` callers to pass a 4th `NULL`:
- `iosplit_should_split` (line 105): `iosplit_get_config(&enable, NULL, &threshold, NULL);`
- `iosplit_start` (line 269): leave the chunk read but also capture latency — see step (i).

(g) Add `latency_enabled` to `struct iosplit_ctx` (after `bool is_read;`, line 154):

```c
	bool				latency_enabled;	/* snapshot of cfg at split start */
```

(h) Add `start_tsc` to `struct iosplit_child` (after `bool buf_held;`, line 147):

```c
	uint64_t			start_tsc;	/* TSC at get_chunk_buffer success; 0 if untimed */
```

(i) Add the fold helper just above `iosplit_child_finish` (before line 173):

```c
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
```

(j) Record latency in `iosplit_child_finish` (replace lines 173-184):

```c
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
```

(k) Stamp `start_tsc` in `iosplit_child_start` — after `c->buf_held = true;` (line 242):

```c
	if (ctx->latency_enabled) {
		c->start_tsc = spdk_get_ticks();
	}
```

(l) Snapshot the flag in `iosplit_start`. Change the config read (line 269) and set the ctx field after `ctx->is_read = is_read;` (line 292). Replace line 269:

```c
	bool latency_enabled = false;

	iosplit_get_config(NULL, &chunk_size, NULL, &latency_enabled);
```

And after `ctx->is_read = is_read;`:

```c
	ctx->latency_enabled = latency_enabled;
```

(Declare `latency_enabled` with the other locals at the top of `iosplit_start` if your compiler rejects the mid-block declaration; SPDK builds with `-std=gnu11`, so a declaration at first use is fine.)

- [ ] **Step 5: Run the unit test to verify it passes**

Run: `make -C test/unit/lib/nvmf/iosplit.c && ./test/unit/lib/nvmf/iosplit.c/iosplit_ut`
Expected: PASS — all tests including `test_latency_read`, `test_latency_write`, `test_latency_disabled`, `test_latency_excludes_alloc_failure`. `Run Summary` shows 0 failures.

- [ ] **Step 6: Commit**

```bash
git add lib/nvmf/iosplit.h lib/nvmf/iosplit.c test/unit/lib/nvmf/iosplit.c/iosplit_ut.c
git commit -m "nvmf/iosplit: add per-child latency stats (avg/min/max, read/write)

Co-Authored-By: Claude Opus 4.8 <noreply@anthropic.com>"
```

---

### Task 2: Propagate the config-signature change to rdma.c and cross-module stubs

**Files:**
- Modify: `lib/nvmf/rdma.c:2453` (real `iosplit_get_config` caller)
- Modify: `test/unit/lib/nvmf/transport.c/transport_ut.c:114` (`DEFINE_STUB_V`)
- Modify: `test/unit/lib/nvmf/rdma.c/rdma_ut.c:76` (`DEFINE_STUB_V`)

**Interfaces:**
- Consumes: `iosplit_get_config(bool*, uint32_t*, uint32_t*, bool*)` from Task 1.
- Produces: nothing new; restores the tree to a buildable state under the new signature.

- [ ] **Step 1: Run the dependent unit tests to verify they now fail to build**

Run: `make -C test/unit/lib/nvmf/rdma.c 2>&1 | tail -15`
Expected: build failure — the `DEFINE_STUB_V(iosplit_get_config, ...)` macro expands to a 3-arg definition that conflicts with the new 4-arg prototype in `iosplit.h`.

- [ ] **Step 2: Update the real caller in rdma.c**

In `lib/nvmf/rdma.c`, line 2453, add the 4th argument:

```c
				iosplit_get_config(NULL, &cfg_chunk, NULL, NULL);
```

- [ ] **Step 3: Update the two stubs**

In `test/unit/lib/nvmf/transport.c/transport_ut.c` (lines 113-114) and `test/unit/lib/nvmf/rdma.c/rdma_ut.c` (lines 75-76), change each `DEFINE_STUB_V(iosplit_get_config, ...)` to:

```c
DEFINE_STUB_V(iosplit_get_config,
	      (bool *enable, uint32_t *chunk_size, uint32_t *split_threshold, bool *latency_enable));
```

- [ ] **Step 4: Build the affected unit tests + the nvmf lib to verify they pass**

Run: `make -C test/unit/lib/nvmf/rdma.c && make -C test/unit/lib/nvmf/transport.c && make -C lib/nvmf 2>&1 | tail -15`
Expected: all build with exit 0; `rdma_ut`/`transport_ut` link. No `iosplit_get_config` arity errors.

- [ ] **Step 5: Commit**

```bash
git add lib/nvmf/rdma.c test/unit/lib/nvmf/transport.c/transport_ut.c test/unit/lib/nvmf/rdma.c/rdma_ut.c
git commit -m "nvmf/iosplit: thread latency_enable through get_config callers and stubs

Co-Authored-By: Claude Opus 4.8 <noreply@anthropic.com>"
```

---

### Task 3: RPC handlers — set_config/get_config/get_stats

**Files:**
- Modify: `lib/nvmf/nvmf_rpc.c` (set_config struct+decoder+handler ~2623-2662; get_config handler ~2665-2687; get_stats handler ~2689-2712)

**Interfaces:**
- Consumes: `iosplit_set_config(bool,uint32_t,uint32_t,bool)`, `iosplit_get_config(...,bool*)`, `struct iosplit_lat`, `iosplit_stats.{read_lat,write_lat}` from Task 1; `spdk_get_ticks_hz()`.
- Produces RPC fields: `latency_enable` (set/get_config); `{read,write}_latency_count`, `{read,write}_latency_us_{avg,min,max}` (get_stats).

- [ ] **Step 1: Ensure the env header is available**

Confirm `lib/nvmf/nvmf_rpc.c` can see `spdk_get_ticks_hz` (declared in `spdk/env.h`). If `#include "spdk/env.h"` is not already present among the includes at the top of the file, add it.

Run: `grep -n 'spdk/env.h' lib/nvmf/nvmf_rpc.c`
Expected: a match (add the include if there is none).

- [ ] **Step 2: Add latency_enable to the set_config struct + decoder**

In `lib/nvmf/nvmf_rpc.c`, extend `struct rpc_iosplit_set_config` (line 2623) with a `bool latency_enable;` member, and add a decoder entry to `rpc_iosplit_set_config_decoders` (after the `split_threshold` entry, line 2632):

```c
	{"latency_enable", offsetof(struct rpc_iosplit_set_config, latency_enable), spdk_json_decode_bool, true},
```

- [ ] **Step 3: Preserve + pass latency_enable in the set_config handler**

In `rpc_nvmf_iosplit_set_config`, the pre-read (line 2644) currently is
`iosplit_get_config(NULL, &req.chunk_size, &req.split_threshold);`. Change it to also pre-read the current latency flag so an omitted field is preserved, and pass it to `iosplit_set_config`:

```c
	iosplit_get_config(NULL, &req.chunk_size, &req.split_threshold, &req.latency_enable);
```

```c
	rc = iosplit_set_config(req.enable, req.chunk_size, req.split_threshold, req.latency_enable);
```

- [ ] **Step 4: Emit latency_enable from get_config**

In `rpc_nvmf_iosplit_get_config`, declare `bool latency_enable;`, pass it to the read (line 2677 → `iosplit_get_config(&enable, &chunk_size, &split_threshold, &latency_enable);`), and add to the JSON object:

```c
	spdk_json_write_named_bool(w, "latency_enable", latency_enable);
```

- [ ] **Step 5: Emit latency metrics from get_stats**

In `rpc_nvmf_iosplit_get_stats`, after `iosplit_get_stats(&stats);` (line 2701), compute microsecond values and emit them alongside the existing four counters. Replace the JSON-writing block (lines 2703-2710) with:

```c
	uint64_t hz = spdk_get_ticks_hz();
	if (hz == 0) { hz = 1; }	/* guard divide-by-zero before env init */

	uint64_t r_avg = stats.read_lat.count ? (stats.read_lat.sum_tsc / stats.read_lat.count) * 1000000 / hz : 0;
	uint64_t r_min = stats.read_lat.count ? stats.read_lat.min_tsc * 1000000 / hz : 0;
	uint64_t r_max = stats.read_lat.count ? stats.read_lat.max_tsc * 1000000 / hz : 0;
	uint64_t w_avg = stats.write_lat.count ? (stats.write_lat.sum_tsc / stats.write_lat.count) * 1000000 / hz : 0;
	uint64_t w_min = stats.write_lat.count ? stats.write_lat.min_tsc * 1000000 / hz : 0;
	uint64_t w_max = stats.write_lat.count ? stats.write_lat.max_tsc * 1000000 / hz : 0;

	w = spdk_jsonrpc_begin_result(request);
	spdk_json_write_object_begin(w);
	spdk_json_write_named_uint64(w, "commands_split", stats.commands_split);
	spdk_json_write_named_uint64(w, "sub_ios_issued", stats.sub_ios_issued);
	spdk_json_write_named_uint64(w, "sub_ios_completed", stats.sub_ios_completed);
	spdk_json_write_named_uint64(w, "commands_completed", stats.commands_completed);
	spdk_json_write_named_uint64(w, "read_latency_count", stats.read_lat.count);
	spdk_json_write_named_uint64(w, "read_latency_us_avg", r_avg);
	spdk_json_write_named_uint64(w, "read_latency_us_min", r_min);
	spdk_json_write_named_uint64(w, "read_latency_us_max", r_max);
	spdk_json_write_named_uint64(w, "write_latency_count", stats.write_lat.count);
	spdk_json_write_named_uint64(w, "write_latency_us_avg", w_avg);
	spdk_json_write_named_uint64(w, "write_latency_us_min", w_min);
	spdk_json_write_named_uint64(w, "write_latency_us_max", w_max);
	spdk_json_write_object_end(w);
	spdk_jsonrpc_end_result(request, w);
```

- [ ] **Step 6: Build the nvmf lib to verify it compiles**

Run: `make -C lib/nvmf 2>&1 | tail -15`
Expected: exit 0, no errors in `nvmf_rpc.c`.

- [ ] **Step 7: Commit**

```bash
git add lib/nvmf/nvmf_rpc.c
git commit -m "nvmf/iosplit: expose latency_enable + per-direction latency over RPC

Co-Authored-By: Claude Opus 4.8 <noreply@anthropic.com>"
```

---

### Task 4: Python binding + CLI plumbing

**Files:**
- Modify: `python/spdk/rpc/nvmf.py` (`nvmf_iosplit_set_config` kwarg; doc tweaks)
- Modify: `scripts/rpc.py` (CLI `--latency-enable`/`--no-latency-enable`; pass-through)

**Interfaces:**
- Consumes: the `nvmf_iosplit_set_config` RPC `latency_enable` param and the `get_stats` latency fields from Task 3.
- Produces: `nvmf_iosplit_set_config(client, enable, chunk_size=None, split_threshold=None, latency_enable=None)` and the `--latency-enable`/`--no-latency-enable` CLI flags.

- [ ] **Step 1: Add the latency_enable kwarg to the Python binding**

In `python/spdk/rpc/nvmf.py`, replace `nvmf_iosplit_set_config` (lines 626-640) with:

```python
def nvmf_iosplit_set_config(client, enable, chunk_size=None, split_threshold=None,
                            latency_enable=None):
    """Configure NVMe-oF/RDMA large-IO splitting (iosplit).

    Args:
        enable: turn splitting on/off (global, opt-in; default off)
        chunk_size: per-child chunk size in bytes (omit to keep current; must be > 0)
        split_threshold: only split commands larger than this many bytes (omit to keep
            current; must be > 0)
        latency_enable: turn per-child latency statistics on/off (independent of enable;
            omit to keep current; default off)
    """
    params = {'enable': enable}
    if chunk_size is not None:
        params['chunk_size'] = chunk_size
    if split_threshold is not None:
        params['split_threshold'] = split_threshold
    if latency_enable is not None:
        params['latency_enable'] = latency_enable
    return client.call('nvmf_iosplit_set_config', params)
```

Also update the `nvmf_iosplit_get_stats` docstring (line 649) to reflect the new fields:

```python
    """Get iosplit stats (counters + per-direction child latency in microseconds)."""
```

- [ ] **Step 2: Add the CLI flags and pass-through**

In `scripts/rpc.py`, replace the `nvmf_iosplit_set_config` handler + parser block (lines 2617-2631) with:

```python
    def nvmf_iosplit_set_config(args):
        print_dict(rpc.nvmf.nvmf_iosplit_set_config(args.client, enable=args.enable,
                                                    chunk_size=args.chunk_size,
                                                    split_threshold=args.split_threshold,
                                                    latency_enable=args.latency_enable))

    p = subparsers.add_parser('nvmf_iosplit_set_config',
                              help='Configure NVMe-oF/RDMA large-IO splitting (iosplit)')
    g = p.add_mutually_exclusive_group(required=True)
    g.add_argument('--enable', dest='enable', action='store_true', help='Enable splitting')
    g.add_argument('--disable', dest='enable', action='store_false', help='Disable splitting')
    p.add_argument('--chunk-size', dest='chunk_size', type=int,
                   help='Per-child chunk size in bytes (omit to keep current; must be > 0)')
    p.add_argument('--split-threshold', dest='split_threshold', type=int,
                   help='Only split commands larger than this many bytes (omit to keep current; > 0)')
    lg = p.add_mutually_exclusive_group(required=False)
    lg.add_argument('--latency-enable', dest='latency_enable', action='store_true', default=None,
                    help='Enable per-child latency statistics (omit to keep current)')
    lg.add_argument('--no-latency-enable', dest='latency_enable', action='store_false', default=None,
                    help='Disable per-child latency statistics (omit to keep current)')
    p.set_defaults(func=nvmf_iosplit_set_config)
```

Also update the `nvmf_iosplit_get_config` and `nvmf_iosplit_get_stats` parser help strings (lines 2637, 2644) to mention latency:

```python
                              help='Get current iosplit config (enable, chunk_size, split_threshold, latency_enable)')
```
```python
                              help='Get iosplit stats (counters + per-direction child latency in us)')
```

- [ ] **Step 3: Smoke-test the Python parses/imports**

Run:
```bash
python3 -c "import ast; ast.parse(open('python/spdk/rpc/nvmf.py').read()); ast.parse(open('scripts/rpc.py').read()); print('parse OK')"
python3 -c "import sys; sys.argv=['rpc.py','nvmf_iosplit_set_config','--help']; exec(open('scripts/rpc.py').read())" 2>&1 | grep -- '--latency-enable'
```
Expected: `parse OK`, and the help output contains the `--latency-enable` flag. (The `--help` invocation exits 0 via argparse after printing usage.)

- [ ] **Step 4: Commit**

```bash
git add python/spdk/rpc/nvmf.py scripts/rpc.py
git commit -m "rpc/iosplit: add latency_enable to set_config binding and CLI

Co-Authored-By: Claude Opus 4.8 <noreply@anthropic.com>"
```

---

## Final verification (after all tasks)

These mirror the project's deferred VM build/test workflow — run as one pass on the multipass `spdk-tgt` VM (overlay the changed sources onto the pre-built tree, `./configure --with-rdma`, `make -j`). See the project memory for the exact recipe.

- [ ] iosplit unit test green: `./test/unit/lib/nvmf/iosplit.c/iosplit_ut` → 0 failures (incl. the 4 latency tests).
- [ ] rdma + transport unit tests still link and pass.
- [ ] `make -j` of the nvmf lib + `nvmf_tgt` → exit 0.
- [ ] (Optional, on the rxe VM) live check: `nvmf_iosplit_set_config --enable --latency-enable`, run a 128 KiB randread/randwrite fio job, then `nvmf_iosplit_get_stats` shows non-zero `read_latency_us_avg` / `write_latency_us_avg` with `min <= avg <= max`.
