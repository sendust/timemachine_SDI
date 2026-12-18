# Shared helpers for the hold_*.sh / prevent_all_updates.sh scripts (sourced, not run).
#
# Every package a script puts on hold is recorded in $STATE/<script>.list, so "undo" releases exactly
# those and never a hold that existed before (or that another script / a person made).

export LC_ALL=C   # comm / sort must agree on order
STATE=/var/lib/timemachine-hold
APT_CONF=/etc/apt/apt.conf.d/99timemachine-hold

say()  { printf '%s\n' "$*"; }
die()  { printf 'error: %s\n' "$*" >&2; exit 1; }
need_root() { [ "$(id -u)" = 0 ] || die "run with sudo: sudo $0 ${1:-apply}"; }

# installed packages (held or not) whose name matches an extended regex
installed_matching() {
  dpkg-query -W -f='${Package} ${db:Status-Status}\n' 2>/dev/null \
    | awk '$2 == "installed" {print $1}' | grep -E "$1" | sort -u || true
}

# hold_packages NAME PACKAGES... : hold the ones not held yet, record them under NAME
hold_packages() {
  local name=$1; shift
  mkdir -p "$STATE"
  local new=()
  mapfile -t new < <(comm -23 <(printf '%s\n' "$@" | sort -u) <(apt-mark showhold | sort -u))
  if [ ${#new[@]} -gt 0 ]; then
    apt-mark hold "${new[@]}" >/dev/null
    printf '%s\n' "${new[@]}" >>"$STATE/$name.list"
    sort -u -o "$STATE/$name.list" "$STATE/$name.list"
  fi
  say "  $# packages matched, ${#new[@]} newly held, $(( $# - ${#new[@]} )) were already held"
}

# unhold_packages NAME : release only what NAME held
unhold_packages() {
  local name=$1 f="$STATE/$1.list"
  if [ ! -s "$f" ]; then say "  nothing recorded for $name (holds made by others are left alone)"; return; fi
  # only packages still installed (apt-mark complains about removed ones)
  mapfile -t pk < <(comm -12 <(sort -u "$f") <(installed_matching '.'))
  [ ${#pk[@]} -gt 0 ] && apt-mark unhold "${pk[@]}" >/dev/null
  rm -f "$f"
  say "  released ${#pk[@]} packages held by $name"
}

# status_packages REGEX : held / not held among installed matches
status_packages() {
  local all held free=()
  all=$(installed_matching "$1")
  held=$(apt-mark showhold | sort -u)
  mapfile -t free < <(comm -23 <(printf '%s\n' $all | sed '/^$/d') <(printf '%s\n' "$held"))
  local n; n=$(printf '%s\n' $all | sed '/^$/d' | wc -l)
  say "  installed $n, held $(( n - ${#free[@]} ))"
  [ ${#free[@]} -gt 0 ] && say "  NOT held: ${free[*]}"
  return 0
}

# apt.conf drop-in, one key per line, merged by key (several scripts write into the same file)
conf_set() {   # conf_set 'APT::Periodic::Unattended-Upgrade' '"0"'
  mkdir -p "$(dirname "$APT_CONF")"
  touch "$APT_CONF"
  grep -vF "$1 " "$APT_CONF" >"$APT_CONF.tmp" || true
  printf '%s %s;\n' "$1" "$2" >>"$APT_CONF.tmp"
  sort -o "$APT_CONF" "$APT_CONF.tmp"
  rm -f "$APT_CONF.tmp"
}
conf_unset() {
  [ -f "$APT_CONF" ] || return 0
  grep -vF "$1 " "$APT_CONF" >"$APT_CONF.tmp" || true
  if [ -s "$APT_CONF.tmp" ]; then mv "$APT_CONF.tmp" "$APT_CONF"; else rm -f "$APT_CONF" "$APT_CONF.tmp"; fi
}

# unattended-upgrades must not even try packages with these name prefixes (belt and braces with holds)
blacklist_add() {   # blacklist_add NAME REGEX...
  local f="/etc/apt/apt.conf.d/52timemachine-$1-blacklist"
  { echo "// written by timemachine deploy/$(basename "$0"); undo removes it"
    echo 'Unattended-Upgrade::Package-Blacklist {'
    shift
    for r in "$@"; do printf '    "%s";\n' "$r"; done
    echo '};'; } >"$f"
}
blacklist_rm() { rm -f "/etc/apt/apt.conf.d/52timemachine-$1-blacklist"; }

unit_state() {   # enabled/disabled/masked + active state, or "absent"
  if systemctl list-unit-files "$1" --no-legend 2>/dev/null | grep -q .; then
    printf '%-34s %s / %s\n' "$1" "$(systemctl is-enabled "$1" 2>/dev/null)" "$(systemctl is-active "$1" 2>/dev/null)"
  else
    printf '%-34s absent\n' "$1"
  fi
}
