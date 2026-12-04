# STRELA driver design notes

What the accel-framework driver (`driver/strela_*.c`) assumes, what was
decided and why, and what is still missing. The old char-device driver
(`driver/strela_driver.c`) is still there for reference; this document describes
the new one.

Read this before changing the driver: most of the non-obvious code exists
because of an assumption written down here.

---

## 1. Hardware assumptions

These come from reading `driver/strela_driver.c`, `strela_registers.h` and
`lib/strela.c`. The RTL is not in this repository, so anything marked **unverified**
should be confirmed before it is relied on.

| # | Assumption | Confidence |
|---|---|---|
| H1 | One job at a time per CGRA: a single `CTRL` register, no pipelining. | High — the register layout allows nothing else |
| H2 | A job is two phases, config then exec, with one interrupt each. | High — matches the old driver |
| H3 | The CGRA is configured over the data lines, so its state must be cleared between config and exec. | High — the old driver did the same |
| H4 | DMA is contiguous-only: no scatter/gather, and Zynq-7000 has no IOMMU. | High |
| H5 | DMA addresses are 32-bit. | High (Zynq-7000) |
| H6 | Buffers must be word-aligned; offsets and counts are in 4-byte words. | High |
| H7 | A column with a zero count is inactive: nothing is written through its address. | **Verified on the board** for writes; reads cannot be observed. See below and D9 |
| H8 | The input size register packs the stride in bytes in the upper 16 bits and the total bytes in the lower 16, so a column can move at most 64 KiB − 1 per job. | **Verified on the board** up to the largest encodable values; whether more could work is untested, because the driver refuses it. See D8 |
| H9 | The I/O registers can be reprogrammed and exec restarted without reloading the config. | **Verified on the board** — see below; enables config caching and cheap batching |
| H10 | Memory is not coherent with the CPU: explicit cache maintenance is required in both directions. | High — the old driver synced on every operation |
| H11 | An input column takes one word in every `stride`. A stride of 0 never advances: the first word is delivered `count` times. | **Verified on the board** — see below |
| H12 | With a count of 0 the stride field is ignored: the column stays idle. | **Verified on the board** — see below |
| H13 | A job finishes when every output has received its count. What the inputs do does not matter. | **Verified on the board** — see below |

**H11 was measured, not read from code** (2026-10-08, first CGRA, bypass kernel,
column 0 only, 8 output words, input `in[i] = 0xa000 + i`):

| Input | Fence | Output |
|---|---|---|
| count 8, stride 1 | completed | `a000 a001 a002 … a007` |
| count 8, stride 2 | completed | `a000 a002 a004 … a00e` |
| count 8, stride 0 | completed | `a000` eight times |
| count 0, stride 0 | cancelled after the timeout | nothing written |

The driver's first version assumed that stride 0 meant stride 1, and the
simulator copied that way; the old char driver wrote a size register of 0 for it,
which is the last row and hangs the job. Neither was right. Stride 0 is a
working broadcast, the way to feed a constant to a column. One board, one
bitstream, one column and one count: it shows the behaviour, not its limits.
`test_input_stride` in `tests/test_strela2.c` keeps the simulator and the board
honest about it.

**H7, H8, H12 and H13 were measured the same day**, 14 jobs on the first CGRA
with the bypass kernel. Unused columns were pointed at a 4 KiB guard buffer with
a count of 0; the guard was untouched after every job.

| Case | Result |
|---|---|
| unused columns: guard, count 0, stride 0 | completed, data correct |
| unused columns: guard, count 0, input stride 1 (size register `0x00040000`) | completed, data correct |
| unused columns: guard, count 0, input stride 16383 (`0xfffc0000`) | completed, data correct |
| column 2 in use, columns 0, 1 and 3 unused with stride 1 | completed, data correct |
| 16383 words, stride 1 (65532 bytes, the largest encodable) | completed, all words correct |
| 8191 words, stride 2 (span 65528 bytes) | completed, all words correct |
| 2 words, stride 8191 (stride field 32764 bytes) | completed, both correct |
| four columns at once with counts 8, 64, 4 and 1000 | completed, all correct |
| input 16 words, output 8 | completed, 8 words written |
| input 8 words, output unused (guard, count 0) | completed, nothing written |
| input 8 words, output 16 | cancelled after the timeout; 8 words written |

So an output that asks for more than its input sends hangs the job, while an
input with nowhere to go or with words to spare is harmless. After the one
cancelled job a baseline job ran correctly.

**H9 was measured on 2026-11-10** on the first CGRA, with the matvec kernel the
Estela compiler emits. The driver always reloads the configuration, so the test
(`benchmarks/matmul_i32/strela_h9.c` in strela_iree) goes around it:

1. One job runs through the driver as usual, CONFIG then EXEC.
2. Every workgroup of an int32 matmul then runs from userspace through
   `/dev/mem`:
   - rewrite the 8 I/O address/size registers;
   - `CLEAR_STATE`, then `START_EXEC`;
   - never `CLEAR_CONFIG` or `LOAD_CONFIG`.
