# iosplit (NVMe-oF/RDMA large-IO splitting + pipelining) — Design Spec

Date: 2026-06-18
Branch: `iosplit` (off the current `qdlimit` head, so both features coexist in-tree; iosplit has no code dependency on qdlimit — see §13)
Related: `2026-06-17-qdlimit-nvmf-rdma-design.md` (independent feature; ordered *before* iosplit, zero coupling — see §13)

## 1. Motivation

On the NVMe-oF/RDMA target, a single large read/write command today follows one monolithic
data path: at `NEED_BUFFER` it allocates **all** its data buffers from the shared pool in one
shot, runs **one** bdev IO over the whole scatter-gather list, and only then transfers data to
the host. For a large command this means the host sees no progress until the entire IO is
buffered, read/written, and (for reads) the full RDMA WRITE chain completes.

**Goal (latency / pipelining):** split a large command into N independent small IOs, each of
which independently allocates its own buffer, runs its own bdev sub-read/write, and runs its own
RDMA transfer — so chunks that finish early can be transferred to the host while later chunks are
still in flight. The host remains unaware: one SQE in, one CQE out.

**Explicit non-goal (peak-buffer reduction):** splitting alone does *not* lower the instantaneous
peak buffer footprint of a single command — only a concurrency window would, and that overlaps
with what `qdlimit` already owns at the pool/per-SSD level. We deliberately do **not** add a
window here (see §9). iosplit's single responsibility is *split + pipeline*; aggregate buffer-pool
protection stays with qdlimit.

Why not also chase bandwidth/parallelism: for a single backing bdev/namespace, splitting one large
sequential IO into many small ones generally *reduces* throughput (more `bdev_io`s, more WRs, more
completions, more CPU/byte) and gains no device parallelism (sub-IOs queue to the same device). The
win is latency + progressive buffer release, paid for with a little CPU/throughput. Granularity must
not be set so fine that this tradeoff goes negative.

## 2. Scope and Key Decisions

| Decision | Choice |
|----------|--------|
| What we improve | Large-IO **tail latency** via pipelining; progressive (use-and-free) buffer release |
| Peak-buffer bounding | **Out of scope** — owned by qdlimit; no concurrency window in iosplit (§9) |
| Architecture | **Approach A:** standalone `lib/nvmf/iosplit.{c,h}`, parent/child model, all RDMA/bdev specifics behind a `transport_ops` callback seam |
| Request model | One command = **one** `rdma_request` (parent); children are lightweight sub-IO structs |
| Split depth | **Full:** each child = own buffer + own bdev sub-read/write + own RDMA transfer + free-on-complete |
| Transport | **RDMA only** (`lib/nvmf/rdma.c`); TCP/FC out of scope |
| Read/write structure | **One module**, shared parent/child + bitmap/aggregation/teardown; a 2-entry per-direction op table swaps only the bdev-vs-RDMA stage order |
| Ordering vs qdlimit | qdlimit admits the **whole command first** (1 slot, unchanged); iosplit splits **after** admission. Zero coupling (§13) |
| Split granularity | **Configurable** `chunk_size`, default **16 KiB**; `split_threshold` default **2 × chunk_size** |
| Config scope | **Global** (not per-bdev) |
| Default | **Disabled (opt-in)** — zero behavior change unless configured |
| Decoupling level | **L2:** logic in standalone module; rdma.c gets only thin, marked hook points + one `transport_ops` instance |

