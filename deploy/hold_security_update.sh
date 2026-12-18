#!/usr/bin/env bash
# Stop AUTOMATIC security updates (unattended-upgrades). Security patches are then installed by hand in
# a maintenance window: `sudo apt update && sudo apt upgrade` (held kernel / drivers stay where they are).
#
# Why: unattended-upgrades installs and restarts things (libc, openssl, systemd, ... and the services that
# use them via needrestart) whenever the daily timer fires - also in the middle of a live programme.
#
#   sudo deploy/hold_security_update.sh          apply (default)
#        deploy/hold_security_update.sh status
#   sudo deploy/hold_security_update.sh undo
#
# Package lists are still refreshed daily (apt update only, nothing installed), so `apt list --upgradable`
# shows what is pending. Ubuntu Pro Livepatch (live kernel patching), if enabled, is disabled too.
set -euo pipefail
. "$(dirname "$(readlink -f "$0")")/hold_lib.sh"

case "${1:-apply}" in
  apply)
    need_root apply
    conf_set 'APT::Periodic::Unattended-Upgrade' '"0"'
    conf_set 'APT::Periodic::Download-Upgradeable-Packages' '"0"'
    say "  $APT_CONF: Unattended-Upgrade 0, Download-Upgradeable-Packages 0 (overrides 20auto-upgrades)"
    systemctl disable --now unattended-upgrades.service apt-daily-upgrade.timer >/dev/null 2>&1 || true
    say "  unattended-upgrades.service, apt-daily-upgrade.timer: disabled and stopped"
    if command -v canonical-livepatch >/dev/null && canonical-livepatch status >/dev/null 2>&1; then
      pro disable livepatch >/dev/null 2>&1 && say "  livepatch: disabled" || say "  livepatch: could not disable (check: pro status)"
    fi
    ;;
  status)
    say "security updates:"
    apt-config dump 2>/dev/null | grep -E 'APT::Periodic::(Unattended-Upgrade|Download-Upgradeable-Packages|Update-Package-Lists) ' | sed 's/^/  /'
    for u in unattended-upgrades.service apt-daily-upgrade.timer; do printf '  '; unit_state "$u"; done
    n=$(apt list --upgradable 2>/dev/null | grep -c -- '-security' || true)
    say "  pending security updates (from the last apt update): $n"
    ;;
  undo)
    need_root undo
    conf_unset 'APT::Periodic::Unattended-Upgrade'
    conf_unset 'APT::Periodic::Download-Upgradeable-Packages'
    systemctl enable --now unattended-upgrades.service apt-daily-upgrade.timer >/dev/null 2>&1 || true
    say "  automatic security updates: back on (20auto-upgrades applies again)"
    ;;
  *) die "usage: $0 [apply|status|undo]" ;;
esac
