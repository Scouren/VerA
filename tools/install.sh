#!/bin/sh
# Installs a release of VerA for the user who runs this, without root:
#
#   curl -fsSL https://raw.githubusercontent.com/Scouren/VerA/main/tools/install.sh | sh
#   curl -fsSL https://raw.githubusercontent.com/Scouren/VerA/main/tools/install.sh | sh -s -- 0.30.3     # this version
#
# A version lives in $VERA_HOME/<version>; the programs in $VERA_BIN are links to the one installed last. The download is checked against
# the release's SHA256SUMS. To remove everything: rm -r $VERA_HOME and the links.
#
#   VERA_HOME      default ~/.local/share/vera
#   VERA_BIN       default ~/.local/bin
#   VERA_RELEASES  where the releases are (default: GitHub's)
#
# Needs sh, curl, tar and sha256sum. A C compiler (`cc`) links the programs that vera makes (--emit=exe); `vera --run` and the other outputs,
# libraries for simulators among them, do without.
set -eu
repository=https://github.com/Scouren/VerA
VERA_RELEASES=${VERA_RELEASES:-$repository/releases/download}
VERA_HOME=${VERA_HOME:-$HOME/.local/share/vera}
VERA_BIN=${VERA_BIN:-$HOME/.local/bin}
die() { echo "vera install: $*" >&2; exit 1; }

version=${1:-}
version=${version#v}
case $version in
  0.[0-9] | 0.[0-9].* | 0.1[0-9].* | 0.2[0-9].*)   # the older VerA, written in Zig, by its own script
    old=https://raw.githubusercontent.com/Scouren/VerA/58c4820713a3d0e181654ea538151e02910c2495/
    curl -fsSL "${old}tools/install.sh" | VERA_SOURCES=${old}sources.json sh -s -- "$version"
    exit ;;
esac
[ "$(uname -s)" = Linux ] || die "the releases are for Linux. Elsewhere VerA runs in a Linux container; the last version for macOS is 0.23.0, an older program (sh -s -- 0.23.0)"
case $(uname -m) in
  x86_64 | amd64) cpu=x86_64 ;;
  aarch64 | arm64) cpu=aarch64 ;;
  *) die "no release for $(uname -m)" ;;
esac
if [ -z "$version" ]; then
  version=$(curl -fsSLI -o /dev/null -w '%{url_effective}' $repository/releases/latest) || die "cannot reach $repository"
  version=${version##*/v}
fi

file=vera-v$version-$cpu-linux-gnu.tar.gz
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
echo "vera install: downloading $version for $cpu"
curl -fsSL "$VERA_RELEASES/v$version/SHA256SUMS" -o "$scratch/SHA256SUMS" || die "there is no release $version"
curl -fL --progress-bar "$VERA_RELEASES/v$version/$file" -o "$scratch/$file" || die "cannot download $file"
(cd "$scratch" && grep " $file\$" SHA256SUMS | sha256sum -c - > /dev/null 2>&1) || die "$file is not what SHA256SUMS says"

mkdir -p "$VERA_HOME" "$VERA_BIN"
tar xzf "$scratch/$file" -C "$scratch"
"$scratch/vera-$version/bin/vera" --version > /dev/null || die "it does not run here: VerA needs glibc 2.35 or later and the C++ library (libstdc++ 12)"
rm -rf "${VERA_HOME:?}/$version"
mv "$scratch/vera-$version" "$VERA_HOME/$version"
for program in vera vera-osdi-host; do ln -sf "$VERA_HOME/$version/bin/$program" "$VERA_BIN/$program"; done
echo "vera install: $("$VERA_BIN/vera" --version | head -1) is $VERA_BIN/vera"
command -v cc > /dev/null || echo "vera install: no C compiler found: install the package gcc or clang to compile designs to programs (--emit=exe; all else works without)"
case ":$PATH:" in *":$VERA_BIN:"*) ;; *) echo "vera install: add $VERA_BIN to PATH" ;; esac