Out of scope (v1): concurrency window / peak-buffer bounding (qdlimit's job); DIF/metadata,
fused commands, in-capsule data (ICD), admin/non-RW commands (all fall back to the native path);
TCP/FC; per-bdev config; config persistence across restarts; bandwidth/parallelism optimization.

## 3. Background: the RDMA data path (verified against source)

`nvmf_rdma_request_process` (`lib/nvmf/rdma.c`):

```
NEW
 └─ xfer != NONE → NEED_BUFFER, insert into group->pending_buf_queue
NEED_BUFFER
 ├─ nvmf_rdma_request_parse_sgl() → spdk_nvmf_request_get_buffers()   (allocates ALL buffers at once)
 └─ READY_TO_EXECUTE
READY_TO_EXECUTE → spdk_nvmf_request_exec()  → ctrlr → ONE bdev IO over the whole iovec (rdma.c:2214)
EXECUTING → (bdev done, external kick) → EXECUTED
EXECUTED → read: DATA_TRANSFER_TO_HOST_PENDING ; write/none: READY_TO_COMPLETE
READY_TO_COMPLETE → request_transfer_out() posts RDMA WRITE (data) + response SEND (CQE), CHAINED (rdma.c:2297, 1091)
 └─ TRANSFERRING_CONTROLLER_TO_HOST → COMPLETING → COMPLETED
       └─ _nvmf_rdma_request_free() → spdk_nvmf_request_free_buffers()  (rdma.c:2305, 1887)
write direction: request_transfer_in() posts RDMA READ to pull host data before exec (rdma.c:2136, 1062)
```

Verified facts that constrain the design:
- **Per-qpair resources are pre-allocated by `max_queue_depth`**: `reqs[]`, `recvs[]`, capsules,
  completions are all sized `max_queue_depth` (rdma.c:257–268). WR/CQ budget is
  `MAX_WR_PER_QP = queue_depth*3+2` (rdma.c:40); `max_send_depth ≈ queue_depth*2` (rdma.c:999),
  `current_send_depth` is tracked (rdma.c:1086,1150); RDMA READ is bounded by `max_read_depth`.
  → We must **not** spawn extra `rdma_request`s per command. The parent keeps one request; children
  reuse the **existing multi-WR-per-request machinery** (`data_wr_pool`, `num_outstanding_data_wr`).
- **The response SEND (CQE) is chained right after the data WR(s)** in `request_transfer_out`.
  → To emit a single CQE only after all children finish, the parent's transfer_out must post the
  response SEND with **no data WR** (children already transferred the data).

## 4. Architecture

A standalone `lib/nvmf/iosplit.{c,h}` module owns all orchestration: the split decision, the child
lifecycle, the completion bitmap/counter, error aggregation, and single-CQE gating. Everything that
touches RDMA, bdev, or buffers is reached through a `struct iosplit_transport_ops` callback table
that `rdma.c` fills in. This seam is what keeps the module (a) decoupled and portable across SPDK
versions — only the ops implementation in rdma.c changes — and (b) unit-testable without RDMA.

```
                 spdk_nvmf_request (parent, = one rdma_request)
                          │  iosplit_ctx*
                          ▼
   ┌──────────────────────────────────────────────────────────┐
   │ iosplit module (pure orchestration)                        │
   │   - should_split / split math (N children)                 │
   │   - per-child mini state machine (read/write op table)     │
   │   - completion bitmap + counter, error aggregation         │
   │   - single-CQE gate, teardown/drain                        │
   └───────────────┬────────────────────────────────────────────┘
                   │ struct iosplit_transport_ops (function pointers)
                   ▼
   rdma.c provides: get_chunk_buffer / put_chunk_buffer /
                    submit_child_bdev / post_child_rdma / finish_parent
```

## 5. Data structures

`struct iosplit_child` (lightweight sub-IO):
- `offset`, `length` — sub-range within the command's LBA range and within the host SGL
- buffer iov(s) for this chunk (from the shared `data_buf_pool`, sized to the chunk)
- one bdev_io context (child issues its own `spdk_bdev_readv/writev_blocks` on the sub-range)
- one RDMA data WR (from the existing `data_wr_pool`) for this chunk's transfer
- `index` — bit position in the parent bitmap
- per-child state (drives the op-table mini state machine)
- back-pointer to parent ctx

`struct iosplit_ctx` (parent, hung off `rdma_request`):
- parent `spdk_nvmf_request*`
- `n_children`
- completion bitmap + atomic counter (children that fully completed: data transferred + buffer freed)
- aggregated NVMe status (first error wins)
- direction (read/write) → selects op table
- `draining` flag for teardown
- host SGL base (remote addr + rkey) for sub-range computation

The `iosplit_ctx*` pointer lives on `rdma_request` (RDMA-only feature). The module reaches the
parent only through ops + the generic `spdk_nvmf_request`, mirroring qdlimit's testability stance.

## 6. Eligibility / split decision

`iosplit_should_split(req)` returns true only when:
- command is READ or WRITE, **not** fused, **not** admin/other;
- total transfer length `> split_threshold` (default `2 × chunk_size`);
- not in-capsule data;
- no DIF/metadata.

Otherwise → return false → rdma.c uses the **native path unchanged** (zero behavior change).
`N = ceil(total_len / chunk_size)`. Last chunk may be short.

## 7. Per-direction pipelines (op table)

Only the order of the bdev stage vs the RDMA stage differs; bitmap/aggregation/teardown are shared.

Read child:
1. `get_chunk_buffer` (data_buf_pool, chunk_size)
2. `submit_child_bdev` → `spdk_bdev_readv_blocks` on sub-range into the child buffer
3. on bdev completion → `post_child_rdma` posts RDMA **WRITE** of the chunk to the host sub-range
   (host addr base + offset, same rkey), signaled
4. on RDMA send completion (remote ACK) → `put_chunk_buffer`, set bitmap bit, decrement counter
5. counter == 0 → aggregate status → `finish_parent`

Write child:
1. `get_chunk_buffer`
2. `post_child_rdma` posts RDMA **READ** of the chunk from the host sub-range into the child buffer
3. on RDMA read completion → `submit_child_bdev` → `spdk_bdev_writev_blocks` on sub-range
4. on bdev completion → `put_chunk_buffer`, set bitmap bit, decrement counter
5. counter == 0 → aggregate status → `finish_parent`

`finish_parent` pushes the parent `rdma_request` to `READY_TO_COMPLETE` with `iovcnt = 0` / a flag so
`request_transfer_out` posts **only the response SEND** (no data WR — children already moved the data).

## 8. Hooks in rdma.c (thin, marked — mirrors qdlimit)

1. **NEED_BUFFER** (after qdlimit admit, before the native `get_buffers`):
   `if (iosplit_should_split(req)) { iosplit_start(req); return; }` — the parent then sits in an
   in-progress state until all children complete.
2. **`transport_ops` instance** (rdma.c implements, module calls):
   `get_chunk_buffer`, `put_chunk_buffer`, `submit_child_bdev` (resolves ns desc + io_channel and
   issues the sub-range bdev IO), `post_child_rdma` (posts a WRITE/READ WR for the sub-range,
   respecting send/read-depth budget — §9), `finish_parent`.
3. **Completion gate**: module calls `finish_parent` → single CQE.
4. **Abort/teardown**: at the same two sites qdlimit hooks its `abort_dequeue` (abort handler +
   qpair-error branch), call `iosplit_drain(req)` (§10).

Estimated rdma.c surface: ~1 split-entry hook, ~2 teardown hooks, one ops vtable instance, plus
the `iosplit_ctx*` field — comparable in spirit to qdlimit, somewhat larger because iosplit drives
per-child bdev exec + RDMA posting.

## 9. Send budget / why no window

Without a window, all N children may post WRs. They go through the **transport's existing send-depth
gating**: WRs over `max_send_depth` (writes) / `max_read_depth` (write-command RDMA READs) queue on
the existing pending queues and drain as budget frees. So the **QP-wide send budget** naturally caps
concurrent WRs across all IOs — a global guardrail, *not* a per-IO peak-buffer bound.

Per-IO peak buffer footprint therefore stays at N buffers momentarily at launch (= today's native
baseline, which also allocates all buffers at once) — but each child **frees its buffer as soon as its
own transfer completes**, so time-integrated occupancy and latency drop. Bounding the instantaneous
per-IO peak below N would require a concurrency window; that job belongs to qdlimit (per-SSD/pool
admission). qdlimit counts **requests, not buffers** (`qdlimit.c:283`, one `inflight++` per command),
so it cannot bound a single command's buffer burst — but the project accepts the native N baseline and
keeps the two modules orthogonal. A window can be added later as an optional iosplit knob without
touching qdlimit, if per-IO footprint bounding is ever required.

## 10. Teardown / abort drain

On qpair disconnect/error, the parent may have children with in-flight bdev_ios and RDMA WRs (which
cannot be cancelled mid-flight). `iosplit_drain(req)`:
- sets `draining` — no new children are launched;
- in-flight children's bdev/RDMA completion callbacks still fire, but when `draining` they only
  reclaim their own resources (buffer, WR) and decrement the counter; they do **not** advance the
  parent to completion;
- when the last in-flight child drains, the parent ctx and (via `_nvmf_rdma_request_free`) the qdlimit
  slot are released together.

Invariant: the parent ctx is never freed while any child still holds a bdev_io or WR.

## 11. Configuration / RPC

Global config (mirrors qdlimit's config-state pattern, guarded by a config lock):
- `enable` (bool), `chunk_size` (bytes, default 16384), `split_threshold` (bytes, default 32768).

RPCs (+ Python bindings + CLI, mirroring qdlimit):
- `nvmf_iosplit_set_config` (enable, chunk_size, split_threshold)
- `nvmf_iosplit_get_config`
- `nvmf_iosplit_get_stats` (commands split, sub-IOs issued, etc.)

Default disabled → no behavior change until configured.

## 12. Error handling

First child error wins; recorded as the parent's NVMe status code. Remaining in-flight children still
drain (cannot be un-issued). On all-done, the parent CQE carries the aggregated (error) status. A read
child whose bdev read fails skips its RDMA WRITE for that chunk. Buffer/WR accounting is reconciled on
every child completion path (success or error) so no leak occurs.

## 13. Relationship to qdlimit (ordering, zero coupling)

Order: `NEW → qdlimit_admit(whole command, 1 slot) → [admitted] → NEED_BUFFER → iosplit splits →
single CQE → _nvmf_rdma_request_free → qdlimit_release(1 slot)`.

- qdlimit sees one command = one slot; its semantics, RPCs, and stats are unchanged and it is unaware
  of iosplit.
- iosplit operates purely downstream of admission and is unaware of qdlimit.
- The rejected alternative — split first, then run each sub-IO through qdlimit — would turn qdlimit
  into a de-facto buffer-granularity window but would couple the two modules, change qdlimit's `depth`
  semantics (commands → buffers), and amplify tail latency via the shared per-SSD wait queue. Rejected
  to preserve the decoupling requirement.

## 14. Testing

- **Unit** (mirrors `test/unit/lib/nvmf/qdlimit.c`): mock `transport_ops`; cover split math, bitmap
  completion, error aggregation, op-table stage ordering (read vs write), drain/abort. The ops seam is
  what makes this possible without RDMA.
- **Integration** (rxe / soft-RoCE, mirrors qdlimit's harness): issue large IOs over malloc/null bdev;
  verify **data integrity** end-to-end and that splitting occurred (via `get_stats`); verify
  DIF/fused/ICD commands fall back to the native path.

## 15. Decoupling / version-migration notes

All logic is confined to `lib/nvmf/iosplit.{c,h}`; rdma.c changes are a small set of marked hooks plus
one `transport_ops` instance. Migrating to a new SPDK version means re-attaching the hooks and
re-implementing the (small) ops against that version's rdma.c — the orchestration core is untouched.
No changes to qdlimit, bdev, ctrlr, or the generic nvmf request layer.
