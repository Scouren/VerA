#!/bin/sh
# In a container of some Linux: installs the package for it from the folder $1, runs the examples, and compares them with their compiled form.
set -eu
cpu=$(uname -m)
if command -v apt-get > /dev/null; then
  apt-get update -qq && apt-get install -y -qq "$1"/vera_*.deb g++ > /dev/null
elif command -v dnf > /dev/null; then
  dnf install -y -q "$1"/vera-*."$cpu".rpm gcc-c++ > /dev/null
else
  pacman -Sy --noconfirm --needed gcc > /dev/null && pacman -U --noconfirm "$1"/vera-*-"$cpu".pkg.tar.zst > /dev/null
fi
vera --version
cd "$(mktemp -d)"
cp "$(dirname "$0")"/../../docs/examples/* .
for f in diode.va counter.v sampler.vams; do
  vera --run $f > run.txt
  vera --emit=exe -o program $f
  [ "$(./program)" = "$(cat run.txt)" ] || { echo "$f: the program prints something else"; exit 1; }
done
vera --emit=osdi -o diode.osdi diode.va
vera-osdi-host diode.osdi a=0.6 | grep "OSDI 0.4 library"
vera --emit=shared -o libdiode.so diode.va
vera --emit=exe -o program diode.va && ./program --device=lib:./libdiode.so > program.txt && ./program --device=osdi:./diode.osdi > program.txt
vera --emit=core --name=diode -o diode.ll diode.va && grep -q diode__linearize diode.ll
vera --emit=rtlil -DSYNTHESIS -o counter.il counter.v
cc -shared -fPIC -I/usr/include/vera hello_vpi.c -o hello.so && vera --run --vpi=./hello.so hello.v | grep "hello, 42"
echo "$(. /etc/os-release && echo "$PRETTY_NAME"), $cpu: all ran"
