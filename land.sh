#!/bin/bash
# land.sh: puts the commits of the branch it's run in onto master, if all of it compiles without a warning and the tests pass.
# For several who work at once, each in a worktree of their own.
set -e
cd "$(git rev-parse --show-toplevel)"; B=$(git branch --show-current); MAIN=$(git worktree list --porcelain | sed -n '1s/^worktree //p')
[ -z "$(git status --porcelain)" ] || { echo "commit first: there are changes"; exit 1; }
[ "$B" != master ] || { echo "this is master"; exit 1; }
exec 9> "$MAIN/.git/landing"; flock 9
git rebase -q master || { echo "it conflicts with master: solve that (git rebase --continue), and run this again"; exit 1; }
make -j4 2>&1 | tee tmp/land.txt | grep -E "warning|error" && { echo "not landed"; exit 1; }
make -s test > tmp/land-test.txt 2>&1 || { tail -20 tmp/land-test.txt; echo "not landed: the tests fail"; exit 1; }
[ -z "$(git -C "$MAIN" status --porcelain --untracked-files=no)" ] || { echo "master's folder has changes of somebody's: not landed"; exit 1; }
git -C "$MAIN" merge -q --ff-only "$B" && echo "landed: $(git log --oneline -1)"
