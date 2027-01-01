Rockchip RGA Rewrite ABI
========================

Scope
-----

The rewrite registers ``/dev/rga`` when ``ROCKCHIP_RGA_REWRITE`` is enabled
and the BSP RGA drivers are disabled.  It implements the supported subset of
the current RK3588 ``librga`` ABI for the RGA3 ``3.0.76831`` and RGA2E
``3.2.63318`` cores.

This document describes the userspace contract.  Internal locking, recovery,
KUnit coverage, and implementation history are intentionally kept out of it.
Ioctl numbers, structure layouts, field widths, and enum values remain the
fixed definitions in the public RGA UAPI headers.

Ioctls
------

The native and compat entry points use the same fixed-width parser.

.. list-table::
   :header-rows: 1
   :widths: 34 66

   * - Operation
     - Behavior
   * - ``RGA_GET_VERSION``
     - Copies a 16-byte ``major.minor`` string for the first bound core, or
       ``"0.00"`` when no core is bound.
   * - ``RGA2_GET_VERSION``
     - Legacy RGA2 query.  An absent RGA2 core returns ``-EFAULT``; success is
       positive, matching BSP/librga.
   * - ``RGA_IOC_GET_HW_VERSION``
     - Reports the validated RGA2E/RGA3 tuples and returns positive success.
   * - ``RGA_IOC_GET_DRVIER_VERSION``
     - Reports ``1.3.11`` and returns positive success.  The misspelled public
       command name is retained.
   * - ``RGA_IOC_IMPORT_BUFFER``
     - Imports session-owned DMA-BUF or userspace virtual buffers.  Writes a
       handle into each entry of the pool and returns the last one, which is
       positive, or 0 for an empty pool.
   * - ``RGA_IOC_RELEASE_BUFFER``
     - Releases handles.  Requests and jobs keep their references.
   * - ``RGA_IOC_REQUEST_CREATE``
     - Creates a session request, writes its positive ID to the argument, and
       returns 0.
   * - ``RGA_IOC_REQUEST_CONFIG``
     - Checks tasks and acquire fences without submitting work or exporting a
       release fence.
   * - ``RGA_IOC_REQUEST_SUBMIT``
     - Submits and consumes the request.  Its ID is immediately reusable.
   * - ``RGA_IOC_REQUEST_CANCEL``
     - Releases a request ID that no submit has consumed.
   * - ``RGA_BLIT_SYNC``
     - Legacy synchronous submission.
   * - ``RGA_BLIT_ASYNC``
     - Legacy asynchronous submission; publishes ``out_fence_fd``.
   * - ``RGA_CACHE_FLUSH``, ``RGA_FLUSH``, ``RGA2_FLUSH``,
       ``RGA_GET_RESULT``, ``RGA2_GET_RESULT``
     - BSP-compatible no-ops returning success.

``RGA_IMPORT_DMA`` and ``RGA_RELEASE_DMA`` are recognized but return
``-EINVAL``.  Use the modern import/release ioctls.  Unknown commands also
return ``-EINVAL``.

Buffers and addresses
---------------------

Imports are owned by the open file session.

DMA-BUF
  The ABI value must fit exactly in a nonnegative ``int`` fd.  The mapped
  attachment must cover the complete imported DMA-BUF as one byte-contiguous
  span in the 32-bit RGA command-address aperture.  Multiple mapped entries
  are accepted only when their DMA addresses are byte-adjacent.  A genuinely
  gapped mapping is representable through an eligible RGA2 page table; it must
  force that RGA2 core mask because a later RGA3 mapping rejection is not
  retried on RGA2.

  RGA2 reaches only the first 4 GiB.  The kernel bounces what lies above, but
  no piece larger than 256 KiB.  A task with a DMA-BUF that cannot be mapped for
  RGA2 goes to an RGA3 core if its core mask and its profile allow that.
  Otherwise RGA2 works on a copy, and when the task has ended, the driver writes
  the cache lines that the engine has changed back into the DMA-BUF.  The copies
  of one task may take 256 MiB; beyond that, or without free memory, the job
  fails with ``-ENOMEM``.  It fails with ``-EIO`` if the exporter gives the CPU
  no access to the memory, either.

