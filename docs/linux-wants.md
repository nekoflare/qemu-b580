# What Linux's xe still wants, by part

By file and line of 7.3's `drivers/gpu/drm/xe`. What's done is taken out.
Without the media GT (`tests/linux.sh NAME 60 configfs.gt_types_allowed=primary`)
the driver goes on with the main one alone: that's the way to try the first
half before the second is there.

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
- HuC: `DMA_CTRL` with `HUC_UKERNEL` (bit 9) in place of `UOS_MOVE` copies
  HuC's firmware (`xe_huc_upload`, before GuC's), action `0x4000`
  AUTHENTICATE_HUC has it checked, and `HUC_KERNEL_LOAD_INFO` (`0x38c1dc`)
  bit 0 says so within 100 ms.

The branch `guc` as of `ff52755`, with what didn't compile yet filled in, took xe
all the way on the main GT, `tests/linux/store.c` included. Two things there:

- Contexts that are done "didn't let go of their engine in 640000 µs", and xe is
  told of a reset each time a queue goes: `Engine reset: engine_class=rcs ...`,
  which it doesn't say on a real card. An engine whose ring is empty has no
  context any more (`parts.h`, at `engine_look`), so that `engine_take_off()`
  does nothing then, and `guc_off()` never comes. After `guc_idle()` it's off.
- The card crashed in `engine_give()`, called by `guc_run.c` `start()`, at the
  media GuC's first context (vcs0), after which xe says `emit_wa_job failed
  (-ETIME)`. (`enum engine` is unsigned: `o->e < 0` is never so.)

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
