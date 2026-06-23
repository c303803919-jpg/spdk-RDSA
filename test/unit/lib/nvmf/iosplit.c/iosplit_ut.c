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
static void mock_putbuf(void *cookie, struct iovec *iov, int iovcnt, void **buffers)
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
static void mock_drained(void *cookie)
{
	g_drained = true;
}
static const struct iosplit_transport_ops g_mock_ops = {
	.get_chunk_buffer = mock_getbuf,
	.put_chunk_buffer = mock_putbuf,
	.submit_child_bdev = mock_bdev,
	.post_child_rdma = mock_rdma,
	.finish_parent = mock_finish,
	.drained = mock_drained,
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
	CU_ASSERT(iosplit_set_config(true, 2048, 1024, false) == 0);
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

static void
test_write_happy_path(void)
{
	struct spdk_nvmf_request req = {};
	struct iosplit_ctx *ctx;
	uint32_t i;

	mock_reset();
	/* 4 blocks * 512 = 2048 bytes, chunk 2 blocks (1024) -> 2 children. */
	CU_ASSERT(iosplit_set_config(true, 1024, 512, false) == 0);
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

static void
test_read_bdev_error_aggregates(void)
{
	struct spdk_nvmf_request req = {};
	struct iosplit_ctx *ctx;

	mock_reset();
	CU_ASSERT(iosplit_set_config(true, 2048, 1024, false) == 0);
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

static void
test_drain_no_finish(void)
{
	struct spdk_nvmf_request req = {};
	struct iosplit_ctx *ctx;

	mock_reset();
	CU_ASSERT(iosplit_set_config(true, 2048, 1024, false) == 0);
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
	CU_ASSERT(g_drained);				/* drained() invoked instead */
	CU_ASSERT(count_kind(OP_PUTBUF) == 3);		/* all buffers reclaimed */
	CU_ASSERT(iosplit_req_get_ctx(&req) == NULL);	/* ctx freed after last child */

	iosplit_config_cleanup();
}

/* Completion accounting: commands_completed and sub_ios_completed advance only as children and
 * parents actually finish. A lost child completion (the rxe CQ-overrun failure mode) would leave
 * commands_split > commands_completed, which is exactly what these counters expose in the field. */
static void
test_stats_completion_counters(void)
{
	struct spdk_nvmf_request req = {};
	struct iosplit_ctx *ctx;
	struct iosplit_stats st;
	uint32_t i;

	mock_reset();
	iosplit_config_cleanup();			/* zero the global stats */
	CU_ASSERT(iosplit_set_config(true, 2048, 1024, false) == 0);
	CU_ASSERT(iosplit_start(&req, 5120, 100, 512, true /*read*/, &g_mock_ops, &req) == 0); /* 3 children */

	/* Issued at start; nothing completed yet. */
	iosplit_get_stats(&st);
	CU_ASSERT(st.commands_split == 1);
	CU_ASSERT(st.sub_ios_issued == 3);
	CU_ASSERT(st.sub_ios_completed == 0);
	CU_ASSERT(st.commands_completed == 0);

	ctx = iosplit_req_get_ctx(&req);
	for (i = 0; i < 3; i++) { iosplit_child_bdev_complete(ctx, i, true); }
	/* bdev done only advances the read pipeline to RDMA; no child is DONE yet. */
	iosplit_get_stats(&st);
	CU_ASSERT(st.sub_ios_completed == 0);
	CU_ASSERT(st.commands_completed == 0);

	for (i = 0; i < 3; i++) { iosplit_child_rdma_complete(ctx, i, true); }
	/* All children DONE and the parent aggregated its single CQE. */
	iosplit_get_stats(&st);
	CU_ASSERT(st.sub_ios_completed == 3);
	CU_ASSERT(st.commands_completed == 1);

	iosplit_config_cleanup();
}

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
	CU_ASSERT(st.read_lat.sum_tsc == 800);
	CU_ASSERT(st.read_lat.min_tsc == 400 && st.read_lat.max_tsc == 400);

	MOCK_CLEAR(spdk_get_ticks);
	iosplit_config_cleanup();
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
	CU_ADD_TEST(suite, test_read_happy_path);
	CU_ADD_TEST(suite, test_write_happy_path);
	CU_ADD_TEST(suite, test_read_bdev_error_aggregates);
	CU_ADD_TEST(suite, test_drain_no_finish);
	CU_ADD_TEST(suite, test_stats_completion_counters);
	CU_ADD_TEST(suite, test_latency_read);
	CU_ADD_TEST(suite, test_latency_write);
	CU_ADD_TEST(suite, test_latency_disabled);
	CU_ADD_TEST(suite, test_latency_excludes_alloc_failure);

	CU_basic_set_mode(CU_BRM_VERBOSE);
	CU_basic_run_tests();
	num_failures = CU_get_number_of_failures();
	CU_cleanup_registry();
	return num_failures;
}