3. Each job's end is seen by polling its output words in memory.

No driver job is active meanwhile, so the driver treats the exec interrupts as
spurious.

| Matmul | Jobs without a config load | Wrong words | `CNTR_CONF` before / after |
|---|---|---|---|
| 64×64×128, C=64 | 2 × 2752 | 0 / 8192 in each pass | 2348 / 2348 |
| 128×128×126, C=128 | 2 × 5376 | 0 / 16128 in each pass | 2136 / 2136 |

- The configuration survives exec phases, `CLEAR_STATE` and reprogramming of
  every I/O register. The unchanged `CNTR_CONF` shows that nothing reloaded it.
- The full matmul through the driver was correct again afterwards.
- **Side finding:** `DONE_EXEC` and `DONE_CONFIG` stay set across
  `CLEAR_STATE`: CTRL reads `0x3` before every start. The end of an exec can
  only be seen through `PENDING_INT_EXEC`, i.e. the interrupt, or in memory, not
  by polling the done bits.
- **Not covered:** whether the configuration survives a cancelled or hung job.
  The driver's stop path issues `CLEAR_CONFIG` anyway, so a cached
  configuration must be forgotten there.

Open hardware questions are collected in section 7.

---

## 2. Why the accel framework

The driver was a plain char device. It is now a DRM "compute acceleration"
driver (`DRIVER_COMPUTE_ACCEL`), appearing as `/dev/accel/accelN`.

**What that buys us**, and therefore what is *not* in this driver: buffer
objects with mmap offsets, a handle table and reference counting
(`drm_gem_dma_helper`), ioctl plumbing with argument copying, 32/64-bit compat
and permission checks (`drm_ioctl`), and dma-buf import/export.

**What stays ours**: register programming, the config/exec state machine, cache
maintenance, the job queue and the fences.

**Costs accepted**: `CONFIG_DRM_ACCEL=y` and `CONFIG_DRM_SCHED=y` are required
(both added by `tools/build_kernel.sh arm`), which means the kernel image must be rebuilt
and reinstalled, since DRM is built in. Neither has a Kconfig prompt of its own:
`DRM_ACCEL` is a menuconfig bool, and `DRM_SCHED` is only ever enabled by a
driver's `select`, so the build scripts enable `CONFIG_DRM_ETNAVIV=y` — the
cheapest driver to satisfy, depending only on DRM and MMU — purely to pull it in.
The driver also now tracks DRM's internal APIs, which change faster than
char-device APIs; `drm_sched` in particular changes shape between releases.

### Source layout

Split the way `drivers/accel/rocket` is, with the same file names, so that the
shape is familiar to anyone who has read another accel driver. The one file
rocket has and this driver does not is `rocket_device.c`: there it creates the
DRM device shared by three cores, which here is a few lines of `strela_probe()`.

| File | Owns |
|---|---|
| `strela_drv.c` | the `drm_driver`, the ioctl table, platform glue, module init, the simulated platform devices |
| `strela_core.c` | the CGRA itself: register programming, the interrupt, the simulated stand-in |
| `strela_job.c` | validating a submit, the `drm_sched` backend and its init/fini, fences, the KUnit tests |
| `strela_gem.c` | buffer objects: allocation, freeing, `GEM_NEW` and `GEM_SYNC` |
| `strela_registers.h` | register offsets and bits |
| `strela_trace.h` | the `strela:strela_job_done` tracepoint (D15) |

Rocket splits `rocket_device.c` from `rocket_core.c` because an RK3588 has three
NPU cores behind one device node. STRELA has one CGRA per device, so there is
nothing to split: `struct strela_device` (in `strela_device.h`) is both. If the
second CGRA in the block design is ever exposed behind one node (§7 Q7),
rocket's split becomes ours too.

`driver/Kconfig` and `driver/Makefile` are in-tree form. Out of tree,
`CONFIG_DRM_ACCEL_STRELA=m` has to be passed on the make command line, since
there is no `.config` to take it from and defaulting it in the Makefile would
override an in-tree choice to leave the driver out. The module is still called
`strela2`, a holdover from coexisting with the old `strela_driver.c`; renaming
it means touching the tests, which read `/sys/module/strela2/parameters`.

---

## 3. Design decisions

### D1 — GEM DMA helper, not the shmem helper
lima and ivpu use `drm_gem_shmem_helper` because their hardware has an MMU and
can take scattered pages. STRELA cannot (H4), so buffers use
`drm_gem_dma_helper`, which is contiguous by construction and hands us a
`dma_addr` ready for the address registers.

### D2 — Cached memory with explicit syncs
`strela_gem_create()` sets `map_noncoherent = true`, so allocation uses
`dma_alloc_noncoherent` and mmap gives a **cached** mapping. The default would
be write-combine, which needs no cache maintenance but makes CPU-side compute on
shared buffers slow — and CPU-side compute on shared buffers is exactly the
zero-copy case this hardware exists to serve.

