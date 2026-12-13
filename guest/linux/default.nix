# KiloScale Linux debug guest: NixOS (qemu-vm style, 9p store, tmpfs root).
# Build: nix build -f guest/linux/default.nix --out-link guest/linux/work/guest
# nixpkgs is pinned to the root flake.lock.
{ arch ? "x86_64" }:
let
  lock = builtins.fromJSON (builtins.readFile ../../flake.lock);
  n = lock.nodes.nixpkgs.locked;
  nixpkgs = builtins.fetchTarball { url = n.url; sha256 = n.narHash; };
  system = if arch == "i686" then "i686-linux" else "x86_64-linux";
  eval = import "${nixpkgs}/nixos" {
    inherit system;
    configuration = import ./configuration.nix;
  };
  pkgs = import nixpkgs { inherit system; };
  hostPkgs = import nixpkgs { system = "x86_64-linux"; };
  top = eval.config.system.build.toplevel;
  virtiofsd = hostPkgs.callPackage "${nixpkgs}/nixos/modules/virtualisation/run-virtiofsd-qemu" { };
in hostPkgs.runCommand "kilo-guest-${arch}" { } ''
  mkdir -p $out/bin
  ln -s ${top} $out/toplevel
  ln -s ${top}/kernel $out/kernel
  ln -s ${eval.config.system.build.initialRamdisk}/initrd $out/initrd
  ln -s ${hostPkgs.lib.getExe virtiofsd} $out/bin/run-virtiofsd-qemu
  echo "$(cat ${top}/kernel-params) init=${top}/init console=tty0 console=ttyS0,115200n8" > $out/cmdline
''

