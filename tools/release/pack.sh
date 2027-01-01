#!/bin/sh
# The files of a release from the folder that stage.sh has built: a tarball, a .deb, an .rpm and an Arch package, for one processor.
#
#   tools/release/pack.sh out x86_64        (or aarch64); needs nfpm (`nix shell nixpkgs#nfpm`)
set -eu
out=$1 cpu=$2
here=$(cd "$(dirname "$0")" && pwd)
version=$(sed -n 's/^project(vera VERSION \([0-9.]*\) .*/\1/p' "$here/../../CMakeLists.txt")
cd "$out"
tar --sort=name --owner=0 --group=0 --numeric-owner -czf "vera-v$version-$cpu-linux-gnu.tar.gz" "vera-$version"
case $cpu in x86_64) arch=amd64 ;; aarch64) arch=arm64 ;; esac
for kind in deb rpm archlinux; do VERA_ROOT=vera-$version VERA_VERSION=$version VERA_ARCH=$arch nfpm package -f "$here/nfpm.yaml" -p $kind -t .; done
ls -l vera-v* vera_* ./*.rpm ./*.zst
