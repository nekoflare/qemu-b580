# What Linux's xe still wants, by part

By file and line of 7.3's `drivers/gpu/drm/xe`. What's done is taken out.
Without the media GT (`tests/linux.sh NAME 60 configfs.gt_types_allowed=primary`)
the driver goes on with the main one alone: that's the way to try the first
half before the second is there.

## The GT

- The media GT's `PVC_GUC_TLB_INV_DESC0` and `1` (`0x38cf7c`, `0x38cf80`), as
  the main one's: `xe_ggtt.c` has both GTs forget the GGTT before GuC is there.

## GuC

xe has **two**: the media GT has one of its own, the same firmware file, at
`+0x380000`. So `struct guc` had better be one of two from the start. Of the
media one's:

- Registers `0x38c000...`, `0x380d08`, `0x38c1dc`, as the main one's.
- Messages by registers aren't at the same place: `MED_VF_SW_FLAG(n)`
  `0x190310 + 4n`, and `MED_GUC_HOST_INTERRUPT` `0x190304` rings
  (`regs/xe_guc_regs.h`; `xe_guc.c` `xe_guc_mmio_send_recv`).
- Its interrupt is `GT_INTR_DW0`'s bit 24 (`INTR_MGUC`), class 4 (other),
  instance 16 (`OTHER_MEDIA_GUC_INSTANCE`); enabled by the same bits of
  `GUC_SG_INTR_ENABLE` as the main one's, masked by the lower half of
  `GUC_SG_INTR_MASK` (`xe_guc.c` `guc_enable_irq`).
- Its engines are vcs0, vcs2, vecs0, vecs1 (below).
- HuC: `DMA_CTRL` with `HUC_UKERNEL` (bit 9) in place of `UOS_MOVE` copies
  HuC's firmware (`xe_huc_upload`, before GuC's), action `0x4000`
  AUTHENTICATE_HUC has it checked, and `HUC_KERNEL_LOAD_INFO` (`0x38c1dc`)
  bit 0 says so within 100 ms.

And of both:

- It's loaded twice: `xe_guc_min_load_for_hwconfig` first, with a smaller ADS
  and only messages by registers (`0x4100`, the main GT's), then reset and
  loaded again. HuC and everything else survive that.
- SLPC's shared page: `0x3003` with event RESET (0) and the page's GGTT
  address: `header.global_state` (`abi/guc_actions_slpc_abi.h`) has to say
  RUNNING (3) within 5 ms, or xe gives up. QUERY_TASK_STATE fills in
  `task_state_data.freq`. Event numbers are in bits 15:8.
- `0x3004` SETUP_PC_GUCRC, `0x550c` SET_DEVICE_ENGINE_ACTIVITY_BUFFER,
  `0x550d`, `0x0506` GLOBAL_SCHED_POLICY_CHANGE, `0x509`, `0x4000`,
  `0x5507` CLIENT_SOFT_RESET (unload), `0x30` are sent besides those
  TypeScriptOS's driver sends.

## The engines

- xe's first job on each class (`xe_gt.c` `xe_gt_record_default_lrcs`) is a
  batch by the GGTT that reads, changes and writes registers by `MI_MATH`
  and `MI_LOAD_REGISTER_REG` (`emit_wa_job`), then an empty one on another
  context, after which the first one's image must be saved: xe copies it.
- Loading a context ends with the batch its image names at word `0x12`
  (`BB_PER_CTX_PTR`, bit 0: it's there): by the GGTT, before the ring
  goes on. xe has every context's store `ENGINE_ID` and write 1,
  which means "it runs", over `CTX_TIMESTAMP` in the image (`xe_lrc.c`
  `setup_utilization_wa`), so saving has to put the real count back, or a job
  that ended is thought to run for ever. The timestamp counts while a context
  runs, at `RING_TIMESTAMP`'s rate; jobs copy it (`emit_copy_timestamp`:
  `MI_STORE_REGISTER_MEM` with `MI_SRM_ADD_CS_OFFSET`) and time out by it.
- On Xe2 the contexts have indirect rings in no case (`has_indirect_ring_state`
  is Xe3p's); `INDIRECT_CTX` (word `0x14`) is used only for what configfs asks.
- Rings have: `MI_ARB_CHECK` with bit 8 (the preparser), `MI_ARB_ON_OFF`,
  `MI_STORE_DATA_IMM` by either table, 32 and 64 bits, up to 1023 words,
  `MI_FLUSH_DW` with a store (address bit 2: the GGTT), with `MI_INVALIDATE_TLB`,
  `MI_BATCH_BUFFER_START`, `PIPE_CONTROL` that writes 8 bytes by the GGTT or
  into the status page (`PIPE_CONTROL_STORE_DATA_INDEX`), `MI_USER_INTERRUPT`,
  `MI_COPY_MEM_MEM`, `MI_LOAD_REGISTER_MEM`.
- `xe_migrate.c` on bcs8 or bcs0 writes page tables by `MI_STORE_DATA_IMM` of up
  to 510 quadwords, copies by `MEM_COPY` (in its page mode, bit 19, width in
  256 bytes), clears by `MEM_SET` or `XY_FAST_COLOR_BLT`, and compression's
  state by `XY_CTRL_SURF_COPY_BLT`.
- vcs0 (`0x1c0000`), vcs2 (`0x1d0000`), vecs0 (`0x1c8000`), vecs1
  (`0x1d8000`) too: only MI commands are asked of them by the kernel.
  Interrupts: `GT_INTR_DW1`, bits 0, 2, 31, 30; class 1 (decode) and 2
  (enhance), masks `0x1900a8`, `0x1900ac`, `0x1900d0`, enabled by `0x190034`.

## The flash

`rom` has it (`src/flash.c`). Besides what the display reads, xe tells
`mtd_intel_dg.c` of it, if that's loaded, which reads region 0, the
descriptor: at `0x10` `0x0ff0a55a`; at `0x18`, bits 7:0, a sixteenth of where
the masters' rights are (`+0xc` of that: regions 0 to 11 from bit 8 on, 12 to
15 from bit 0); the regions from `0x40` on, a word each, first and last page.
`0x102088` erases, `0x1020b0` bits 2:0 are errors, forgotten by writing them;
`0x102044` is the upper half of 64 bits read at once.

## The display

- DMC (`intel_dmc.c`): xe loads `bmg_dmc.bin`, five programs, by writing words
  to `0x80000...` (main), `0x90000`, `0x98000`, `0x52000`, `0x59000` (pipes A to
  D), then registers at `0x8f000...` and `0x5f000 + 0x400 * pipe`, and reads
  back the first word of each and all the registers (`assert_dmc_loaded`):
  they have to be memory. `0x45250` bit `4 * pipe` lets a pipe's run.
- `PMDEMAND_0` can't be written: `demand_write()` looks for the busy bit in
  the register's own old value, and that one's bit 31 is set for other reasons.
- VGACNTRL (`0x41000`) reads 0, which is "VGA is on" (`intel_vga.c`
  `intel_vga_disable`): bit 31 set is off, as the firmware must leave it.
- Read or written besides, and nothing has to come of them: AUX of port B
  (`0x64110`), DSS_CTL (`0x78000` and `4`, `+ 0x200 * pipe`), `0x650c0`,
  CMTG (`0x6fa88`, `0x6fa8c`, `+ 0x100`), `0x45250` (pipes' DMC), FBC
  (`0x43200` to `0x43274`), PSR's interrupts (`0x60814`, `0x60818`,
  `+ 0x1000 * transcoder`).
- What's changed in the GGTT under a plane is told for each page: a line for
  all of them would do.
