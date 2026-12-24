#!/bin/bash
# land.sh: puts the commits of the branch it's run in onto master, if all of it compiles without a warning and the tests pass.
# For several who work at once, each in a worktree of their own. ./land.sh [FILE]...: files that may go, or go back to what they were.
set -e
cd "$(git rev-parse --show-toplevel)"; B=$(git branch --show-current); MAIN=$(git worktree list --porcelain | sed -n '1s/^worktree //p')
[ -z "$(git status --porcelain)" ] || { echo "commit first: there are changes"; exit 1; }
[ "$B" != master ] || { echo "this is master"; exit 1; }
exec 9> "$MAIN/.git/landing"; flock 9
git rebase -q master || { echo "it conflicts with master: solve that (git rebase --continue), and run this again"; exit 1; }
# Nobody's work is undone by accident: a file that goes back to a version master had before, or goes, has to be named.
# (That's what a commit does that was made in a folder older than master: `git reset --soft master`, and then a commit.)
back=$(git diff --name-status --no-renames master HEAD | while read -r s f; do
  if [ "$s" = D ]; then echo "$f"; continue; fi
  b=$(git rev-parse "HEAD:$f"); git log --format= --raw --no-abbrev --no-renames master -- "$f" | awk '{print $3; print $4}' | grep -q "$b" && echo "$f"
done || true)
for f in $back; do case " $* " in *" $f "*) ;; *) lost+=" $f";; esac; done
[ -z "$lost" ] || { echo "not landed: this puts back an old version of, or deletes:$lost"; echo "If that's meant: ./land.sh$lost"; exit 1; }
make -j4 2>&1 | tee tmp/land.txt | grep -E "warning|error" && { echo "not landed"; exit 1; }
make -s test > tmp/land-test.txt 2>&1 || { tail -20 tmp/land-test.txt; echo "not landed: the tests fail"; exit 1; }
[ -z "$(git -C "$MAIN" status --porcelain --untracked-files=no)" ] || { echo "master's folder has changes of somebody's: not landed"; exit 1; }
git -C "$MAIN" merge -q --ff-only "$B" && echo "landed: $(git log --oneline -1)"
