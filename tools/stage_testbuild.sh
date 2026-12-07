#!/bin/bash
# Stage a test build with its source: tools/stage_testbuild.sh resNNN
# -> /mnt/user-data/outputs/resNNN/dinput8.dll and resNNN/src/ (source zip of HEAD + full git bundle),
#    for testbuilds\resNNN\ and testbuilds\resNNN\src\ on the test PC. Commit first: the working tree must be clean.
set -e
n="$1"; [ -n "$n" ] || { echo "usage: $0 resNNN"; exit 1; }
cd "$(dirname "$0")/.."
[ -z "$(git status --porcelain)" ] || { echo "uncommitted changes: commit before staging"; exit 1; }
c=$(git rev-parse --short HEAD)
o=/mnt/user-data/outputs/$n
mkdir -p "$o/src"
cp build/dinput8.dll "$o/"
git archive --format=zip -o "$o/src/ff16vr_src_${n}_$c.zip" HEAD
git bundle create "$o/src/ff16vr_history_${n}_$c.bundle" --all
echo "$n $c sha256 $(sha256sum build/dinput8.dll | cut -c1-12 | tr a-f A-F)"
ls "$o" "$o/src"
