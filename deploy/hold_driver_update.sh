#!/usr/bin/env bash
# Hold the hardware drivers: Blackmagic Desktop Video (DeckLink), NVIDIA driver + CUDA, and dkms.
#
# Why: tm-playout is linked against the DeckLink API of the installed Desktop Video (SDK 12.4 headers,
# driver 16.0.1) and the PGM preview / ffmpeg use NVENC of driver 580 (Pascal needs ffnvcodec 13.0
# headers with this driver). A driver update under a running system = card or encoder gone until a
# reboot, possibly with a different API. Drivers change only in a planned window, with a test.
#
#   sudo deploy/hold_driver_update.sh          apply (default)
#        deploy/hold_driver_update.sh status
#   sudo deploy/hold_driver_update.sh undo     release only the holds THIS script made
#
# Also turns off ubuntu-drivers' automatic driver selection by blacklisting the same names in
# unattended-upgrades. /usr/local/bin/ffmpeg and MediaMTX are not apt packages: apt never touches them.
set -euo pipefail
. "$(dirname "$(readlink -f "$0")")/hold_lib.sh"
NAME=driver
RE='^(nvidia-.*|libnvidia-.*|xserver-xorg-video-nvidia.*|cuda-.*|libcuda.*|libcudart.*|libnvcuvid.*|libnvidia-encode.*|desktopvideo.*|mediaexpress.*|blackmagic.*|dkms|libxnvctrl.*)$'

case "${1:-apply}" in
  apply)
    need_root apply
    mapfile -t pk < <(installed_matching "$RE")
    [ ${#pk[@]} -gt 0 ] || die "no driver packages found (pattern: $RE)"
    say "drivers: $(dpkg-query -W -f='${Version}' desktopvideo 2>/dev/null | sed 's/^/desktopvideo /') $(cat /proc/driver/nvidia/version 2>/dev/null | grep -o 'Kernel Module.*[0-9]\+\.[0-9.]\+' | head -1)"
    hold_packages "$NAME" "${pk[@]}"
    blacklist_add "$NAME" 'nvidia-' 'libnvidia-' 'cuda-' 'libcuda' 'desktopvideo' 'dkms'
    say "  unattended-upgrades: driver names blacklisted"
    ;;
  status)
    say "drivers:"
    status_packages "$RE"
    [ -f /etc/apt/apt.conf.d/52timemachine-$NAME-blacklist ] && say "  unattended-upgrades blacklist: on" || say "  unattended-upgrades blacklist: off"
    ;;
  undo)
    need_root undo
    unhold_packages "$NAME"
    blacklist_rm "$NAME"
    ;;
  *) die "usage: $0 [apply|status|undo]" ;;
esac
