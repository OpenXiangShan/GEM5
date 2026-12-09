{
  description = "gem5 - a modular platform for computer-system architecture research";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-26.11";
    flake-utils.url = "github:numtide/flake-utils";
  };

  outputs = { self, nixpkgs, flake-utils }:
    flake-utils.lib.eachDefaultSystem (system:
      let
        pkgs = import nixpkgs {
          inherit system;
        };

        python = pkgs.python3;
        pythonPackages = python.pkgs;

        # Keep scons on the same interpreter as the rest of the build inputs
        scons = pkgs.scons.override {
          python3Packages = pythonPackages;
        };

        # gem5 dependencies
        buildInputs = with pkgs; [
          boost
          cmake
          gflags
          glog
          gnum4
          gnumake
          gperftools
          gtest
          libelf
          libffi
          libpng
          libtool
          m4
          ninja
          pkg-config
          python
          pythonPackages.distutils
          pythonPackages.pydot
          pythonPackages.six
          scons
          sqlite
          swig
          zlib
          zstd # xs-gem5 zstd checkpoint

          # The following dependencies are optional and seldom used
          # protobuf # protobuf version is strictly enforced by gem5, not sure which version
          # hdf5
        ];

        # Development tools
        devTools = with pkgs; [

          # Build & Development Tools
          gdb
          mold # Faster linking
          # bintools # gold linker
          ccache
          git
          valgrind
          pythonPackages.pyupgrade
          pythonPackages.pyyaml
          glibcLocales

          # LSP
          pyright # Python LSP
          # ruff          # Python formatter
          clang-tools # C++
          nixd # LSP of This file
          nixpkgs-fmt # Nix formatter
        ];
      in
      {
        packages.default = pkgs.stdenv.mkDerivation {
          pname = "gem5";
          version = "1.0.0";
          src = self;

          enableParallelBuilding = true;

          inherit buildInputs;

          patchPhase = ''
            patchShebangs --build util/cpt_upgrader.py
          '';


          # Disable the automatic cmake configuration
          dontUseCmakeConfigure = true;
          # Disable standard configure
          dontConfigure = true;

          # Not intended for official build flow
          # Hard-code RISCV and opt for now
          buildPhase = ''
            scons -j $NIX_BUILD_CORES build/RISCV/gem5.opt
          '';

          installPhase = ''
            mkdir -p $out/bin
            cp -a build/*/gem5.opt $out/bin
          '';
        };

        devShells.default = pkgs.mkShell.override
          {
            stdenv = pkgs.stdenvAdapters.useMoldLinker (pkgs.stdenvAdapters.overrideCC pkgs.stdenv pkgs.clang);
          }
          {
            inherit buildInputs;
            nativeBuildInputs = devTools;

            # Disable hardening, FORTIFY is causing problem when building debug version without optimization
            hardeningDisable = [ "all" ];

            # gem5 compiles with -Werror. glibc 2.44 raises the defaults of
            # _POSIX_C_SOURCE and _XOPEN_SOURCE, and translation units that
            # include standard headers before Python.h then meet CPython's
            # pyconfig.h redefining both to older values. clang diagnoses that
            # redefinition, so keep the warning but stop treating it as an
            # error. gcc does not know this warning name, so the flag is only
            # valid for this clang shell; the package below does not need it.
            NIX_CFLAGS_COMPILE = "-Wno-error=macro-redefined";

            # Prebuilt NEMU need libstdc++, give it libstdc++
            shellHook = ''
              export LD_LIBRARY_PATH=${pkgs.lib.makeLibraryPath [
                pkgs.stdenv.cc.cc
              ]}
            '';
          };

        formatter = pkgs.nixpkgs-fmt;
      }
    );
}