Userspace virtual address
  Pages are long-term pinned and synchronized around hardware access.  When
  the ordinary DMA mapping is gapped, an RGA3 core with an IOMMU may receive a
  driver-owned contiguous IOVA.  Mapping is deferred until a job has selected
  and powered its core, and is retired before that core is powered off.  RGA2
  uses its page-table path when the mapped pages are representable.  CPU writes
  made between jobs remain visible; final release does not overwrite CPU-owned
  data; and cache maintenance or shadow copyback does not alter bytes outside
  an unaligned imported range.

Legacy direct buffers
  MMU-backed DMA-BUF fd and userspace-virtual channels are supported through
  temporary job-owned imports.  The current wire format has no explicit
  discriminator: a nonzero primary address no larger than ``INT_MAX`` is
  interpreted as a DMA-BUF fd, so fd-shaped low virtual addresses are not
  supported.  Direct physical-address channels are rejected.

A request may mix DMA-BUF and USERPTR channels only when every page pinned
for each USERPTR channel is anonymous.  Anonymous pages come from no DMA-BUF
exporter reachable on this platform, so overlap is excluded without having to
prove it across the exporter boundary.  A USERPTR channel backed by anything
else -- a file mapping, shmem, or a mapped DMA-BUF -- keeps the whole request
rejected, because overlap then cannot be proved either way.

USERPTR channels with the same backing share one import.  A task is rejected
when a destination plane partly overlaps another of its USERPTR planes; tasks
of one request may overlap each other, because they run in turn.  Source and
pattern pages are only read: the driver never writes them back.

Import and release pools contain at most 40 entries; larger pools return
``-EFBIG``.  Import is transactional, including copyout rollback.  Release is
sequential: if a later handle is invalid, earlier handles in that call remain
released.  A released handle may stay mapped while a request or job retains
it.  Modern physical-address import types return ``-EOPNOTSUPP``.  A DMA-BUF
fd value that cannot be represented losslessly returns ``-EINVAL``.

The driver publishes no DMA-BUF reservation fences.  It waits for those of the
exporter itself, for example while that moves the buffer, but not for those of
other users.  Callers must serialize buffer reuse themselves, using explicit RGA
acquire/release sync files where applicable.

Handle-mode planes
------------------

``uv_addr`` is the explicit-plane discriminator.

- ``uv_addr == 0`` means one imported handle.  UV/V addresses are derived from
  the validated image layout.  A lone nonzero ``v_addr`` is treated as a
  librga placeholder and cleared.
- ``uv_addr != 0`` supplies an explicit UV handle.
- A nonzero ``v_addr`` is an explicit V handle only when ``uv_addr != 0``.

Every required plane and active rectangle must fit its retained import.
Compressed and tiled images are sized from their render-mode layout, including
headers and payloads.

Requests, jobs, and fences
--------------------------

A request is only an ID.  Every ``REQUEST_SUBMIT`` brings its own tasks,
Gaussian coefficients, handles, and acquire fences, and runs exactly those.
``REQUEST_CONFIG`` resolves the same input the way a submit would, reports the
result, and keeps nothing: buffers and fences are not held between the two
calls.  It accepts a profile that no backend supports; profile validation
occurs at submission.  The ID, task pointer, and task count must be nonzero or
``-EINVAL`` is returned.  At most 256 tasks are accepted; a larger request
returns ``-EFBIG``.  ``sync_mode`` must be ``RGA_BLIT_SYNC`` or
``RGA_BLIT_ASYNC``; anything else returns ``-EINVAL``.

``REQUEST_SUBMIT`` removes the ID under the same hold of the session lock that
found it, so the ID may then be reused without the old submit removing the new
request.  A submit that fails preparation, and every ``REQUEST_CONFIG``, leaves
the ID live.  CREATE copyout failure leaves no ID, and CANCEL of an unknown ID
returns ``-EINVAL``.

