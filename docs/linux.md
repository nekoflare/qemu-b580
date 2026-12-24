# Linux's own driver on it

`tests/linux.sh NAME SECONDS [ARGUMENT...]` boots this computer's kernel in a
VM with the card, and loads its `xe`, unmodified, with the firmware that's
installed. Its log is in `tmp/NAME-serial.txt` then, what the card said of it
in `tmp/NAME-card.txt`. How far it gets:

- The probe begins: `xe` binds to `8086:e20b`, maps BAR 0, and reads `GMD_ID`
  of graphics and display.

Tried with 7.3.3. What it still wants of the parts is in
[linux-wants.md](linux-wants.md).
