#!/bin/bash
# Remakes xbox-quest.profdata, the profile of real gameplay the Android build compiles with: an
# instrumented headless plays the routes below on a Quest, and the counters each run writes at exit
# merge into the profile.
#
#   cmake -S . -B <dir> <the Android configure> -DEMUSYNE_PGO_GENERATE=ON
#   cmake --build <dir> --target emusyne-headless
#   emusyne-android/pgo/refresh.sh <dir>/emusyne-headless/emusyne-headless <shots dir>
#
# ADB names the adb to use (with its -s), NDK the NDK's root. The device needs a machine in DIR: xbox.lle,
# xbox_hdd.qcow2, bios and discs/<title>.iso. It takes about half an hour. Look at the shots before
# committing: a route that left gameplay profiled the wrong code. Each commit of the profile adds about
# 2 MB to history, so refresh before a tester bundle or after big hot-path changes.
set -e
exe=$1 shots=$2
[ -f "$exe" ] && [ -n "$shots" ] || { echo "usage: refresh.sh <instrumented emusyne-headless> <shots dir>"; exit 2; }
ADB=${ADB:-adb}
DIR=${DIR:-/data/local/tmp/emusyne}
here=$(cd "$(dirname "$0")" && pwd)
tools=$(ls -d "${NDK:?NDK must name the NDK root}"/toolchains/llvm/prebuilt/*/bin)
mkdir -p "$shots"

# Git Bash would rewrite the device's paths, and adb's stdin would take the route list.
device() { MSYS_NO_PATHCONV=1 $ADB "$@" < /dev/null; }

"$tools"/llvm-strip -o "$shots/emusyne-headless.pgogen" "$exe"
device push "$shots/emusyne-headless.pgogen" $DIR/ > /dev/null 2>&1
rm "$shots/emusyne-headless.pgogen"
device shell chmod 755 $DIR/emusyne-headless.pgogen

# title, frames: as far as its route's presses play. The Forza route diverges between runs and still races.
raws=()
while read -r title frames; do
    tag=pgo_$title
    device shell "cd $DIR && rm -f runs/${tag}*; \
        LLVM_PROFILE_FILE=$DIR/runs/$tag.profraw timeout 1800 ./emusyne-headless.pgogen xbox.lle xbox_hdd.qcow2 --bios bios \
          --resource disc=discs/$title.iso --frames $frames --interval 1200 --xbox-dynamic --option honest_fences=0 \
          --rtc 1791763200 --verify-shot --out runs/$tag $(tr -d '\r' < "$here/routes/$title.txt") > runs/$tag.log 2>&1; echo $tag rc=\$?"
    for f in $(device shell "cd $DIR/runs && ls ${tag}_f*.png" | tr -d '\r'); do
        device pull $DIR/runs/$f "$shots/" > /dev/null 2>&1
    done
    device pull $DIR/runs/$tag.profraw "$shots/" > /dev/null 2>&1
    device shell "rm -f $DIR/runs/${tag}*"
    raws+=("$shots/$tag.profraw")
done <<ROUTES
thief 12072
halo2 17400
dxiw 14262
forza 12000
halo 10800
ROUTES

device shell rm -f $DIR/emusyne-headless.pgogen
# Sparse: what never ran has no record, and compiles as usual. A record of zeros would make it cold, for
# size: other titles' code, and the PC core's CPUs.
"$tools"/llvm-profdata merge --sparse -o "$here/xbox-quest.profdata" "${raws[@]}"
ls -l "$here/xbox-quest.profdata"