Synchronous jobs return the final completion status.  Asynchronous jobs return
a sync-file release fence and signal it with the final status.  Fence fd
publication is atomic with respect to userspace copyout: a copy fault cannot
close or expose an unrelated fd.  Modern requests receive it in
``release_fence_fd``; legacy async blits use ``out_fence_fd`` and otherwise
preserve the caller's request fields.  Each job has an independent fence
timeline, so merging out-of-order jobs cannot collapse their completions.
For a ready async job, dispatch may begin before the fence number is copied
out.  Therefore ``-EFAULT`` during that copyout means no fd was published, but
does not guarantee that the blit did not execute.

Acquire fences are retained by the job.  When
``feature.user_close_fence == 0``, the driver closes the submitted acquire-fd
after taking its own fence reference; when it is set, userspace retains close
ownership.  Synchronous submission waits for an unsignaled acquire fence;
only a fatal signal ends that wait early.
Asynchronous submission publishes its release fence while the acquire fence is
pending and dispatches later.  An already-signaled successful acquire fence
takes the ready path.  A negative acquire-fence result becomes the job result.
A request that no core supports is refused by the submit.  If its acquire fence
is still pending, though, it becomes a job that fails with ``-ENODEV``, which an
asynchronous caller hears of from the release fence.
Kernel-owned acquire fds are closed on both success and preparation failure.
An acquire fd of zero means that no acquire fence was supplied, in the legacy
``RGA_BLIT_SYNC``/``RGA_BLIT_ASYNC`` ``in_fence_fd``, in the request-level
``acquire_fence_fd`` and in the task-local ``in_fence_fd`` of a modern request
alike.  The BSP imports only positive descriptors, and librga leaves these
fields zero-initialized.  Asynchronous replies preserve the caller's zero.

Closing ``/dev/rga`` prevents new work, cancels acquire-blocked work, removes
queued work, recovers active work, signals outstanding release fences, and
then releases requests and imports.  Close completes unfinished work with
``-EFAULT``; hardware removal uses ``-ENODEV``.  If reset cannot prove that an
active DMA master stopped, close/unbind retries while retaining the active job,
mappings, command storage, power, and unsignaled release fence.

Scheduling
----------

Tasks are validated against the selected backend before hardware starts.
Without a forced mask, the exact compatible core choice is implementation
defined; the current scheduler balances load, prefers RGA3 on equal load, and
rotates ties between cores of one class.  BSP core-mask bits are honored:

=========  ================
Bits       Class
=========  ================
``0x1``    RGA3 core 0
``0x2``    RGA3 core 1
``0x4``    RGA2 core 0
``0x8``    RGA2 core 1
=========  ================

Work is never rerouted outside a forced mask; a mask with no present compatible
core fails.  Priorities are clamped to 0..6.  Higher nonzero priority precedes
lower queued priority, and displaced work ages toward 6.  One job runs per
core.  Multi-task requests are validated as a whole and run serially under one
completion/fence; individual tasks may use different compatible core classes.

A reset failure quarantines the core.  So does a recovery reset after which the
core's IOMMU cannot be put back into translation: that reset has stopped DMA,
so the recovered job completes with its own result and its resources are
released, but the core takes no further work.  A quarantined core's queued jobs
and acquire-blocked work that no longer has a compatible core complete with
``-EIO``.  Removal prevents
new admission, aborts queued/active work after proving DMA quiescence, and
allows reprobe to reuse the vacant public core bit.

System sleep pauses a core without removing it.  Already admitted asynchronous
work that becomes runnable while a compatible core is suspended, such as the
next task of a multi-task request or a job whose acquire fence signals, stays
queued on that core and starts when the core resumes.  If the core fails to
resume, the work queued on it completes with ``-EIO`` and the core takes no
further work until a later resume succeeds.

Supported operation profiles
----------------------------

These tables summarize the accepted RK3588 profiles.  The format lists and the
constraints below are part of the boundary; fields not used by a listed
profile must be zero/default.

