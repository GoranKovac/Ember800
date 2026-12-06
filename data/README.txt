Ember800 — web mixer for the RME Fireface 800 on Linux

A TotalMix-style mixer with level meters and the device settings, in a
web page: on this machine or from a phone on the network. Sound goes
through the kernel driver snd-fireface (ALSA) as usual; Ember800 only
controls the unit, over FireWire, without FFADO. Works on a machine
without a screen too (a mini PC that controls the Fireface).

Requirements
  Linux x86_64 with systemd and glibc 2.34 or newer (RHEL/Rocky 9,
  Debian 12, Ubuntu 22.04, Fedora and newer), a FireWire port
  (firewire-ohci).
  Tested with a Fireface 800, firmware 0x24d.

Install
  chmod +x Ember800-*.run
  ./Ember800-*.run              asks: this machine only, or the network
  ./Ember800-*.run --local      the page only from this machine
  ./Ember800-*.run --lan        the page open to the network, with a token
No root needed: it goes to ~/opt/Ember800 and runs as a systemd user
service, ember800d, started at boot even without a login (linger).

  This machine:   http://127.0.0.1:8800/
  Network mode:   http://<address>:8800/?token=...  (printed by the
                  installer; the token is in ~/.config/ember800/token)

After installing
  ember800-setup --lan | --local      switch the mode
  ember800-setup --tray | --no-tray   add or remove the tray icon
  ember800-setup --uninstall          remove (settings stay)
  ember800-setup --delete-settings    remove with the settings
  systemctl --user status|restart|stop ember800d
  journalctl --user -u ember800d      the log
  ember800ctl                         command line (read-only while the
                                   service runs: status, flash, show)

Good to know
  - Tray icon (asked at install): shows whether the service runs and
    the Fireface is connected; click opens the mixer, right click has a
    menu. GNOME needs the AppIndicator extension. Hyprland doesn't read
    autostart entries: add hl.exec_cmd("~/opt/Ember800/ember800-tray")
    to its config (older versions: "exec-once = ~/opt/Ember800/ember800-tray"
    in hyprland.conf) and use a bar with a tray (Waybar "tray" module).
  - Nothing else to install: FFADO or other FireWire control software is
    not needed. Better not to run another one alongside Ember800, they
    would overwrite each other's settings.
  - One page controls the unit at a time; another one shows who has
    control and connects by itself when that page closes.
  - Without a login the service reaches the Fireface only if you are in
    the audio group: sudo usermod -aG audio $USER
  - "Save to device" stores settings and mixer in the Fireface; it loads
    them at power-up, without a computer. Mute, phase invert and loopback
    are not stored (the unit has no place for them); the service keeps
    them and sends them again.
  - Loopback (LB on an output, as in TotalMix): the computer records that
    output instead of the input with the same number, which still reaches
    the mixer. The output's name turns red, the input gets a red frame.
  - The service finds the unit again after it is switched off and on,
    and applies the last state (the Host LED goes out).
  - The page is plain http. In network mode keep it to your own network;
    from outside use a VPN, don't forward the port.

License
  MIT, see LICENSE (installed in ~/opt/Ember800).
  Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio
