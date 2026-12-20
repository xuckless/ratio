#!/bin/bash
# The Rattle toolchain in CI (.github/workflows/rattle*.yml): one pinned commit of anthropics/rattle,
# checked out in $RATTLE, and its compiler bootstrapped in parts, since bootstrap.sh on a 4-core
# runner outlasts a job's 6 hours.
#
#   rattle.sh commit            prints the pinned commit
#   rattle.sh room              frees disk and adds swap: build/ grows to 7.4 GB, and Rattle asks 32 GiB
#   rattle.sh fetch             checks out the pinned commit in $RATTLE (rattle/, antt/, x86-model/)
#   rattle.sh bootstrap MINUTES runs bootstrap.sh's stages, going on from the ones that build/ has done,
#                               for at most MINUTES. Exits 0 with build/rattle made, 3 if time ran out.
set -euo pipefail

commit=3237c1496bb7566637d2bacf51c67d8c984d4e56
RATTLE=${RATTLE:-$HOME/rattle}

# One stage of bootstrap.sh, in its words, run in rattle/ with bootstrap/steps.sh sourced.
stage() {
  case $1 in
    0)
      build_antt
      generate_sources
      bootstrap/mounts/generate.sh
      ;;
    # reference/stage0/stage0.sh goes on from where the last run with the same work folder stopped.
    1) compile_with_antt build/stage1/bootstrap ;;
    2)
      compile_with_prover build/stage1/bootstrap build/stage2
      build_image
      link build/stage1/bootstrap build/stage2 rattle --image "$image"
      ;;
    3)
      optimize build/stage2/rattle build/stage3
      link build/stage2/rattle build/stage3 rattle --image "$image"
      ;;
    4 | 5)
      optimize "build/stage$(($1 - 1))/rattle" "build/stage$1" -O3 --profile compiler/cli/rattle/profile.txt
      link "build/stage$(($1 - 1))/rattle" "build/stage$1" rattle --image "$image"
      ;;
  esac
}

# Every stage that build/ hasn't done. Stage 1 goes on where it stopped; any other starts again.
stages() {
  cd "$RATTLE/rattle"
  source bootstrap/steps.sh
  export ANTT_CACHE_DIR=$PWD/build/stage1/antt-cache
  for n in 0 1 2 3 4 5; do
    [ ! -e "build/stage$n.done" ] || continue
    echo "Stage $n, at $(date -u +%T)"
    [ "$n" -le 1 ] || rm -rf "build/stage$n"
    mkdir -p "build/stage$n"
    stage "$n"
    touch "build/stage$n.done"
  done
  diff --recursive --brief build/stage4 build/stage5
  install build/stage5/rattle build/rattle
  echo "Stages 4 and 5 are equal, at $(date -u +%T)."
  sha256sum build/rattle
}

case ${1:-} in
  commit) echo $commit ;;
  room)
    sudo rm -rf /usr/share/dotnet /usr/local/lib/android /opt/ghc /opt/hostedtoolcache/CodeQL
    sudo swapoff -a
    sudo rm -f /mnt/swapfile
    sudo fallocate -l 20G /mnt/swapfile
    sudo chmod 600 /mnt/swapfile
    sudo mkswap -q /mnt/swapfile
    sudo swapon /mnt/swapfile
    df -h / /mnt
    free -g
    ;;
  fetch)
    mkdir -p "$RATTLE"
    git -C "$RATTLE" init -q
    git -C "$RATTLE" fetch -q --depth 1 https://github.com/anthropics/rattle $commit
    git -C "$RATTLE" checkout -q FETCH_HEAD
    ;;
  bootstrap)
    (cd "$RATTLE/antt" && rustup target add x86_64-unknown-linux-musl && cargo fetch -q)
    # timeout ends the whole process group, so no antt is left writing into build/.
    timeout "${2:?minutes}m" "$0" stages || { status=$?; [ $status = 124 ] && exit 3; exit $status; }
    ;;
  stages) stages ;;
  *) sed -n '2,10p' "$0" >&2; exit 2 ;;
esac
