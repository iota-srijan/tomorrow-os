#!/bin/bash
# The one command for all four projects. It builds what changed, then runs it.
#
#   ./run.sh              show this help
#   ./run.sh 1 ...        cage         sandbox for AI-written code     (1 demo | 1 cost | 1 <program>)
#   ./run.sh 2 ...        pagedmind    an OS inside a language model   (2 demo | 2 sched | 2 evict ...)
#   ./run.sh 3 ...        multiverse   every timeline of your threads  (3 | 3 <case> | 3 stress <case>)
#   ./run.sh 4 ...        timefs       a file system with undo         (4 demo | 4 shell disk.img | 4 crash)
#   ./run.sh test         all tests (about three minutes); "test 3" for one project
#
# Compiled programs go to ~/.tomorrow-os, so this folder holds only source.
set -e
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
OUT=~/.tomorrow-os
FLAGS="-std=gnu11 -O2 -g -Wall -Wextra"
mkdir -p "$OUT"

# build <name> <directory> <sources and extra flags>
build() {
    local name=$1 dir=$HERE/$2; shift 2
    if [ ! -e "$OUT/$name" ] || [ -n "$(find "$dir" -name '*.[ch]' -newer "$OUT/$name" -print -quit)" ]; then
        (cd "$dir" && gcc $FLAGS "$@" -o "$OUT/$name")
    fi
}
build_1() { build cage 1-cage cage.c room.c gate.c changes.c; build cost 1-cage cost.c; }
build_2() { build pagedmind 2-pagedmind model.c mem.c sched.c main.c -lm; build pmtest 2-pagedmind model.c mem.c sched.c test.c -lm; }
build_3() { build multiverse 3-multiverse engine.c cases.c main.c; build mvtest 3-multiverse engine.c cases.c test.c
            build stress 3-multiverse -DMV_REAL real.c cases.c -pthread; }
build_4() { build timefs 4-timefs -fno-strict-aliasing disk.c fs.c fuse.c main.c; build crash 4-timefs -fno-strict-aliasing disk.c fs.c crash_test.c; }

# a small play project for the cage
play() {
    local p; p=$(mktemp -d "$OUT/play-XXXX")
    mkdir "$p/photos"; echo "the only copy" > "$p/photos/wedding.jpg"
    echo "PASSWORD=mango" > "$p/.env"
    printf 'def with_tax(price):\n    return price - price * 18 / 100\n' > "$p/price.py"
    cp "$HERE/1-cage/rogue.py" "$p/agent.py"
    echo "$p"
}

test_1() { echo "== cage: 37 attacks and checks"; python3 "$HERE/1-cage/test_cage.py" "$OUT/cage"; }
test_2() { echo "== pagedmind: nobody may notice the paging"; "$OUT/pmtest" "$HERE/2-pagedmind"; }
test_3() { echo "== multiverse: clever search against brute force"; "$OUT/mvtest"; }
test_4() {
    echo "== timefs: power cut after every write"; "$OUT/crash"
    echo "== timefs: mounted, compared with the Linux file system"
    local d; d=$(mktemp -d); "$OUT/timefs" make "$d/disk.img" 256 && "$OUT/timefs" run "$d/disk.img" "$d/mnt" python3 "$HERE/4-timefs/mount_test.py"
    "$OUT/timefs" check "$d/disk.img"; rm -r "$d"
}

what=${1:-help}; [ $# -gt 0 ] && shift
case $what in
1)  build_1
    case ${1:-demo} in
    demo)  p=$(play); echo "project: $p"
           API_KEY=secret "$OUT/cage" --dir "$p" --hide .env -- python3 agent.py || true
           echo; echo "the project now:"; ls -A "$p"; cat "$p/price.py" ;;
    cost)  echo "--- normal"; "$OUT/cost"; echo "--- in the cage, with --watch"; "$OUT/cage" --watch --keep no --dir "$OUT" -- ./cost 2> /dev/null ;;
    *)     "$OUT/cage" "$@" ;;
    esac ;;
2)  build_2; PAGEDMIND_MODEL="$HERE/2-pagedmind/model.bin" "$OUT/pagedmind" "${@:-demo}" ;;
3)  build_3; if [ "$1" = stress ]; then shift; "$OUT/stress" "$@"; else "$OUT/multiverse" "$@"; fi ;;
4)  build_4
    case ${1:-demo} in
    crash) shift; "$OUT/crash" "$@" ;;
    demo)  d=$(mktemp -d); "$OUT/timefs" make "$d/disk.img" 64
           "$OUT/timefs" run "$d/disk.img" "$d/mnt" bash "$HERE/4-timefs/demo.sh"
           echo; echo "The disk is checked block by block:"; "$OUT/timefs" check "$d/disk.img"; rm -r "$d" ;;
    *)     "$OUT/timefs" "$@" ;;
    esac ;;
test)
    for i in ${1:-1 2 3 4}; do build_$i; test_$i; echo; done ;;
*)  sed -n '2,11p' "$HERE/run.sh" | cut -c3- ;;
esac