The cost is that cache maintenance is now our job: `DRM_IOCTL_STRELA_GEM_SYNC`
calls `dma_sync_single_for_device` / `_for_cpu` on a sub-range. Partial syncs
are explicitly allowed by the DMA API.

That includes the first hand-off: `dma_alloc_noncoherent()` zeroes a new buffer
through the cache and leaves it dirty, so `strela_gem_create()` syncs it for the
device before returning it. Without that sync, an evicted line of zeroes could
overwrite what the CGRA wrote. It hit on the board 2 runs in 20, in the
`jobs chained by fences` test, whose middle buffers userspace never syncs.

### D12 — The driver allocates its own buffers, `DMA_BIDIRECTIONAL`
`drm_gem_dma_create()` hardcodes `DMA_TO_DEVICE` in its `dma_alloc_noncoherent()`
call (`drm_gem_dma_helper.c:149`) — the direction is not a parameter. That
declares "the device only ever reads this", which is false for every buffer here,
and it is not merely a description: `check_sync()` waives its direction checks
exactly when the allocation was `DMA_BIDIRECTIONAL` (`kernel/dma/debug.c:1125`),
so under `DMA_TO_DEVICE` the invalidate half of `GEM_SYNC` trips both the
"different direction" and "syncs device read-only DMA memory for cpu" checks.

So `strela_gem_create()` open-codes what the helper does (`__drm_gem_dma_create()`
is static) and allocates `DMA_BIDIRECTIONAL`. Two things follow:

* **`strela_gem_free()` must mirror the direction.** `drm_gem_dma_object_free()`
  hardcodes `DMA_TO_DEVICE` too (`:239`), so it cannot be the `.free` handler.
  The rest of `drm_gem_dma_default_funcs` is repeated verbatim — it is static —
  and those handlers are direction-agnostic.
* **`.gem_create_object` is gone.** It existed only to set `map_noncoherent`
  before the helper allocated. Leaving the hook unset is also what keeps an
  imported dma-buf on the helper's default funcs, so it is freed by the helper's
  own import path and never reaches `strela_gem_free()`.

**Non-goal: per-buffer directions.** Config buffers could honestly be
`DMA_TO_DEVICE` — the CGRA cannot write a bitstream — and it would be free
performance on ARMv7, where `sync_for_cpu` with `DMA_TO_DEVICE` returns without
doing anything (the `dir != DMA_TO_DEVICE` guard in `__dma_page_dev_to_cpu()`,
`arch/arm/mm/dma-mapping.c:702`), saving a full-range invalidate per job. Not
implemented: it means a direction in `drm_strela_gem_new`, a second allocation
path and a rule about which handles may be bound where, for a saving nobody has
measured.

**Tensor buffers stay `DMA_BIDIRECTIONAL` regardless.** In IREE's zero-copy path
one dispatch's output is the next one's input, so the same buffer is read and
written over its life: the direction belongs to the *use*, not to the buffer, and
a buffer cannot be allocated knowing which it will be. Precision about what
actually moved belongs in the per-job pre/post sync TODOs in `strela_run_job()`
and `strela_job_phase_done()`, which narrow the *range* per job — not in the
allocation, which cannot know.

### D3 — Asynchronous submit with fences
The old driver had three blocking ioctls (`CONTROL`, `CONFIG`, `EXEC`). The new
one has a single `SUBMIT` that queues the job and returns a **sync_file fd**
which signals on completion. IREE waits on that fd through its proactor, so no
thread is parked on the device.

Consequences that the code depends on:

- **The fence borrows `sdev->lock`** (passed to `dma_fence_init`). So
  `dma_fence_signal()` takes that lock internally and must never be called while
  holding it. `strela_job_phase_done()` already holds it, and uses
  `dma_fence_signal_locked()`: completing a job and clearing `sdev->active` are
  one step, so nobody can find a job half finished.
