{
  description = "vamsc: a compiler for Verilog, Verilog-A and Verilog-AMS";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = { self, nixpkgs }:
    let
      system = "x86_64-linux"; # nobody has built it on another one yet (HANDOFF.md, section 1)
      pkgs = nixpkgs.legacyPackages.${system};
      llvm = pkgs.llvmPackages_23;
      # GCC 13 and LLVM 23: what the baselines in tests/bench were counted with. Without the frame pointers
      # that the wrappers of nixpkgs ask for: they cost instructions, in vamsc and in the programs it makes.
      plain = cc: cc.override (old: {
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

      vamsc = stdenv.mkDerivation {
        pname = "vamsc";
        version = "0.1.0";
        src = self;
        nativeBuildInputs = [ pkgs.cmake pkgs.ninja pkgs.makeBinaryWrapper llvm.libllvm llvm.libllvm.dev lld clang ];
        buildInputs = [ llvm.libllvm ];
        cmakeFlags = [ "-DVAMS_INSTALL=ON" "-DVAMS_COMMIT=${builtins.substring 0 8 (self.rev or self.dirtyRev or "unknown")}" ];
        hardeningDisable = [ "all" ]; # the run-time libraries are linked into the programs vamsc makes
        dontStrip = true; # they are archives with bitcode members

        # What vamsc runs to link: a compiler driver and an lld that reads LLVM 23's bitcode.
        postInstall = ''
          wrapProgram $out/bin/vamsc --inherit-argv0 --prefix PATH : ${pkgs.lib.makeBinPath [ stdenv.cc lld ]}
        '';

        doInstallCheck = true;
        installCheckPhase = ''
          runHook preInstallCheck
          export VAMSC_CACHE_DIR=$TMPDIR/cache
          cp $src/docs/examples/{diode.va,counter.v,sampler.vams} $TMPDIR && cd $TMPDIR
          for f in diode.va counter.v sampler.vams; do
            $out/bin/vamsc --run $f > run.txt
            $out/bin/vamsc --emit=exe -o program $f
            ./program | diff run.txt -
          done
          $out/bin/vamsc --emit=osdi -o diode.osdi diode.va
          $out/bin/vamsc-osdi-host diode.osdi a=0.6
          runHook postInstallCheck
        '';

        meta = {
          description = "Compiler for Verilog, Verilog-A and Verilog-AMS";
          mainProgram = "vamsc";
          license = pkgs.lib.licenses.asl20;
          platforms = [ system ];
        };
      };
    in
    {
      packages.${system} = { default = vamsc; inherit vamsc; };
      checks.${system} = { inherit vamsc; };

      # `nix develop`, then what HANDOFF.md says: cmake, ./check.sh, handoff/gate.sh.
      devShells.${system}.default = (pkgs.mkShell.override { inherit stdenv; }) {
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
}
