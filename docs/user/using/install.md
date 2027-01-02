# Installing

VerA runs on Linux, on x86-64 and on 64-bit ARM processors, with glibc 2.35 or
later: Ubuntu 22.04, Debian 12, Fedora 36 and everything after them. A release
brings LLVM, its linker and the libraries that go into what VerA makes. So
nothing else has to be installed to check models, to run them (`vera --run`),
and to compile them to libraries for simulators (`--emit=osdi`,
`--emit=shared`) or any other output but one:

Programs (`--emit=exe`) are linked by the system's C compiler, `cc`: the
package `gcc` on Debian, Ubuntu, Fedora and Arch, or `clang`. A C++ compiler is
not needed.

On Windows, use WSL2; on macOS, a Linux container or virtual machine.

## The install script

```sh
curl -fsSL https://raw.githubusercontent.com/Scouren/VerA/main/tools/install.sh | sh
```

installs the latest release for the user who runs it, without root, checks the
download against the release's checksums, and links `vera` into
`~/.local/bin`. A version after `sh -s --` installs that one:

```sh
curl -fsSL https://raw.githubusercontent.com/Scouren/VerA/main/tools/install.sh | sh -s -- 0.30.3
```

Versions stand side by side in `~/.local/share/vera`, and the link names the
one installed last. To remove VerA, delete that folder and the links.
`VERA_HOME` and `VERA_BIN` choose other folders.

## Packages

Each [release](https://github.com/Scouren/VerA/releases) has packages for both
processors (`arm64` and `aarch64` beside the names below):

```sh
sudo apt install ./vera_0.30.3-1_amd64.deb            # Debian, Ubuntu, Mint
sudo dnf install ./vera-0.30.3-1.x86_64.rpm           # Fedora
sudo pacman -U ./vera-0.30.3-1-x86_64.pkg.tar.zst     # Arch
```

The tarball `vera-v0.30.3-x86_64-linux-gnu.tar.gz` holds the same as one
folder. It works wherever it is unpacked: run `vera-0.30.3/bin/vera`, or put
that folder on `PATH`. `SHA256SUMS` has the checksums of all files.

## With Nix

```sh
nix run github:Scouren/VerA -- --run model.va      # build and run
nix profile add github:Scouren/VerA                # install
```

The package brings its own C compiler. As a flake input, take
`vera.packages.${system}.default`; `core` beside it is the compiler without
what compiled programs need, for `--emit=core`, `--run` and `--emit=rtlil`
alone. Inside a build sandbox, where there is no home directory, set
`VERA_CACHE_DIR` to a folder that can be written.

## From source

It takes GCC 13 or Clang 19 (or later), CMake, and the LLVM shared library,
version 18 to 23. On Ubuntu 24.04:

```sh
sudo apt install g++-13 cmake ninja-build lld llvm-18
git clone https://github.com/Scouren/VerA && cd VerA
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
build/vera --version
```

A VerA built so links libraries with `cc` too, for it has GCC's own libraries
not beside it.

LLVM 23 (from [apt.llvm.org](https://apt.llvm.org)) makes faster code.
`nix develop` has everything that is needed, and `./check.sh` runs the tests.

## Checking the install

`vera --version` prints the version, and `vera --help` every option ([the
command line](cli.md) explains them). A model without errors checks silently
and exits 0; the [first chapter of the
tutorial](../learn/getting-started.md) goes on from there.

## Editor support

Verilog-AMS editor modes that highlight `.va` files work unchanged. There is
no language server, but `vera --error-format=json` gives an editor the place
of every diagnostic and the text of every fix, and `vera --error-format=short`
one line each in the `file:line:column:` form that most editors parse
([Diagnostics](diagnostics.md#for-programs-json-and-one-line-each)).
