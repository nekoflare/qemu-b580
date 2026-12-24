#!/bin/bash
# speed.sh [-s HOW,...] [-c FILE] [NAME...]: how long recordings take to draw (tests/render_replay.c), and whether memory comes out right.
# They're those of tests/render_replay, and of $RECORDINGS, for those too large for git (~/.cache/qemu-b580/recordings, if it's there);
# with NAMEs only those whose names begin so. A line for each, and for each HOW (as --shaders has it: some,none if nothing's said):
#
#   first   ms, the first time on a card that has just started: all shaders are new to it, and looked at closely
#   wall    ms, the best of several times after that; cpu: the process's time in all its threads
#   Minstr  the instructions the host carried out, in millions: that's the same whatever else the computer does
#
# -c FILE compares with what an earlier run wrote (tests/speed.sh > FILE): how many times faster it is now, by each of them.
# "same": memory is to the last byte what the recording says. "right": nearly, where that wasn't made by this card.
# It ends with 1 if one is WRONG. B580_THREADS=1 has them drawn by one thread.
cd "$(dirname "$0")/.." || exit 1
how=some,none than=
while getopts s:c: o; do
  case $o in s) how=$OPTARG ;; c) than=$OPTARG; [ -r "$than" ] || { echo "there's no $than"; exit 2; } ;; *) sed -n '2,/^cd /s/^# //p' "$0"; exit 2 ;; esac
done
shift $((OPTIND - 1))
R=${REPLAY:-obj/tests/render_replay}
[ "$REPLAY" ] || make -s -j4 "$R" || exit 2
bad=0
row='%-24s %-5s %9s %9s %9s %10s  %s\n'
printf "$row" name how first wall cpu Minstr memory
for f in tests/render_replay/*.b580 "${RECORDINGS:-$HOME/.cache/qemu-b580/recordings}"/*.b580; do
  [ -e "$f" ] || continue
  n=${f##*/} n=${n%.b580} wanted=$#
  for w; do [[ $n == "$w"* ]] && wanted=0; done
  [ $wanted = 0 ] || continue
  for h in ${how//,/ }; do
    read -r first wall cpu count said < <(nice -n 19 "$R" -t "$h" "$f" 2> /dev/null)
    [[ $said == WRONG* || -z $said ]] && bad=1
    printf "$row" "$n" "$h" "${first:--}" "${wall:--}" "${cpu:--}" "${count:--}" "${said:-WRONG: it broke off}"
    [ -z "$than" ] || awk -v n="$n" -v h="$h" -v a="$first" -v b="$wall" -v c="$cpu" -v d="$count" \
      '$1 == n && $2 == h && a > 0 && b > 0 && c > 0 {printf "%30s %8.2fx %8.2fx %8.2fx %9.2fx\n", "", $3 / a, $4 / b, $5 / c, (d > 0 ? $6 / d : 0); exit}' "$than"
  done
done
exit $bad
