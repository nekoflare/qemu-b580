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
