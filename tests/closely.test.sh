#!/bin/bash
# What's said of threads that are looked at closely, found out in two ways that have to agree: of instructions
# made at random, of tests/eu.c's shaders, right ones and wrong ones, and of recorded drawings, also with mistakes.
set -e
export ASAN_OPTIONS=detect_leaks=0  # (The card is never taken apart.)
$T/closely
$T/closely-eu 6000
$T/closely-render_replay tests/render_replay/*.b580
$T/closely-render_replay -m tests/render_replay/windows.b580
