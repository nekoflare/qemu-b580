#!/bin/bash
# watch.sh NAME SECONDS [ARGUMENT...]: tests/linux.sh, to look at: what's on the monitor in a window, and in another one, as it
# happens, what Linux says, what the card says, what's said to GuC and by it, and every access to a register. It takes kitty.
# CARD_OPTIONS="--ucode" runs GuC's own code: it writes its log then, and Linux gives up, as it gets no work done.
cd "$(dirname "$0")/.." || exit 1
[ $# -ge 2 ] || { sed -n '2,/^cd /s/^# //p' "$0"; exit 2; }
command -v kitty > /dev/null || { echo "there's no kitty"; exit 1; }
N=$1
mkdir -p tmp
# (Whoever looks at them waits until they're there.)
rm -f "tmp/$N-serial.txt" "tmp/$N-card.txt"
# Of the card's lines: those that begin with GuC, those of a kind (note, WRONG, ...), and the rest.
GUC='^ *[0-9.]+   (to )?([Tt]he )?(media )?GuC' SAID='^ *[0-9.]+ (note|WRONG|DANGER|unknown) |^[^ ]'
pane() { printf 'launch --title "%s" bash -c %q\n' "$1" "echo '== $1'; $2"; }
card() { echo "tail -n +1 -F 'tmp/$N-card.txt' 2>/dev/null | $1"; }
{
  echo "layout grid"
  echo "cd $PWD"
  pane "Linux" "tail -n +1 -F 'tmp/$N-serial.txt' 2>/dev/null"
  pane "GuC" "$(card "grep --line-buffered -aE '$GUC'")"
  pane "The card" "$(card "grep --line-buffered -aE '$SAID'")"
  pane "Every register" "$(card "grep --line-buffered -avE '$GUC|$SAID'")"
} > "tmp/$N-session"
# (By its whole path: kitty looks in its own folder else.)
kitty -o scrollback_lines=200000 -o confirm_os_window_close=0 --start-as maximized --title "B580: $N" --session "$PWD/tmp/$N-session" &
CARD_OPTIONS="--window --trace $CARD_OPTIONS" exec tests/linux.sh "$@"
