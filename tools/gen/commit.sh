#!/bin/sh
# commit.sh SOURCES OUT [COMMIT]: the commit as a C++ string, `-dirty` behind it where the tree has other changes
c=${3:-$(git -C "$1" describe --always --dirty --exclude='*' 2>/dev/null)}
echo "\"${c:-unknown}\"" > "$2.tmp"
cmp -s "$2.tmp" "$2" && rm "$2.tmp" || mv "$2.tmp" "$2"
