# nix build: r600-gop (EFI driver) and r600-rom (AtomBIOS image + EFI GOP image).
# Used from flake.nix:  r600-gop = pkgs.callPackage ./firmware/gop { };
#                       r600-rom = pkgs.callPackage ./firmware/gop/rom.nix { inherit r600-gop atombios-rom; };
{ stdenv, gnu-efi, python3 }:
stdenv.mkDerivation {
  pname = "r600-gop";
  version = "0.1";
  src = ./.;
  nativeBuildInputs = [ python3 ];
  hardeningDisable = [ "all" ];
  makeFlags = [ "GNUEFI=${gnu-efi}" "OUT=build" "CC=gcc" ];
  installPhase = ''
    mkdir -p $out/share/qemu
    cp build/r600gop.efi $out/share/qemu/r600gop.efi
  '';
}
