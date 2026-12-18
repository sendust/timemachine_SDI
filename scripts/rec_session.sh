#!/usr/bin/env bash
# PoC recorder: one session = one ffmpeg run, frame 0 aligned to a known system time.
# Usage: rec_session.sh [root] [device]
set -euo pipefail
ROOT=${1:-/mnt/raid0_old/timeshift}
DEV=${2:-DeckLink Duo (1)}
T0=$(( $(date +%s) + 3 ))                       # start on the frame nearest to T0 (whole second)
SES="$ROOT/$(date -d "@$T0" +%Y%m%d_%H%M%S)"
mkdir -p "$SES"
printf '{"t0": %d.0, "device": "%s", "format": "1080i5994", "codec": "xdcam50_ts", "segment_frames": 30}\n' "$T0" "$DEV" > "$SES/session.json"
cd "$SES"
exec ffmpeg -hide_banner -nostdin -loglevel warning -stats_period 10 \
  -f decklink -format_code Hi59 -channels 8 -audio_depth 32 -raw_format yuv422p10 \
  -wait_for_ntp "$(date -d "@$T0" '+%Y-%m-%d %H:%M:%S.00')" -i "$DEV" \
  -map 0:v -map 0:a \
  -c:v mpeg2video -pix_fmt yuv422p -flags +ildct+ilme+cgop -field_order tt -profile:v 0 -level:v 2 \
  -g 15 -bf 2 -mpv_flags strict_gop -sc_threshold 1000000000 \
  -b:v 50M -maxrate 50M -minrate 50M -bufsize 35000k -threads 8 \
  -af asetnsamples=n=1600:p=0 -c:a s302m -strict -2 \
  -f segment -segment_time 1.001 -segment_format mpegts -reset_timestamps 0 \
  -segment_list index.csv -segment_list_type csv -segment_list_flags +live \
  seg_%06d.ts
