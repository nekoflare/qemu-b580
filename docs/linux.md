# Linux's own driver on it

`tests/linux.sh NAME SECONDS [ARGUMENT...]` boots this computer's kernel in a
VM with the card, and loads its `xe`, unmodified, with the firmware that's
installed. Its log is in `tmp/NAME-serial.txt` then, what the card said of it
in `tmp/NAME-card.txt`. How far it gets:

- The probe begins: `xe` binds to `8086:e20b`, maps BAR 0, and reads `GMD_ID`
  of graphics and display.
- The display is read out as the firmware left it: pipe A, plane 1A, TC PLL 3,
  HDMI-A-3 at 1920x1080, its infoframe; the VBT is found in the flash, and DMC's
  firmware loaded.
- GT and memory: both GTs wake up and are told apart, it finds 12 GiB of which
  11.93 are free, stolen memory, compression's state, and goes on until it
  sets up GuC.

Tried with 7.3.3. What it still wants of the parts is in
[linux-wants.md](linux-wants.md).
