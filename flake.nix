{
  description = "vera: a compiler for Verilog, Verilog-A and Verilog-AMS";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs =
    { self, nixpkgs }:
    let
      systems = [
        "x86_64-linux"
        "aarch64-linux"
      ];
      outputsOf =
        system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          llvm = pkgs.llvmPackages_23;
          # GCC 13 and LLVM 23: what the baselines in tests/bench were counted with. Without the frame pointers
          # that the wrappers of nixpkgs ask for: they cost instructions, in VerA and in the programs it makes.
          plain =
            cc:
            cc.override (old: {
              extraBuildCommands = (old.extraBuildCommands or "") + ''
                sed -i 's/-fno-omit-frame-pointer//g; s/-mno-omit-leaf-frame-pointer//g' $out/nix-support/cc-cflags-before
              '';
            });
          stdenv = pkgs.overrideCC pkgs.gcc13Stdenv (plain pkgs.gcc13);

          # One program each, not the packages: those bring a `cc` and an `ld` that would hide GCC's.
          # ld.lld is the wrapped one (it writes run paths); clang makes the bitcode of the run-time
          # libraries, over the headers of the same libstdc++, and is not needed after the build.
          one = name: target: pkgs.runCommand name { } "mkdir -p $out/bin; ln -s ${target} $out/bin/${name}";
          lld = one "ld.lld" "${llvm.bintools}/bin/ld.lld";
          clang = one "clang-23" "${plain (llvm.clang.override { gccForLibs = pkgs.gcc13.cc; })}/bin/clang++";

          # `project(vera VERSION X.Y.Z` in CMakeLists.txt.
          version = builtins.head (
            builtins.match ".*project\\(vera VERSION ([0-9.]+).*" (
              builtins.replaceStrings [ "\n" ] [ " " ] (builtins.readFile ./CMakeLists.txt)
            )
          );

          vera = stdenv.mkDerivation {
            pname = "vera";
            inherit version;
            src = self;
            nativeBuildInputs = [
              pkgs.cmake
              pkgs.ninja
              pkgs.makeBinaryWrapper
              llvm.libllvm
              llvm.libllvm.dev
              lld
              clang
            ];
            buildInputs = [ llvm.libllvm ];
            cmakeFlags = [
              "-DVAMS_INSTALL=ON"
              "-DVAMS_COMMIT=${builtins.substring 0 8 (self.rev or self.dirtyRev or "unknown")}"
            ];
            hardeningDisable = [ "all" ]; # the run-time libraries are linked into the programs vera makes
            dontStrip = true; # they are archives with bitcode members

            # What VerA runs to link: a compiler driver and an lld that reads LLVM 23's bitcode.
            postInstall = ''
              wrapProgram $out/bin/vera --inherit-argv0 --prefix PATH : ${
                pkgs.lib.makeBinPath [
                  stdenv.cc
                  lld
                ]
              }
            '';

            doInstallCheck = true;
            installCheckPhase = ''
              runHook preInstallCheck
              export VERA_CACHE_DIR=$TMPDIR/cache
              cp $src/docs/examples/{diode.va,counter.v,sampler.vams} $TMPDIR && cd $TMPDIR
              for f in diode.va counter.v sampler.vams; do
                $out/bin/vera --run $f > run.txt
                $out/bin/vera --emit=exe -o program $f
                ./program | diff run.txt -
              done
              $out/bin/vera --emit=osdi -o diode.osdi diode.va
              $out/bin/vera-osdi-host diode.osdi a=0.6
              runHook postInstallCheck
            '';

            meta = {
              description = "Compiler for Verilog, Verilog-A and Verilog-AMS";
              mainProgram = "vera";
              license = pkgs.lib.licenses.asl20;
              platforms = systems;
            };
          };

          # For who only wants --emit=core (as text or as a library), --run and --emit=rtlil: the program, the standard's files beside it
          # and LLVM's linker, without a C compiler and the run-time libraries that compiled programs need.
          core =
            pkgs.runCommand "vera-core-${version}"
              {
                nativeBuildInputs = [
                  pkgs.removeReferencesTo
                  pkgs.makeBinaryWrapper
                  stdenv.cc # of the check below, not of the package
                ];
                disallowedReferences = [ vera ];
                meta = vera.meta // {
                  description = "The VerA compiler alone: --emit=core, --run, --emit=rtlil";
                };
              }
              ''
                mkdir -p $out/bin
                cp ${vera}/bin/.vera-wrapped $out/bin/vera
                cp -r ${vera}/share/vera/stdlib $out/bin/stdlib
                chmod -R u+w $out/bin
                remove-references-to -t ${vera} $out/bin/vera
                wrapProgram $out/bin/vera --inherit-argv0 --set-default VERA_LD_LLD ${llvm.lld}/bin/ld.lld
                cd $TMPDIR
                for f in ${./docs/examples}/{diode.va,counter.v}; do $out/bin/vera --run $f > /dev/null; done
                $out/bin/vera --emit=core --name=diode -o diode.ll ${./docs/examples}/diode.va && grep -q "vera_v[0-9]*_diode__linearize" diode.ll
                PATH= $out/bin/vera --emit=core --shared --values --messages --target-cpu=native --name=diode -o diode.so ${./docs/user/examples/host/diode.va}
                cc -I${vera}/include/vera ${./docs/user/examples/host/core.c} ./diode.so -o core -lm && ./core | grep -q iterations
              '';
        in
        {
          packages = {
            default = vera;
            latest = vera;
            inherit vera core;
          };
          checks = { inherit vera core; };

          # `nix develop`, then cmake, ./check.sh.
          devShells.default = (pkgs.mkShell.override { inherit stdenv; }) {
            packages = [
              pkgs.cmake
              pkgs.ninja
              pkgs.ccache
              pkgs.python3
              pkgs.valgrind
              llvm.libllvm
              llvm.libllvm.dev
              lld
              clang
              pkgs.llvmPackages_19.clang-tools # clang-format: the sources were formatted with 18, which nixpkgs no longer has
            ];
            hardeningDisable = [ "all" ]; # or the counted instructions are not those of the baselines
            CCACHE_COMPILERCHECK = "content"; # by default it goes by the time of the file, which is the same for all in the store
          };
        };
      all = nixpkgs.lib.genAttrs systems outputsOf;
    in
    {
      packages = nixpkgs.lib.mapAttrs (_: o: o.packages) all;
      checks = nixpkgs.lib.mapAttrs (_: o: o.checks) all;
      devShells = nixpkgs.lib.mapAttrs (_: o: o.devShells) all;
    };
}
