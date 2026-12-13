{
  description = "UMVC3Rollback — UMVC3 hook DLL with rollback netplay";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    flake-utils.url = "github:numtide/flake-utils";
  };

  outputs = { self, nixpkgs, flake-utils }:
    flake-utils.lib.eachDefaultSystem (system:
      let
        pkgs = import nixpkgs { inherit system; config.allowUnfree = true; };
        mingw = pkgs.pkgsCross.mingwW64;
      in
      {
        devShells.default = pkgs.mkShell {
          name = "umvc3-dev";
          packages = [
            pkgs.gnumake
            pkgs.zip
            pkgs.ghidra
            mingw.stdenv.cc            # x86_64-w64-mingw32-gcc / -g++
            mingw.stdenv.cc.bintools   # x86_64-w64-mingw32-windres / -strip / -ld
          ];
          shellHook = ''
            echo "UMVC3Rollback dev shell — build with: make release   (or make debug)"
          '';
        };

        packages.timestone = mingw.stdenv.mkDerivation {
          name = "timestone";
          src = pkgs.lib.cleanSource self;
          nativeBuildInputs = [ pkgs.gnumake pkgs.zip ];
          # Nix adds its own compiler flags to every build (register clearing
          # before each return, checked memcpy, -fno-strict-overflow). Without
          # them testers get the code a local `make` produces.
          hardeningDisable = [ "all" ];
          buildPhase = "make clean && make release";
          installPhase = ''
            mkdir -p "$out"
            cp Timestone.asi TimestoneInstall.exe dinput8.dll "$out/"
            cp THIRDPARTYNOTICES "$out/Timestone-THIRDPARTYNOTICES"
          '';
        };

        # The Linux installer inside TimestoneInstall.sh: linked whole against
        # musl and static X11, so it runs on any distribution.
        packages.timestone-install-linux = pkgs.pkgsStatic.stdenv.mkDerivation {
          name = "timestone-install-linux";
          src = pkgs.lib.cleanSource self;
          nativeBuildInputs = [ pkgs.gnumake ];
          buildInputs = with pkgs.pkgsStatic.xorg; [ libX11 libxcb libXau libXdmcp ];
          buildPhase = ''make TimestoneInstall.sh HOST_CXX="$CXX"'';
          installPhase = ''
            mkdir -p "$out"
            cp TimestoneInstall.sh "$out/"
          '';
        };
      });
}
