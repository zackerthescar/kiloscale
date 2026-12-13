{ runCommand, python3, r600-gop, atombios-rom }:
runCommand "r600-rom" { nativeBuildInputs = [ python3 ]; } ''
  mkdir -p $out/share/qemu
  python3 ${./mkrom.py} --atombios ${atombios-rom}/share/qemu/r600-atombios.rom \
    --efi ${r600-gop}/share/qemu/r600gop.efi -o $out/share/qemu/r600.rom
''
