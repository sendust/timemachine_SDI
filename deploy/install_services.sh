#!/bin/bash
# Install timemachine as three independent systemd services (start at boot, restart on failure):
#   tm-recorder  input SDI -> 1 s TS segments + storage retention      (python -m backend.recorder)
#   tm-playout   segments -> output SDI (C++ DeckLink daemon)          (python -m backend.run_playout -> exec)
#   tm-api       web UI / previews / scene analysis                    (python -m backend.main)
# None requires another: a crash or restart of one never stops the others.
#
#   sudo ./deploy/install_services.sh [user]       install, enable, start
#   sudo ./deploy/install_services.sh --uninstall  stop, disable, remove
set -euo pipefail
[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SERVICES="tm-recorder tm-playout tm-api"
RULE=/etc/sudoers.d/timemachine
SYSTEMCTL="$(command -v systemctl)"

if [ "${1:-}" = "--uninstall" ]; then
  for s in $SERVICES; do systemctl disable --now $s.service 2>/dev/null || true; rm -f /etc/systemd/system/$s.service; done
  rm -f "$RULE"
  systemctl daemon-reload
  echo "removed. Development runner: ./run.sh start"
  exit 0
fi

USER_NAME="${1:-${SUDO_USER:-}}"
[ -n "$USER_NAME" ] && [ "$USER_NAME" != root ] || { echo "usage: sudo $0 <user>"; exit 1; }
[ -x "$ROOT/.venv/bin/python" ] || { echo "$ROOT/.venv/bin/python not found"; exit 1; }
[ -x "$ROOT/playout/build/tm-playout" ] || { echo "build the playout first: make -C playout"; exit 1; }

# processes started by ./run.sh hold the DeckLink devices and the HTTP port
sudo -u "$USER_NAME" "$ROOT/run.sh" stop all || true
mkdir -p "$ROOT/logs" "$ROOT/run" "$ROOT/data"
chown "$USER_NAME": "$ROOT/logs" "$ROOT/run" "$ROOT/data"

unit() {   # name, description, module, extra [Service] lines
  cat > /etc/systemd/system/$1.service <<EOF
[Unit]
Description=$2
After=network-online.target
Wants=network-online.target

[Service]
User=$USER_NAME
WorkingDirectory=$ROOT
ExecStart=$ROOT/.venv/bin/python -m $3
Restart=always
RestartSec=2
TimeoutStopSec=15
StandardOutput=append:$ROOT/logs/${1#tm-}.log
StandardError=append:$ROOT/logs/${1#tm-}.log
$4

[Install]
WantedBy=multi-user.target
EOF
}
unit tm-recorder "timemachine recorder (input SDI -> segments)" backend.recorder "Nice=-5"
unit tm-playout "timemachine playout (segments -> output SDI)" backend.run_playout \
"Nice=-10
LimitMEMLOCK=infinity
RestartSec=1"
unit tm-api "timemachine web UI / API" backend.main ""

cat > "$RULE" <<EOF
$USER_NAME ALL=(root) NOPASSWD: $SYSTEMCTL start tm-recorder.service, $SYSTEMCTL stop tm-recorder.service, $SYSTEMCTL restart tm-recorder.service, \
 $SYSTEMCTL start tm-playout.service, $SYSTEMCTL stop tm-playout.service, $SYSTEMCTL restart tm-playout.service, \
 $SYSTEMCTL start tm-api.service, $SYSTEMCTL stop tm-api.service, $SYSTEMCTL restart tm-api.service
EOF
chmod 440 "$RULE"
visudo -cf "$RULE" >/dev/null

systemctl daemon-reload
for s in $SERVICES; do systemctl enable --now $s.service; done
systemctl --no-pager --lines=0 status $SERVICES || true
echo "installed. ./run.sh start|stop|restart [recorder|playout|api] now goes through systemctl."
