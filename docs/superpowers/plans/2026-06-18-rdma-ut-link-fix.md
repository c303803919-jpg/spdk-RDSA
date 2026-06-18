# RDMA Unit-Test Link Fix Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Restore the `rdma_ut` link by providing test-local substitutes for the external APIs newly called by `lib/nvmf/rdma.c`.

**Architecture:** Keep the existing SPDK unit-test model in which `rdma_ut.c` includes `rdma.c` directly and stubs dependencies outside that translation unit. Add only signature-correct stubs whose defaults preserve the old, unsplit and unlimited request path.

**Tech Stack:** C, SPDK CUnit test stubs, GNU Make

---

### Task 1: Add the missing dependency stubs

**Files:**
- Modify: `test/unit/lib/nvmf/rdma.c/rdma_ut.c`
- Reference: `lib/nvmf/iosplit.h`
- Reference: `lib/nvmf/qdlimit.h`
- Reference: `include/spdk/bdev.h`

- [ ] **Step 1: Verify the regression is present**

Run a source-level symbol audit that checks the linker-reported symbols have no test-local definitions:

```bash
for symbol in spdk_bdev_writev_blocks spdk_bdev_readv_blocks iosplit_req_get_ctx \
  spdk_bdev_free_io iosplit_child_bdev_complete nvmf_qdlimit_admit iosplit_get_config \
  iosplit_should_split spdk_bdev_get_block_size iosplit_start iosplit_drain \
  nvmf_qdlimit_abort_dequeue nvmf_qdlimit_pg_fini nvmf_qdlimit_pg_init \
  iosplit_child_rdma_complete nvmf_qdlimit_release; do
  rg -q "(DEFINE_STUB(_V)?\\($symbol|^[[:space:]]*$symbol\\()" \
    test/unit/lib/nvmf/rdma.c/rdma_ut.c || echo "$symbol"
done
```

Expected before the fix: all listed symbols are printed, matching the undefined references from the failed link.

- [ ] **Step 2: Add minimal signature-correct stubs**

Add stubs near the existing dependency stubs in `rdma_ut.c`:

```c
DEFINE_STUB(spdk_bdev_writev_blocks, int,
	    (struct spdk_bdev_desc *desc, struct spdk_io_channel *ch,
	     struct iovec *iov, int iovcnt, uint64_t offset_blocks, uint64_t num_blocks,
	     spdk_bdev_io_completion_cb cb, void *cb_arg), 0);
DEFINE_STUB(spdk_bdev_readv_blocks, int,
	    (struct spdk_bdev_desc *desc, struct spdk_io_channel *ch,
	     struct iovec *iov, int iovcnt, uint64_t offset_blocks, uint64_t num_blocks,
	     spdk_bdev_io_completion_cb cb, void *cb_arg), 0);
DEFINE_STUB(spdk_bdev_get_block_size, uint32_t, (const struct spdk_bdev *bdev), 512);
DEFINE_STUB_V(spdk_bdev_free_io, (struct spdk_bdev_io *bdev_io));

DEFINE_STUB(nvmf_qdlimit_admit, enum nvmf_qdlimit_status,
	    (struct spdk_nvmf_transport_poll_group *group, struct spdk_nvmf_request *req),
	    NVMF_QDLIMIT_ADMIT);
DEFINE_STUB_V(nvmf_qdlimit_release,
	      (struct spdk_nvmf_transport_poll_group *group, struct spdk_nvmf_request *req));
DEFINE_STUB(nvmf_qdlimit_abort_dequeue, bool,
	    (struct spdk_nvmf_transport_poll_group *group, struct spdk_nvmf_request *req), false);
DEFINE_STUB_V(nvmf_qdlimit_pg_init, (struct spdk_nvmf_transport_poll_group *group));
DEFINE_STUB_V(nvmf_qdlimit_pg_fini, (struct spdk_nvmf_transport_poll_group *group));

DEFINE_STUB_V(iosplit_get_config,
	      (bool *enable, uint32_t *chunk_size, uint32_t *split_threshold));
DEFINE_STUB(iosplit_should_split, bool, (struct spdk_nvmf_request *req), false);
DEFINE_STUB(iosplit_start, int,
	    (struct spdk_nvmf_request *req, uint64_t total_length, uint64_t start_lba,
	     uint32_t block_size, bool is_read, const struct iosplit_transport_ops *ops,
	     void *cookie), -ENOTSUP);
DEFINE_STUB(iosplit_req_get_ctx, struct iosplit_ctx *, (struct spdk_nvmf_request *req), NULL);
DEFINE_STUB_V(iosplit_child_bdev_complete,
	      (struct iosplit_ctx *ctx, uint32_t idx, bool success));
DEFINE_STUB_V(iosplit_child_rdma_complete,
	      (struct iosplit_ctx *ctx, uint32_t idx, bool success));
DEFINE_STUB_V(iosplit_drain, (struct iosplit_ctx *ctx));
```

- [ ] **Step 3: Re-run the source-level symbol audit**

Run the Step 1 command again.

Expected after the fix: no symbols are printed and the command exits successfully.

- [ ] **Step 4: Build and run the focused unit test**

Run in a configured Linux checkout:

```bash
make -C test/unit/lib/nvmf/rdma.c clean
make -C test/unit/lib/nvmf/rdma.c V=1
test/unit/lib/nvmf/rdma.c/rdma_ut
```

Expected: the executable links and CUnit reports zero failures. If the current host lacks an SPDK configuration or RDMA toolchain, record that environment limitation and validate on the user's configured Linux environment.

- [ ] **Step 5: Check formatting and inspect the diff**

```bash
scripts/check_format.sh
git diff --check
git diff -- test/unit/lib/nvmf/rdma.c/rdma_ut.c
```

Expected: formatting and whitespace checks pass; the diff contains only the dependency stubs.