- **Every job a client can wait on must signal exactly once**, including
  failures. A timeout ends with `-ECANCELED` (the scheduler's doing, see D4),
  removal with `-ENODEV`. A fence that never signals hangs every waiter and
  breaks the dma-fence contract.
- **One fence context per device** (`dma_fence_context_alloc`), because the queue
  is per-device and strictly ordered. Two devices are unordered with respect to
  each other, which is correct.

### D4 — The DRM GPU scheduler owns the queue
The queue was a hand-written FIFO (an intrusive list, a timeout work item, a
cleanup workqueue). It is now `drm_sched`, with `credit_limit = 1` because the
device runs one job at a time, and one entity per open file.

What the scheduler provides, and what the driver therefore no longer contains:
the queue and its ordering, the job timeout, the workqueue that frees jobs
outside interrupt context, the user-visible fence (`s_fence->finished`), and
arbitration between clients.

What the driver still provides: `run_job()` (program the registers, start the
config phase, return a hardware fence), `timedout_job()`, `free_job()`, and the
interrupt that signals the hardware fence.

Two rules that cost real debugging time:

- **The hardware fence is allocated separately, not embedded in the job.** The
  scheduler still holds a reference to it when `free_job()` frees the job, so an
  embedded fence is a use-after-free. With no `release` op, the last put frees
  the allocation through `dma_fence_free()`. This is the same shape lima uses.
- **`timedout_job()` is stop, reset, start, in that order**, as in rocket. The
  scheduler removes the job from its pending list *before* calling the driver;
  `drm_sched_stop()` puts it back, parks the scheduler's work items and drops
  the hung job's hardware fence. The driver then takes the job off the device
  (`strela_job_abort()`), and `drm_sched_start()` finishes it with `-ECANCELED`
  and lets it be freed. The driver signals nothing itself.
- **Why not signal the fence first, to report `-ETIMEDOUT`?** An earlier version
  did. Signalling releases the credit, so a queued job could be started before
  `drm_sched_stop()` ran; `drm_sched_stop()` then dropped that job's hardware
  fence and `drm_sched_start()` cancelled and freed it while it was still
  `sdev->active`. The next `run_job()` tripped its `drm_WARN_ON`, and with no
  next job, removal dereferenced the freed job. This happened on the board. With
  stop first there is no gap for a job to start in.
- **A photo finish can cost the next job.** If a job completes in the instant
  its timeout fires and the next one has already started, the reset takes that
  one down and it is cancelled. State stays consistent; rocket behaves the same.

A fixed-size ring was considered before this and rejected: a ring's usual
advantage is reusing preallocated slots, but a job's fence must outlive its slot,
so a ring of job structs would let a client wedge the device by holding fds, and
a ring of pointers keeps every allocation anyway.

### D5 — No bounded queue (for now)
An earlier version bounded the queue per device and per client, with
`O_NONBLOCK`-aware backpressure. That was dropped when the scheduler took over,
in favour of a smaller driver.

**This is a known gap, not a decision that the risk went away.** `drm_sched`'s
`credit_limit` throttles jobs *in flight on the hardware*, not jobs queued in an
entity, and an entity's queue is unbounded. A process submitting in a loop can
still pin arbitrary memory. If that matters, the bound comes back as a counter
plus an interruptible wait in the submit ioctl; the scheduler will not provide
it.

### D6 — Parameters are fixed at load time
All module parameters are `0444`. A limit that changes under a running queue is a
source of bugs for no benefit, and read-only parameters mean no `READ_ONCE`, no
revalidation and no "what if it changed between these two lines". Tests that need
different values reload the module — see section 5.

### D7 — Teardown runs in process context
- **Job cleanup cannot run in the completion interrupt.** Dropping the last GEM
  reference reaches `dma_free_pages()`, which may sleep, and takes
  `mgr->vm_lock`, a lock the ioctl path takes with interrupts enabled. This was a
  real bug, caught by `CONFIG_PROVE_LOCKING` before the scheduler existed here;
  `free_job()` now runs on the scheduler's workqueue, which is process context,
  so the rule is satisfied by construction.
- **Removal retires what the scheduler leaves behind.** `strela_job_fini()`
  calls `drm_sched_fini()`, takes whatever is running off the device, then
  walks the scheduler's pending list once: the job that had not finished (with
  one credit there is at most one) is failed with `-ENODEV`, and every job on
  the list is freed. 6.12's `drm_sched_fini()` cancels its free work and leaves
  those jobs where they are; newer kernels hand them to a `.cancel_job`
  callback, which is what the loop becomes on an upgrade. Jobs that never
  started are not removal's problem: entities are destroyed at `postclose`, and
  the module cannot be unloaded while a file is open.
- **Removal waits for a running timeout handler first.** `timedout_job()` ends
  with `drm_sched_start()`, which restarts the scheduler's work items. If that
  lands after `drm_sched_fini()` has stopped them, one runs once the run-queues
  are freed and dereferences NULL in `drm_sched_run_job_work()`. There is no
  benefit to the handler running at that point; it may simply already be
  running, and `drm_sched_fini()` only waits for it *after* stopping the work
  items. The timeout suite hit this under QEMU when the handler still signalled
  the fence itself, well before it restarted the scheduler. Now the fence is
  signalled inside `drm_sched_start()` and the window is a few instructions
  wide, but it is still there, so `strela_job_fini()` starts with
  `cancel_delayed_work_sync()` on the scheduler's `work_tdr`.

### D8 — Binding validation is a pure function
`strela_binding_check()` takes a size and a binding and returns 0 or `-EINVAL`,
with no locks, lookups or side effects, so KUnit can exercise it. It computes in
`u64` because the inputs are attacker-controlled `u32`s, and it enforces the
64 KiB column limit from H8 as well as the buffer bounds.

