#!/bin/bash
# Development runner (without systemd): ./run.sh [start|stop|restart|status] [recorder|playout|api|all]
# In production the three run as systemd services (deploy/install_services.sh); then this script
# only forwards to systemctl.
cd "$(dirname "$0")"
mkdir -p logs run data
PY=.venv/bin/python
declare -A CMD=(
  [recorder]="$PY -m backend.recorder"
  [playout]="$PY -m backend.run_playout"
  [api]="$PY -m backend.main"
)
if [ -f /etc/systemd/system/tm-api.service ] && [ "${1:-}" != status ]; then
  w=${2:-all}; [ "$w" = all ] && w="recorder playout api"
  for s in $w; do sudo -n systemctl "${1:-start}" "tm-$s.service"; done
  exit
fi
pidf() { echo "run/$1.pid"; }
alive() { [ -f "$(pidf $1)" ] && kill -0 "$(cat "$(pidf $1)")" 2>/dev/null; }
start() {
  alive $1 && { echo "$1 already running"; return; }
  nohup ${CMD[$1]} >> logs/$1.log 2>&1 &
  echo $! > "$(pidf $1)"; echo "$1 started (pid $!)"
}
stop() {
  alive $1 || { rm -f "$(pidf $1)"; return; }
  local p; p=$(cat "$(pidf $1)"); kill "$p"
  for _ in $(seq 80); do kill -0 "$p" 2>/dev/null || break; sleep 0.1; done
  kill -9 "$p" 2>/dev/null; rm -f "$(pidf $1)"; echo "$1 stopped"
}
which=${2:-all}; [ "$which" = all ] && which="recorder playout api"
case "${1:-start}" in
  start) for s in $which; do start $s; done ;;
  stop) for s in $which; do stop $s; done ;;
  restart) for s in $which; do stop $s; start $s; done ;;
  status) for s in recorder playout api; do alive $s && echo "$s: running (pid $(cat "$(pidf $s)"))" || echo "$s: stopped"; done ;;
esac
