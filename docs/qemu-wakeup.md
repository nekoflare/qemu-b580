# QEMU sleeps through a wakeup

What's behind a USB stick that UEFI can't read now and then: a mistake of QEMU's,
found with this card, but not the card's. This is for whoever wants to report it,
or mend it. It's probably the same as QEMU's issue 4581 (commands to a TPM that
are lost, with OVMF, since 10.2), where the cause isn't said.

Seen with 11.1.4 on Linux 7.3, KVM, liburing 2.15, OVMF 202611, by the
distribution's build and by one of our own from the release's sources. The code is
the same in QEMU's master of 24 December 2026, and has been there since 10.2
(`fdmon_io_uring_gsource_prepare()`; 10.1 has none).

## What one sees

The guest submits a read of a disk. QEMU's worker thread reads it at once, and
says so by the main AioContext's eventfd. The main loop goes on sleeping in
`ppoll()`, with minutes to go, until something else wakes it. OVMF's driver for USB
storage waits 5 seconds, cancels the command, and the stick is "Not Found". Any
signal, or a debugger that attaches, sets it going again.

## Why

With io_uring the main loop doesn't have the eventfd among the descriptors of its
`ppoll()`, but the ring's, and in the ring an `IORING_OP_POLL_ADD` for the eventfd.
That's for one event: after it, `process_cqe_aio_handler()` in
`util/fdmon-io_uring.c` puts a new one into the submission queue. It's submitted
the next time round: by `fdmon_io_uring_gsource_prepare()` in the main loop, or by
`fdmon_io_uring_wait()` in `aio_poll()`.

A vCPU's thread that has the BQL may call `aio_poll()` on the main AioContext as
well, while the main loop sleeps:

1. The main loop is in `ppoll()`. Its `gsource_prepare()` is behind it.
2. The guest writes to the flash UEFI has its variables in. `pflash_cfi01.c` writes
   that to its file with `blk_pwrite()`, which waits for the end by `aio_poll()`, in
   the vCPU's thread.
3. The eventfd is signalled, and the poll's completion is in the ring. Both threads
   wait for it. If the main loop is first, it goes round, and all is well. If the
   vCPU's thread is, it takes the completion out, and queues the new `POLL_ADD`.
   The main loop finds nothing in the ring, and sleeps on.
4. The write has ended, so nobody calls `aio_poll()` again. The new `POLL_ADD` is in
   the queue, but not submitted.
5. Whatever comes now by `aio_notify()`, as the end of the next read by the thread
   pool, writes to an eventfd that nobody watches.

It's in the system calls, by `strace` (7 is the main AioContext's ring, 6 its
eventfd):

```
main    42.500377 ppoll([{fd=4}, {fd=7}, {fd=8}], 3, {tv_sec=594, ...}
vCPU    42.500924 io_uring_enter(7, 1, 1, IORING_ENTER_GETEVENTS|...) = 1      a write to the flash
vCPU    42.501219 read(6, "\10\0\0\0\0\0\0\0", 512) = 8                         its completion, taken here
main    42.501437 ppoll([{fd=4}, {fd=7}, {fd=8}], 3, {tv_sec=594, ...}         restarted by the kernel, asleep
worker  42.505494 pread64(12<stick.img>, ..., 512, 0) = 512                    the guest's read of the disk
worker  42.505557 write(6, "\1\0\0\0\0\0\0\0", 8) = 8                          "it's there"
main    45.260984 <... ppoll resumed>                                         by the SIGTERM that ended QEMU
```

2ae361ef ("aio-posix: notify main loop when SQEs are queued") is there, and doesn't
help: it's for what `aio_add_sqe()` queues, and it wakes the main loop by this very
eventfd. Nor does 961fcc0f, which looks into the ring after `ppoll()`.

## How often

Boots of a small stick by OVMF, 2 vCPUs, on a computer with other work to do
(`-device qemu-xhci -device usb-storage`; two of the firmware's reads are right after
a write to the flash). The first five took turns, ten boots each; the last was run
before them:

| | boots | bad |
|---|---|---|
| no card at all | 40 | 9 |
| QEMU's own `bochs-display` instead | 40 | 4 |
| the card | 40 | 12 |
| the card without its option ROM | 40 | 9 |
| the card without a monitor | 40 | 5 |
| the card, and `io_uring_setup` refused to QEMU | 40 | 0 |

A program that writes a variable before each of 60 reads (`tests/stick/stick.c`)
fails at every boot, with or without the card: `PLAIN=1 NO_CARD=1 tests/stick.sh`.
With io_uring refused, 60 boots of 60 went well.

It's a race, so how often it comes depends on what else the computer does: once, when
it had little to do, 25 boots without the card went well one after another. An
operating system's own image (Limine, a stick of 5 GB), with the card, both ways in
turn: 5 bad of 20 with io_uring, none of 20 without.

## What mends it

Submitting the new `POLL_ADD` in `fdmon_io_uring_wait()` if the main loop is asleep,
which bit 0 of `notify_me` says (`aio_ctx_prepare()` sets it, `aio_ctx_check()`
clears it), instead of the `return process_cq_ring(ctx, ready_list);` at its end:

```c
    ret = process_cq_ring(ctx, ready_list);

    /* A vCPU's thread may be here while the main loop sleeps, which has been in gsource_prepare() before that. */
    if ((qatomic_read(&ctx->notify_me) & 1) && io_uring_sq_ready(&ctx->fdmon_io_uring)) {
        int submitted;
        do {
            submitted = io_uring_submit(&ctx->fdmon_io_uring);
        } while (submitted == -EINTR);
    }
    return ret;
```

The same sources, built with and without that, by the program above: with it all of
13 boots went well, without it none of 3. It wakes the main loop once more than
needed after such a write, as the eventfd is still to be read then. QEMU's people
may know a better place.