Only inputs have a stride: the UAPI gives them `struct
drm_strela_strided_binding`, while the config and the outputs use `struct
drm_strela_binding`, which has none. The check takes the strided form, and the
other two are checked with a stride of 1, which is what `count` contiguous
words are.

An input stride of 0 is sized as a stride of 1, because that is the byte count
the size register gets (`strela_input_size()`). For the buffer bounds it is
pessimistic, since the hardware then reads a single word (H11), but safe.

### D9 — Unused columns
Every binding names a buffer; a handle of 0 is rejected with `-ENOENT`. A
column that is not used gets any valid handle and a count of 0 at both ends,
which is how a kernel that uses fewer than four columns is expressed.

An earlier version accepted handle 0 as "unused" and programmed that column
with address 0. Address 0 is physical DDR, so if the DMA engine had ever touched
a zero-length column an output would have written there. Now the address
registers only ever hold addresses inside buffers the client owns, which is also
what the old char driver did (it wrote the region base with a zero count). H7
says the column is idle anyway; this makes the driver safe without relying on
it. It also removed the special case from `strela_binding_get()`,
`strela_hw_write_binding()` and the simulator.

With a count of 0 `strela_binding_check()` skips the stride limit, since the
hardware ignores that field (H12), but still requires the offset to be inside
the buffer, so the address register never points outside it.

`strela_submit()` in the tests keeps a small spare buffer and points every
binding the caller left zeroed at it. libstrela needs none: `strela_job_submit()`
gives all eight columns of every run the tensors buffer, so an unused member of
`strela_conf` is that handle with a count of 0.

The one arrangement that does not work is half a column: an output asking for
more words than its input sends never completes (H13). The simulator models
that, by leaving such a job for the timeout.

### D11 — Fences are sync_file fds, in and out
`DRM_IOCTL_STRELA_SUBMIT` returns the job's completion fence as a `sync_file` fd
in `out_fence_fd`, and takes another job's as `in_fence_fd` (-1 for none), which
becomes a dependency through `sync_file_get_fence()` and
`drm_sched_job_add_dependency()`. There are no sync objects and no flags: the
driver does not set `DRIVER_SYNCOBJ`.

The driver went from a returned fd to sync objects only, to keep
`get_unused_fd_flags()`, `sync_file_create()` and `fd_install()` out of it, and
back. With sync objects libstrela, which waits on an fd and reads the job's
status from it, needed three ioctls to submit (`SYNCOBJ_CREATE`, `SUBMIT`,
`SYNCOBJ_HANDLE_TO_FD`), and the export, the last of them, could fail with the
job already running. An fd also does what sync objects were there for, with
fewer calls:

- **A wait does not report failure; the status does.** `poll()` says only
  "signalled"; `SYNC_IOC_FILE_INFO` gives 1 or the job's negative errno
  (`-ECANCELED` after a timeout). Sync objects needed an export to a sync_file
  for this.
- **An fd works on any device.** A job on one device waits on a job of another
  by passing its fence fd; sync object handles are per open file and needed
  `HANDLE_TO_FD` then `FD_TO_HANDLE`.
- **A waiter that needs an fd**, such as IREE's proactor, has one.

What is given up is timeline sync objects, which nothing uses (see the
roadmap). Each fence in flight is an fd, which at libstrela's 16 jobs per
device is nowhere near any limit.

A submit succeeds or fails as a whole, and on error `out_fence_fd` is -1:

- **Everything that can fail runs before `drm_sched_job_arm()`,** the point
  after which the job must be pushed: getting the in-fence, and reserving the
  out fd, so running out of fds (`EMFILE`) queues nothing.
- **Except `sync_file_create()`,** which needs the fence, and the fence exists
  only once the job is armed: there is no making the file first and attaching
  the fence later (etnaviv has the same gap, and says so). On its `ENOMEM` the
  job is pushed anyway and the ioctl waits for its fence before returning the
  error. An error therefore always means that nothing of the submit is still
  running, which is what lets userspace free its buffers on any error.

A job in libstrela is then a slot with an fd: one `SUBMIT`, `poll()` and
`SYNC_IOC_FILE_INFO` to wait, `close()` to free.

### D13 — A job is a batch of runs
A submit carries one config and an array of up to `DRM_STRELA_MAX_RUNS` runs,
each the eight column bindings of one exec. `run_job()` loads the config and
programs run 0; each exec-done interrupt programs the next run's columns and
restarts exec, without touching the config (H9); the fence signals after the
last run. An IREE dispatch is one submit, whatever its number of workgroups.

Before, every workgroup was its own submit, and paid for it: a job and fence
allocation, nine buffer lookups, a CONFIG phase with its interrupt, a
`drm_sched` hand-off to start the next job, and seven syscalls in libstrela.
Now all of that is per dispatch. Config caching within a dispatch, and starting
the next exec from the interrupt, come with it, and the driver needed neither
a FIFO of its own nor a larger `credit_limit`.

