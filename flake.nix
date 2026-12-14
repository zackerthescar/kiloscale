{
  description = "KiloScale: R600 (Radeon HD 2000/3000/4000) GPU emulation for QEMU/KVM, Vulkan-backed";

  inputs = {
    nixpkgs.url = "https://channels.nixos.org/nixpkgs-unstable/nixexprs.tar.zst";
  };

  outputs = { self, nixpkgs }:
    let
      system = "x86_64-linux";
      pkgs = import nixpkgs { inherit system; config.allowUnfree = true; };
      lib = pkgs.lib;

      vkDeps = with pkgs; [ vulkan-headers vulkan-loader spirv-headers ];

      # QEMU with the R600 device dropped into hw/display/r600.
      qemu-r600 = (pkgs.qemu.override {
        hostCpuTargets = [ "x86_64-softmmu" "i386-softmmu" ];
      }).overrideAttrs (old: {
        pname = "qemu-r600";
        buildInputs = (old.buildInputs or [ ]) ++ vkDeps;
        postPatch = (old.postPatch or "") + ''
          bash ${./scripts/integrate-qemu.sh} . ${./src} copy
        '';
        doCheck = false;
      });

      atombios-rom = pkgs.runCommand "r600-atombios-rom" {
        nativeBuildInputs = [ pkgs.python3 ];
      } ''
        mkdir -p $out/share/qemu
        python3 ${./tools/atombios}/mkatom.py -o $out/share/qemu/r600-atombios.rom
      '';

      r600-gop = pkgs.callPackage ./firmware/gop { };
      r600-rom = pkgs.callPackage ./firmware/gop/rom.nix { inherit r600-gop atombios-rom; };

      devPython = pkgs.python3.withPackages (ps: with ps; [ pillow pytest ]);
    in {
      packages.${system} = {
        inherit qemu-r600 atombios-rom r600-gop r600-rom;
        default = qemu-r600;
      };

      devShells.${system}.default = pkgs.mkShell {
        inputsFrom = [ pkgs.qemu ];
        packages = with pkgs; vkDeps ++ [
          meson ninja pkg-config gcc gdb
          vulkan-tools vulkan-validation-layers spirv-tools glslang shaderc
          devPython
          # guest tooling
          OVMF.fd dmg2img xar p7zip mtools dosfstools acpica-tools libisoburn
          cdrkit qemu-utils socat
          rizin binutils file sshpass ffmpeg
        ];
        VK_LAYER_PATH = "${pkgs.vulkan-validation-layers}/share/vulkan/explicit_layer.d";
        OVMF_FD = "${pkgs.OVMF.fd}/FV";
        QEMU_SRC_TARBALL = "${pkgs.qemu.src}";
        shellHook = ''
          export KILOSCALE_ROOT=$PWD
        '';
      };
    };
}
