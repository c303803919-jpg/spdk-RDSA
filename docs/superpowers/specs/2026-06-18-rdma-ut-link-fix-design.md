# RDMA Unit-Test Link Fix Design

## Problem

`lib/nvmf/rdma.c` now calls the iosplit, qdlimit, and bdev APIs. The existing
`test/unit/lib/nvmf/rdma.c/rdma_ut.c` test translation unit includes `rdma.c`
directly and isolates it from those production modules with local stubs. Since
the new calls have no corresponding stubs, the `rdma_ut` executable fails to
link during `make test`, which also prevents `make install` workflows that run
the test build.

## Design

Add local stubs to `rdma_ut.c` for every newly referenced symbol reported by
the linker. Their signatures will match `iosplit.h`, `qdlimit.h`, and
`spdk/bdev.h`. Defaults will preserve the pre-feature test behavior:

- qdlimit always admits requests and lifecycle/release functions are no-ops;
- iosplit is disabled, has no active context, and its lifecycle callbacks are
  no-ops;
- bdev submission functions return success, block size returns 512, and bdev
  I/O release is a no-op.

No production code, Makefile, or existing test behavior changes. Linking the
real modules is intentionally avoided because this unit test follows SPDK's
single-translation-unit stub pattern and linking them would expand its
dependency surface.

## Verification

First reproduce the missing-symbol link failure. After adding the stubs, build
and run `rdma_ut`, then run the broader unit-test build available in a configured
Linux/SPDK environment. On the current macOS checkout, RDMA configuration may
not be available, so any environment limitation must be reported separately
from source-level verification.