====================  ========================================================
RGA3                  Supported subset
====================  ========================================================
Raster formats        RGBA/RGBX/BGRA/BGRX/ARGB/XRGB/ABGR/XBGR 8888;
                      RGB/BGR 888 and 565; YVYU/VYUY/YUYV/UYVY 422; YCbCr and
                      YCrCb semiplanar 420/422 8-bit and 10-bit.  ARGB/XRGB/
                      ABGR/XBGR are input-only.
Raster operations     Crop, destination offset, scale, format conversion,
                      interpolation selectors, rotate, and mirror.  Source
                      YUV422 cannot rotate 90/270 degrees.
AFBC16x16              The RGB and semiplanar formats above, except packed
                      YUV422.  ARGB/XRGB/ABGR/XBGR remain decode-only.
Tile8x8               Simple raster/tile/tile copies of semiplanar YCbCr/YCrCb
                      420/422 8-bit or 10-bit; no alpha, pattern, or color key.
CSC                   Native limited/full-range selector modes.  Full-CSC
                      compatibility is only ``full_csc.flag`` enabled,
                      ``yuv2rgb_mode == (3 << 2)``, RGB source, and YUV
                      destination; the coefficient block is ignored and
                      native BT.709 limited conversion is used.
Alpha                 A+B composition for the listed RGB and semiplanar paths.
                      Pattern blend requires alpha, equal pattern/destination
                      size, and no pattern-image or main-image transform.
                      With a destination offset, the source or the pattern
                      must have the destination's size and at least its
                      offset, by a multiple of four pixels.  That image is
                      read from as far above and left of its window, so the
                      destination there is overwritten from it.  If both
                      qualify, it is the one the blend mode puts underneath.
                      Porter-Duff:
                      SRC, DST, SRC_OVER, DST_OVER, SRC_IN, DST_IN, SRC_OUT,
                      DST_OUT, SRC_ATOP, DST_ATOP, XOR, and CLEAR.
Color key             Two-image raster RGB only.  Normal and inverted
                      selectors intentionally use the same BSP top-key rule.
Border/copy splice    Nonoverlapping same-buffer mirror copies and serial
                      destination-rectangle splice tasks.
====================  ========================================================

====================  ========================================================
RGA2E                 Supported subset
====================  ========================================================
Raster formats        8888/888/565/5551/4444 RGB families; packed YUV422;
                      planar and semiplanar YCbCr/YCrCb 420/422; semiplanar
                      444; Y400; compact 10-bit semiplanar input.  Packed
                      YUV420, Y4, and Y8 are output-only.
Raster operations     Crop, offset, scale, conversion, interpolation, rotate,
                      mirror, supported full-CSC RGB-to-YUV/gray, and Y4/Y8
                      dither.  BPP formats are not raster bitblit inputs.
Fill                  RGB and supported 8-bit planar, semiplanar, and packed
                      YUV.  YUV fill requires a valid RGB-to-YUV mode in
                      ``yuv2rgb_mode`` bits 2..4.
Palette               Two-command LUT update then conversion.  Modes 0..3 map
                      BPP1/2/4/8 (or Y400 for mode 3) through an optional
                      16x16 RGBA8888 LUT into a supported RGB destination.
Special operations    RGB mosaic; ROP2 AND, OR, NOT_DST, NOT_SRC, XOR, and
                      NOT_XOR; 3x3 RGB Gaussian blur; RGB NN quantize;
                      RGBA5551 alpha bitmap; fixed-width RGB OSD; RGBA color
                      key; and pre-interrupt on an otherwise supported job.
====================  ========================================================

Gaussian, quantize, color-key, alpha-bitmap, OSD, and palette conversion use
raster images with the profile-specific same-size/no-transform limits.  ROP
uses same-format, same-size raster RGB source/destination requests and accepts
the ordinary RGA2E rotate/mirror transforms; 90/270-degree requests use
librga's pre-swapped destination-window wire form.  Line-only RGA2
pre-interrupts do not complete a job.

Format rules
------------

