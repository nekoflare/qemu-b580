#!/bin/bash
# The first driver, as far as the card's parts are there.
O=$($T/first-driver 2>&1); E=$?
echo "$O"
# (Until GuC is: its five steps before that.)
grep -q "^ 5\." <<< "$O" && { [ $E = 0 ] || ! grep -q "^ 6\." <<< "$O"; }