Consequences:

- **Bindings are resolved once per buffer.** `strela_job_bo()` keeps one
  reference per distinct handle in an xarray, so a batch costs as many lookups as
  it names buffers (libstrela: two), not nine per run. One bad binding in any run
  rejects the whole submit.
- **The timeout bounds a run, not a job.** `drm_sched` times a whole job, and a
  long dispatch of short runs can exceed `STRELA_JOB_TIMEOUT_MS`. The timeout
  handler compares the current run with the one it saw last time: if it moved,
  the job is put back on the pending list and the timer rearmed, as
  `etnaviv_sched_timedout_job()` does. Only a run that makes no progress for a
  whole timeout resets the device, and it cancels the rest of the job.
- **A submit with no runs is a job that never reaches the device.** It goes
  through the scheduler like any other, and `strela_run_job()` signals its
  fence without touching the hardware. So it signals only after every earlier
  job on the file and after its in-fence, never ahead of them. An already
  signalled stub fence would have been simpler, but it would have broken that
  order. libstrela accepts an empty job too.

### D14 — Two CGRAs share one tensor buffer through PRIME
The board has two CGRAs, and the workgroups of a dispatch are independent, so
IREE splits each dispatch between them. A conf names words of the tensors
buffer by offset, and a GEM handle belongs to one open file, so the second
device has to name the **same** buffer: `strela_dev_init(which, owner)`, with
an owner that is not NULL, exports the owner's tensors buffer as a dma-buf (`PRIME_HANDLE_TO_FD`) and
imports it on its own file (`PRIME_FD_TO_HANDLE`). The import gets a handle;
`strela_job_submit` is unchanged.

The driver needed two changes:

- **A kernel address for imports.** `DRM_GEM_DMA_DRIVER_OPS_VMAP` replaces
  `DRM_GEM_DMA_DRIVER_OPS`, because the simulator's bypass copies through
  `vaddr`.
- **No segment size limit.** The import maps the whole buffer for the importing
  device as one 32 MB segment, past the 64 KB default, so probe calls
  `dma_set_max_seg_size(UINT_MAX)`. `DMA_API_DEBUG` on the x86 test kernel
  caught this.

Everything else was already there:
PRIME comes with `DRIVER_GEM`, the buffers are contiguous CMA with no IOMMU, so
the import's `dma_addr` is the same memory, and imports keep the helper's own
`free` (see `strela_gem_free`). No uapi change.

- **One owner.** Buffers are allocated, mapped and synced through the owner
  only. On a shared device the buffer calls give `BAD_ARG`, and
  `strela_buffer_to_ptr` aborts. A device cannot change owner without a deinit.
- **No second 32 MB allocation.** This also avoids the CMA fragmentation behind
  the occasional `ENOMEM` with two devices open.
- **Lifetimes.** The import holds the dma-buf, so the memory outlives the
  owner's handle for as long as a job on the shared device still runs. Deinit
  the shared device first all the same: the owner's buffers are what it names.
- **No fences between them.** The two halves of a dispatch are independent:
  IREE submits one job per device, then waits for both. `in_fence_fd` (D11)
  would order them if that ever mattered.

### D15 — Cycle counters go out through a tracepoint
`strela:strela_job_done` fires once per job that ran on the device, from the
completion interrupt, just before its fence signals:

```
dev=43c00000.cgra_axi_lite id=118 runs=22 ns=5521040 exec=527400 stall=0
```

- **`exec` and `stall`** sum `CNTR_EXEC` and `CNTR_STALL` (100 MHz cycles) over
  the job's runs. The hardware restarts both at every start, so
  `strela_hw_add_exec_counters()` reads them in the interrupt, before the next
  run starts. A simulated device has no counters and reports 0.
- **`ns`** is the time from `run_job()` to the interrupt. The event's timestamp
  minus `ns` is when the job started, which is what showing that two devices
  overlap needs.
- **`id`** is the scheduler's job id, the one `gpu_scheduler:drm_run_job` prints.
  Each device counts its own.

Why a tracepoint and not the alternatives:

- **A perf PMU** would give only system-wide totals, with no job boundaries.
- **DRM fdinfo** gives per-client totals. Neither shows one dispatch's two halves
  side by side.
- **A tracepoint** gives the per-job values with a timestamp, through tracefs or
  `perf record -e strela:strela_job_done`, and costs nothing while it is off.

**Only the jobs that start with the event on are counted.** `run_job()` records
whether the event is on in `job->traced`, and only those jobs read the
counters, two register reads per run. A job that was already running when the
event came on emits nothing, rather than a partial sum.