- Raster and tile semiplanar 10-bit ``vir_w`` is a byte stride.  FBC ``vir_w``
  remains a pixel count.  ``act_w`` and offsets are pixels.
- YUV rectangles and plane offsets must obey the format's chroma alignment.
  Packed 4:2:2 rectangles start and end on an even pixel.
- RGA2E writes RGBA/BGRA 5551 and 4444 but cannot read them; it reads the
  ARGB/ABGR forms.
- RGA3 active windows must meet the RK3588 68x2 floor and per-axis 1/8x..8x
  scale range.  Eligible jobs may fall back to RGA2E, whose floor is 2x2 and
  range is 1/16x..16x.
- An RGA2E destination active window is at most 4096x4096; its offset may
  still place it anywhere inside the 8192x8192 canvas.  A larger BITBLT
  destination is eligible for RGA3 only.  RGA2E-only operations (color fill,
  palette, and any request pinned to an RGA2 core) outside the RGA2E floor,
  destination, or scale limits are rejected rather than programmed.
- In-place work is limited to explicitly supported nonoverlapping mirror/border
  copies, RGA2 mosaic, and destination-update blend/color-key profiles.

Not supported or guaranteed
---------------------------

- Direct physical-address execution.
- Waiting for a release fence, in another driver, while holding the reservation
  lock of one of the job's DMA-BUFs.  The job needs that lock to unmap the
  buffer before it signals.
- Secure/protected-buffer semantics are not guaranteed.
- Mixed DMA-BUF/USERPTR requests whose USERPTR side is not wholly anonymous.
- Genuinely gapped RGA3 DMA-BUF attachments.
- RFBC64x4 and AFBC32x8 execution on RK3588; AFBC32x8/RFBC destination modes;
  packed-YUV FBC; compressed in-place writeback.
- General pattern, mask, ROP4, per-channel rotation, arbitrary full-CSC,
  arbitrary OSD/Gaussian/quantize combinations, or operation modes not listed
  in the support tables.
- In-place scale, conversion, or rotation.

Error behavior
--------------

Legacy blit ioctls preserve the internal validation errno, commonly
``-EOPNOTSUPP`` for an unsupported profile.

After structural request validation succeeds, CONFIG preparation and SUBMIT
preparation/profile failures are normalized to the BSP wrapper's ``-EFAULT``.
A rejected mixed-provenance modern preparation is therefore observed as
``-EFAULT``.  The underlying cause remains in rewrite debug events.

Hardware/lifecycle results include ``-ENODEV`` for lost hardware, ``-EIO`` for
IOMMU fault, a DMA-BUF out of RGA2's reach or work rejected by a quarantined
core, ``-EBUSY`` for a watchdog timeout that did not latch completion, and
``-EACCES`` for decoded RGA2 command errors.  A watchdog that finds a latched
completion returns that IRQ result.  Session teardown signals unfinished async
work with ``-EFAULT``.

Failure paths release resources only after the job is known not to be active.
If reset does not prove DMA quiescence, DMA-visible resources and the active
job are retained while stop is retried.  An async fence-copyout fault is the
documented exception to submission rollback: no fd is installed, but already
admitted work may execute.

The USERPTR pages that all sessions together have pinned are limited to the
module parameter ``userptr_pin_limit_mb``, 1024 MiB unless changed.  An import
beyond that fails with ``-ENOMEM``.  There is no per-session quota, and nothing
else is limited beyond the per-ioctl limits above: DMA-BUF imports, requests,
acquire-blocked work, and unconsumed jobs can grow until explicit release,
cancel, completion, or close.

Debugging
---------

``/sys/kernel/debug/rk_rga_rewrite`` exposes counters, recent ``events``, and
``trace_mask``.  Important live gauges include ``import_count`` for all imports
that exist, those behind handles as well as the temporary ones of jobs,
command/fence/job counters, per-core scheduling and timing, IOMMU faults,
timeouts, recovery failures, USERPTR boundary shadows, copies of DMA-BUFs for
RGA2 (``stage_*``), and ``route_b`` fallback activity.

Debugfs is diagnostic and is not a stable userspace ABI.
