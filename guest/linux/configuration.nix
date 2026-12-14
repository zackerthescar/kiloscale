{ config, lib, pkgs, modulesPath, ... }:
{
  imports = [ "${modulesPath}/virtualisation/qemu-vm.nix" ./mesa-uvd.nix ];

  system.stateVersion = "25.11";
  nixpkgs.config.allowUnfree = true;
  networking.hostName = "kilo-guest";
  networking.useDHCP = lib.mkForce false;
  networking.firewall.enable = false;

  # tmpfs root, store over 9p (mount_tag nix-store provided by run.sh), results share.
  virtualisation.host.pkgs = import pkgs.path { system = "x86_64-linux"; };
  services.qemuGuest.enable = lib.mkForce false;
  virtualisation = {
    diskImage = null;
    memorySize = if pkgs.stdenv.hostPlatform.is32bit then 2046 else 4096;
    cores = 4;
    graphics = false;
    useBootLoader = false;
    mountHostNixStore = true;
    writableStore = false;
    # sources are placeholders: run.sh supplies the real directories to virtiofsd
    sharedDirectories.results = { source = "/tmp/kiloscale-results"; target = "/results"; writable = true; };
    sharedDirectories.repo = { source = "/tmp/kiloscale-repo"; target = "/repo"; writable = false; };
  };

  boot.kernelParams = [ "drm.debug=0x1e" "log_buf_len=16M" "radeon.modeset=1" ];
  boot.initrd.kernelModules = [ ];
  boot.kernelModules = [ ];
  # radeon is NOT loaded automatically so tests can modprobe by hand; run.sh
  # passes kilo.radeon=1 (default) to load it from the test script.
  boot.blacklistedKernelModules = [ "amdgpu" ];
  boot.kernel.sysctl."kernel.printk" = "7 4 1 7";

  hardware.enableRedistributableFirmware = true;
  hardware.firmware = [ pkgs.linux-firmware ];
  hardware.graphics.enable = true;

  services.getty.autologinUser = "root";
  systemd.services."serial-getty@ttyS0".enable = true;
  users.users.root.password = "";
  services.openssh = { enable = true; settings = { PermitRootLogin = "yes"; PermitEmptyPasswords = true; }; };
  security.pam.services.sshd.allowNullPassword = true;

  environment.variables.MESA_DEBUG = "";
  environment.systemPackages = with pkgs; [
    piglit pciutils usbutils libdrm mesa-demos kmscube vulkan-tools
    strace file less vim tmux htop radeontop
    libgbm weston cage xorg-server xinit xterm
    kmod util-linux iproute2 python3 edid-decode ethtool
  ];

  # Test mode: kilo.test=<script> on cmdline runs it (script path inside guest, e.g. /results/test.sh)
  systemd.services.kilo-test = {
    wantedBy = [ "multi-user.target" ];
    after = [ "sshd.service" "network.target" "systemd-udev-settle.service" ];
    path = with pkgs; [ bash coreutils gnused gnugrep procps piglit python3 mesa-demos kmscube cage vulkan-tools xorg-server kmod pciutils util-linux gnugrep systemd mesa-demos libdrm ];
    serviceConfig = { Type = "oneshot"; StandardOutput = "journal+console"; StandardError = "journal+console"; };
    script = ''
      t=$(tr ' ' '\n' </proc/cmdline | sed -n 's/^kilo.test=//p')
      [ -n "$t" ] || exit 0
      echo "KILO-TEST-BEGIN $t"
      bash "$t" || echo "KILO-TEST-FAILED rc=$?"
      sync
      echo "KILO-TEST-END"
      poweroff -f
    '';
  };
}