**Every kernel carries event tracing for this.** The board's defconfig has
`CONFIG_FTRACE` off, which compiles the tracepoint to nothing.
`tools/config/module.config` turns on `FTRACE` and `ENABLE_DEFAULT_TRACERS`, the
smallest tracer that brings in `TRACING`, and with it tracepoints and tracefs.
Any other tracer hides that option, so the x86 test kernel turns off
x86_64_defconfig's blktrace (`tools/config/x86_64.config`). The core suite checks
the event on the test kernels. `perf record` also needs a
`perf` binary on the board.

### D10 — Simulation is a mode of the same driver
`sim_dev_count=N` registers N platform devices with no device-tree node;
`strela_device.is_sim` is derived from the absence of that node, and the hardware
functions check it.

The simulated device is a work item on `system_unbound_wq`, not a timer.
`strela_sim_work()` runs one whole job — configure, then execute — sleeping out
each phase in `strela_sim_wait()` with up to 50% jitter so completion order is
not accidentally deterministic. Three consequences:

* **It runs in process context with no lock held**, which is what lets the exec
  phase copy data at all.
* **A job can be interrupted partway.** `strela_hw_reset()` raises `sim_abort`
  and wakes the worker; the exec phase waits once per column, so a reset lands
  between columns and leaves the output half written, like stopping a DMA engine
  mid-transfer. Because that reset is asynchronous, both callers must call
  `strela_sim_settle()` (a `cancel_work_sync()`) *before* signalling the fence —
  signalling is what lets `free_job()` run, and the worker still holds the job.
* **The worker runs both phases itself**, so `strela_hw_start()` queues it only
  for the config phase. Queueing on the exec phase would mean queueing the work
  item from inside its own execution.

Execution is a **bypass kernel**: every enabled column is copied from its input
to its output, honouring offsets, counts and the input stride, including a
stride of 0 repeating the first word (H11); a column disabled at either end is
skipped; the configuration is never read and nothing is computed. `drm_warn()` says so on every job, so no output of a simulated device
can be mistaken for something the CGRA produced.

The bypass does the cache maintenance a real DMA master would: invalidate before
reading a column, clean after writing one. Both are no-ops under QEMU, so this is
not for the test targets — it is for the simulator running on the PYNQ itself
(`insmod` with `sim_dev_count` to exercise the IREE stack without the CGRA),
where the caches are real and the copy would otherwise hand back stale data. It
is legal only because of the `DMA_BIDIRECTIONAL` allocation in D12.

This keeps one code path for both modes and makes everything except real DMA and
interrupts testable without an FPGA — including the whole IREE stack.

---

## 4. Concurrency rules

| Context | Code | May sleep? |
|---|---|---|
| process | ioctls, `strela_job_fini` | yes |
| hard IRQ | `strela_irq_handler` → `strela_job_phase_done`, which also starts the next exec | no |
| unbound workqueue | `strela_sim_work` → `strela_job_phase_done` (simulation) | yes, but not inside `phase_done` |
| scheduler workqueue | `run_job`, `free_job` | yes |
| timeout workqueue | `timedout_job` | yes |

- `sdev->lock` (a spinlock, taken with `_irqsave`) protects the active job and
  doubles as every hardware fence's lock.
- Never call a `dma_fence_*` function that takes `fence->lock` while holding
  `sdev->lock`; use the `_locked` variant.
- Never free GEM objects or DMA memory from the completion interrupt (D7).
- `sdev->active` is set by `run_job()` and cleared by the completion interrupt
  or by `strela_job_abort()` (timeout and removal). A job must be off
  `sdev->active` before anything finishes or frees it.
- `job->phase` is only meaningful while the job is active.
- The address and size registers are written with `writel_relaxed`, and only
  the `CTRL` commands use `writel`. On this Cortex-A9 with its PL310, each
  `writel` is a full barrier. The barrier of the command's `writel` orders the
  register writes and every CPU write to memory before the device starts.

---

## 5. Testing

Three layers, all runnable without hardware:

1. **KUnit** (`#if IS_ENABLED(CONFIG_KUNIT)` at the end of the driver) for pure
   logic: binding validation and register encoding. Runs at module load and
   reports TAP to dmesg.
2. **Userspace tests** (`tests/test_strela2.c`) for everything needing real
   ioctls, fds and processes. TAP output via the kernel's `kselftest.h`.
3. **QEMU harness** (`tools/run_qemu.sh` plus the static init in
   `tests/qemu_init.c`) which boots a kernel with an initramfs, loads the module
   and runs the suites.

Because parameters are load-time only (D6), the harness loads the module once
per suite, each time with that suite's parameters:

| Suite | Module parameters | Covers |
|---|---|---|
| `core` | `sim_dev_count=2` | basic submit, the bypass copy, input strides, ordering, buffer lifetime, bad and zero handles, idle bindings, the fence fd being close-on-exec, a starved output, batches (every run executed, a starved run, a bad run, an empty batch), the `strela_job_done` event (once per traced job, with its run count, plus the simulated delay or, on the CGRA, nonzero exec cycles; skipped without tracefs), a buffer imported from the other device, two processes |
| `queue` | two devices, `sim_job_delay_us=100000` | async submit, device independence, in-fence fds across devices, a bad in-fence, a batch longer than the timeout, an empty batch waiting for the job ahead of it, and leaving work in flight for teardown to fail |
| `timeout` | `sim_job_delay_us=900000` | jobs exceeding the 500 ms timeout |
| `library` | `sim_dev_count=2` | libstrela on top of the driver, including a shared device running half a batch on its owner's buffers |
| `allocator` | `sim_dev_count=1` (unused) | libstrela's free list alone: random allocations at alignments up to a page, checked for overlaps and for coalescing back into one block. `test_strela2 allocator <seed>` replays a run |

Reloading between suites also exercises unload, and the `queue` suite ends by
deliberately leaving jobs queued so that removal has something to retire.

Two targets:

```sh
tools/run_qemu.sh              # the board kernel, emulated (~40 s)
ARCH=x86_64 tools/run_qemu.sh  # native + KVM, with KUnit and the debug options (~5 s)
```

The x86 kernel (`tools/build_kernel.sh x86_64`) lives in its own git worktree of the
same commit, because an `O=` build refuses a dirty source tree and the ARM kernel
is built in-tree. It enables `PROVE_LOCKING`, `DMA_API_DEBUG`, `KMEMLEAK`,
`UBSAN` and `KUNIT`; `DRM_GEM_DMA_HELPER` is pulled in via `COMPILE_TEST` plus
`DRM_LOGICVC`, so no Kconfig patch is needed.

**Known benign warning**: `DMA-API: ... device driver failed to check map error`.
`dma_alloc_pages()` registers its debug entry as `MAP_ERR_NOT_CHECKED` and only
`dma_mapping_error()` clears it, but the allocation API's contract is to check the
returned pointer, which the GEM helper does. It fires for every
`dma_alloc_noncoherent` user with `CONFIG_DMA_API_DEBUG`.

---

## 6. Still pending

Roughly in the order I would do them.

1. **Per-job pre/post sync.** The flush and invalidate ranges should ride along
   with the job and be applied by the driver around execution, which is where
   IREE's `stream.cmd.flush` should eventually land, instead of a separate ioctl
   round trip.
2. **Timeline sync objects.** Fences are one-shot sync_file fds (D11). Timeline
   sync objects would be the next step if IREE's timeline semaphores start
   mattering more than one-shot fds.
3. **Runtime side of the IREE flush work.** `hal.command_buffer.flush_buffer`
   exists in the compiler but has no runtime export, so any module using it fails
   to load. See the IREE-side notes.
4. **Fence lifetime versus device lifetime.** `fence->lock` points into
   `strela_device`. A sync_file fd can outlive the device, and
   `dma_fence_default_wait()` takes that lock even for an already-signalled fence.
   A per-job lock would close it.
5. **Submission is unbounded.** See D5: nothing limits how much a client can
   queue, so a submit loop can pin arbitrary memory. A byte budget rather than a
   job count would be the honest bound.
6. **Config caching across jobs.** Within a job the config is loaded once (D13).
   Across jobs, a job whose configuration is already loaded could skip CONFIG
   too: keep the last loaded config (object, offset, size) in `strela_device`,
   start such jobs straight in EXEC, and forget it in `strela_hw_stop()`, on
   timeout, and on `STRELA_GEM_SYNC` of that object.
7. **`queue_dealloca` and friends in the IREE HAL driver** are still
   `UNIMPLEMENTED`, and `dispatch`/`copy_buffer`/`queue_execute` there are no-ops.
8. **Error reporting per job.** The hardware may be able to report how many words
   each output wrote, or an overflow bit; nothing is read back today.
9. **Performance counters.** `CNTR_EXEC` and `CNTR_STALL` go out through the
    `strela_job_done` tracepoint (D15). `CNTR_CONF` is still unread, and
    `CNTR_STALL` has read 0 on every run measured so far, so what it counts is
    unknown. None of them feed IREE's profiling hooks yet.

---

## 7. Open hardware questions

1. ~~Can the I/O registers be reprogrammed and exec restarted **without**
   `LOAD_CONFIG`?~~ Yes, measured: H9.
2. Does the hardware report per-output word counts, or an error/overflow bit?
3. ~~Does `EXEC_DONE` fire only when every output has reached its count?~~
   Yes, measured: H13.
4. What exactly do `OUT_ARB_HOLD` and `RESET_DMA` do, and is `RESET_DMA` a safe
   recovery from a hung job?
5. ~~Is a zero-size column genuinely inert, address included?~~ For writes
   yes (H7), and D9 no longer depends on it.
6. Is the 64 KiB per-column limit real? Transfers up to it work (H8); nothing
   larger has been tried, because the driver refuses it.
7. The block design has two CGRAs but `pl_gold.dts` lists only
   `cgra_axi_lite_0`. Should the second be exposed?
