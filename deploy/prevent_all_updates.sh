#!/usr/bin/env bash
# Prevent EVERY update on an on-air machine: nothing changes unless a person does it on purpose.
#
#   1. hold_kernel_update.sh, hold_driver_update.sh, hold_security_update.sh
#   2. no automatic apt at all: package-list refresh, download, autoclean off; apt-daily timers masked
#   3. every other automatic updater off: snap refresh (held forever), fwupd firmware refresh,
#      PackageKit, update-notifier, motd-news, Ubuntu Pro apt news, release-upgrade prompt
#   4. every installed package on hold: a manual `apt upgrade` / `full-upgrade` changes nothing
#
#   sudo deploy/prevent_all_updates.sh          apply (default)
#        deploy/prevent_all_updates.sh status
#   sudo deploy/prevent_all_updates.sh undo     back to Ubuntu defaults, releasing only holds made by
#                                               these scripts (earlier holds stay)
#
# Planned update later (maintenance window, Backup on air):
#   sudo deploy/prevent_all_updates.sh undo && sudo apt update && sudo apt upgrade
#   ... test (DeckLink, NVENC, a recording + playout) ... then apply again.
# Installing a NEW package while everything is held may fail with "held broken packages" when it needs
# a newer library: do it in the same window, after undo.
set -euo pipefail
DIR="$(dirname "$(readlink -f "$0")")"
. "$DIR/hold_lib.sh"
NAME=all
TIMERS=(apt-daily.timer apt-daily-upgrade.timer unattended-upgrades.service fwupd-refresh.timer
        packagekit.service motd-news.timer update-notifier-download.timer update-notifier-motd.timer)

case "${1:-apply}" in
  apply)
    need_root apply
    say "[1/4] kernel";   "$DIR/hold_kernel_update.sh" apply
    say "[1/4] drivers";  "$DIR/hold_driver_update.sh" apply
    say "[1/4] security"; "$DIR/hold_security_update.sh" apply
    say "[2/4] automatic apt"
    conf_set 'APT::Periodic::Enable' '"0"'
    conf_set 'APT::Periodic::Update-Package-Lists' '"0"'
    conf_set 'APT::Periodic::AutocleanInterval' '"0"'
    say "  $APT_CONF: APT::Periodic all 0"
    say "[3/4] other updaters"
    for u in "${TIMERS[@]}"; do
      if systemctl list-unit-files "$u" --no-legend 2>/dev/null | grep -q .; then
        systemctl stop "$u" >/dev/null 2>&1 || true
        systemctl mask "$u" >/dev/null 2>&1 && say "  masked $u"
      fi
    done
    if command -v snap >/dev/null && systemctl is-active -q snapd.service; then
      snap refresh --hold >/dev/null 2>&1 && say "  snap: auto-refresh held (forever)" || say "  snap: could not hold refreshes"
    fi
    if [ -f /etc/update-manager/release-upgrades ]; then
      [ -f /etc/update-manager/release-upgrades.timemachine-orig ] ||
        cp -p /etc/update-manager/release-upgrades /etc/update-manager/release-upgrades.timemachine-orig
      sed -i 's/^Prompt=.*/Prompt=never/' /etc/update-manager/release-upgrades
      say "  release upgrade prompt: never"
    fi
    command -v pro >/dev/null && pro config set apt_news=false >/dev/null 2>&1 && say "  Ubuntu Pro apt news: off" || true
    say "[4/4] hold every installed package"
    mapfile -t pk < <(installed_matching '.')
    hold_packages "$NAME" "${pk[@]}"
    say "done. Check: $0 status"
    ;;
  status)
    "$DIR/hold_kernel_update.sh" status
    "$DIR/hold_driver_update.sh" status
    "$DIR/hold_security_update.sh" status
    say "automatic updaters:"
    for u in "${TIMERS[@]}" snapd.service; do printf '  '; unit_state "$u"; done
    command -v snap >/dev/null && snap refresh --time 2>/dev/null | grep -E '^hold' | sed 's/^/  snap /' || true
    say "all packages:"
    status_packages '.' | head -n 1
    say "  ($(apt list --upgradable 2>/dev/null | grep -c / || true) upgradable since the last apt update; held = not installed)"
    ;;
  undo)
    need_root undo
    unhold_packages "$NAME"
    for u in "${TIMERS[@]}"; do systemctl unmask "$u" >/dev/null 2>&1 || true; done
    systemctl enable --now apt-daily.timer apt-daily-upgrade.timer fwupd-refresh.timer motd-news.timer >/dev/null 2>&1 || true
    say "  timers unmasked and enabled"
    conf_unset 'APT::Periodic::Enable'
    conf_unset 'APT::Periodic::Update-Package-Lists'
    conf_unset 'APT::Periodic::AutocleanInterval'
    command -v snap >/dev/null && snap refresh --unhold >/dev/null 2>&1 && say "  snap: auto-refresh back on" || true
    if [ -f /etc/update-manager/release-upgrades.timemachine-orig ]; then
      mv /etc/update-manager/release-upgrades.timemachine-orig /etc/update-manager/release-upgrades
      say "  release upgrade prompt: restored"
    fi
    command -v pro >/dev/null && pro config set apt_news=true >/dev/null 2>&1 || true
    "$DIR/hold_security_update.sh" undo
    "$DIR/hold_driver_update.sh" undo
    "$DIR/hold_kernel_update.sh" undo
    ;;
  *) die "usage: $0 [apply|status|undo]" ;;
esac
