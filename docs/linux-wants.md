# What Linux's xe still wants, by part

(None has been looked at yet: this is what stops it first.)

## The power controller

- `0x138124` (PCODE_MAILBOX) and its data, `0x138128` and `0x13812c`:
  `xe_pcode.c` polls command `0x7e` (DGFX_PCODE_STATUS) before anything else.
