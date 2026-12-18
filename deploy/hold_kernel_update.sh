#!/usr/bin/env bash
# Hold the Linux kernel where it is: no new kernel, headers, modules or firmware from apt (manual
# `apt upgrade` / `full-upgrade` and unattended-upgrades alike).
#
# Why: a new kernel rebuilds the DeckLink (desktopvideo) and NVIDIA DKMS modules at the next boot. A
# failed or mismatched rebuild = no DeckLink device = no output. Kernels change only in a planned window.
#
#   sudo deploy/hold_kernel_update.sh          apply (default)
#        deploy/hold_kernel_update.sh status   what is held, what is not
#   sudo deploy/hold_kernel_update.sh undo     release only the holds THIS script made
#
# Held: the meta packages (linux-generic, linux-image-generic, linux-headers-generic, hwe...) - these are
# what pull a new kernel version in - plus the running kernel's image/modules/headers/tools, firmware and
# linux-libc-dev. Run again after a planned kernel change to hold the new one.
set -euo pipefail
. "$(dirname "$(readlink -f "$0")")/hold_lib.sh"
NAME=kernel
RE='^linux-(image|headers|modules|main-modules|modules-extra|generic|signed|hwe|lowlatency|virtual|tools|cloud-tools|buildinfo|objects|firmware|libc-dev)([-.].*)?$|^linux-(generic|image|headers)$'

case "${1:-apply}" in
  apply)
    need_root apply
    say "kernel: running $(uname -r)"
    mapfile -t pk < <(installed_matching "$RE")
    [ ${#pk[@]} -gt 0 ] || die "no kernel packages found (pattern: $RE)"
    hold_packages "$NAME" "${pk[@]}"
    blacklist_add "$NAME" 'linux-'
    say "  unattended-upgrades: linux-* blacklisted"
    ;;
  status)
    say "kernel: running $(uname -r)"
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
