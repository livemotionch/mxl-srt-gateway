#!/usr/bin/env bash
# An egress listener with srt.max_callers 4 (SrtFanout, 1.5.1-lm.9): four ffmpeg callers connect,
# one is killed (SIGKILL) and one frozen (SIGSTOP: it stops reading and acknowledging, as a caller
# behind a link that can no longer take the stream), a fifth is turned away while four are
# connected. The two healthy callers must get the whole stream (every frame, no gap in the PTS),
# the egress keeps its rate, and the status counts the callers, the rejected one and the dropped
# ones. A sixth caller that comes after the drops is accepted again.
# Usage: tests/integration/multi_caller.sh [gateway] [flow-writer]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BIN="${1:-$ROOT/build/mxl-srt-gateway}"
WRITER="${2:-$(dirname "$BIN")/mxl-srt-flow-writer}"
SECONDS_MEASURED="${SRTGW_CALLERS_SECONDS:-20}"
WORK="$(mktemp -d)"
SRC_ID=5a5a5a5a-0000-4000-8000-000000000004
VIDEO=5a5a5a5a-0000-4000-8000-0000000000f1
AUDIO=5a5a5a5a-0000-4000-8000-0000000000f2
PORT=19612
URL="srt://127.0.0.1:$PORT?mode=caller&transtype=live&latency=120000"
PIDS=()
WPID=""
GW=""
cleanup() {
  rc=$?
  [ "$rc" = 0 ] || tail -n 60 "$WORK/gw.log" >&2 || true
  for p in "${PIDS[@]}"; do kill -CONT "$p" 2>/dev/null || true; kill -9 "$p" 2>/dev/null || true; done
  kill $GW $WPID 2>/dev/null || true
  [ -n "${SRTGW_KEEP_WORK:-}" ] && echo "kept $WORK" >&2 || rm -rf "$WORK"
}
trap cleanup EXIT

cat > "$WORK/config.json" <<EOF
{
  "WEB_PORT": 18180,
  "LOG_LEVEL": "info",
  "SRT_PORT_RANGE": "19600-19699",
  "MXL_DOMAIN_SCAN_PATH": "$WORK/mxl",
  "MXL_OUTPUT_DOMAIN_DIR": "$WORK/mxl/out",
  "STATE_DIR": "$WORK/state",
  "DECODER": "cpu",
  "ENCODER": "cpu",
  "channels": [
    {
      "id": "tx1",
      "label": "TX1",
      "direction": "egress",
      "srt": {"mode": "listener", "local_address": "127.0.0.1", "local_port": $PORT, "latency_ms": 120, "max_callers": 4},
      "target": {"width": 1280, "height": 720, "scan": "progressive", "rate": "25"},
      "egress": {"codec": "h264", "bitrate": 4000000, "preset": "ultrafast", "tune": "zerolatency", "gop_seconds": 1,
                 "audio_tracks": [{"codec": "aac", "layout": "stereo", "channels": [0, 1], "language": "eng"}]}
    }
  ]
}
EOF

api() {
  python3 - "$@" <<'PY'
import json, sys, urllib.request
method, path = sys.argv[1], sys.argv[2]
body = sys.argv[3].encode() if len(sys.argv) > 3 else None
req = urllib.request.Request("http://127.0.0.1:18180/api/v1" + path, data=body, method=method, headers={"content-type": "application/json"})
print(urllib.request.urlopen(req, timeout=5).read().decode())
PY
}
connected() {
  api GET /channels/tx1/status | python3 -c 'import json,sys; print(json.load(sys.stdin)["srt"].get("callers_connected", -1))'
}
wait_connected() {
  for _ in $(seq 1 40); do
    [ "$(connected)" = "$1" ] && return 0
    sleep 0.25
  done
  echo "expected $1 callers, have $(connected)" >&2
  return 1
}
# A caller that records the video as it comes (stream copy), for `seconds`.
record() {
  ffmpeg -nostdin -hide_banner -loglevel error -i "$URL" -map 0:v -c copy -t "$2" -f mpegts "$WORK/$1.ts" > "$WORK/$1.log" 2>&1 &
  PIDS+=($!)
}

mkdir -p "$WORK/mxl"
"$WRITER" "$WORK/mxl/src" "$SRC_ID" "$VIDEO" 300 "$AUDIO" &
WPID=$!
for _ in $(seq 1 40); do
  [ -e "$WORK/mxl/src/$VIDEO.mxl-flow/data" ] && break
  sleep 0.05
done
SRTGW_CONFIG_FILE="$WORK/config.json" stdbuf -oL -eL "$BIN" > "$WORK/gw.log" 2>&1 &
GW=$!
for _ in $(seq 1 20); do
  api GET /channels >/dev/null 2>&1 && break
  sleep 0.5
done
api POST /channels/tx1/route "{\"video_active\":true,\"video_domain\":\"$SRC_ID\",\"video_flow\":\"$VIDEO\",\"audio_flow\":\"$AUDIO\"}" >/dev/null
sleep 2

record a "$SECONDS_MEASURED"
record b "$SECONDS_MEASURED"
record killed 600
KILLED=${PIDS[-1]}
record frozen 600
FROZEN=${PIDS[-1]}
wait_connected 4
# A fifth while four are connected: turned away (max_callers).
record extra 5
sleep 3
kill -9 "$KILLED"
kill -STOP "$FROZEN"
api GET /channels/tx1/status > "$WORK/during.json"
# The killed and the frozen caller are gone within a few seconds (SRT's peer idle timeout, or
# the queue too old), the others go on.
for _ in $(seq 1 40); do
  [ "$(connected)" = "2" ] && break
  sleep 0.25
done
# One more caller after the drops: accepted.
record late 4
sleep 2
api GET /channels/tx1/status > "$WORK/late.json"
wait "${PIDS[0]}" "${PIDS[1]}" || true
api GET /channels/tx1/status > "$WORK/after.json"
grep -E "srt_connected|srt_rejected|srt_caller_dropped|srt_fanout" "$WORK/gw.log" | cut -c1-240 || true

python3 - "$WORK" "$SECONDS_MEASURED" <<'PY'
import json, subprocess, sys
work, seconds = sys.argv[1], float(sys.argv[2])
during = json.load(open(f"{work}/during.json"))["srt"]
late = json.load(open(f"{work}/late.json"))["srt"]
after = json.load(open(f"{work}/after.json"))["srt"]
def pts(name):
    out = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries", "packet=pts", "-of", "csv=p=0", f"{work}/{name}.ts"],
                         capture_output=True, text=True).stdout
    return [int(x.strip(",")) for x in out.split() if x.strip(",").lstrip("-").isdigit()]
ok = True
def check(cond, text):
    global ok
    print(("ok   " if cond else "FAIL ") + text)
    ok = ok and cond
check(during["max_callers"] == 4, "max_callers 4 in the status")
check(during["callers_rejected_full"] >= 1, f"the fifth caller was turned away ({during['callers_rejected_full']})")
dropped = after["callers_dropped"]
check(dropped["lost"] + dropped["behind"] >= 2, f"the killed and the frozen caller were dropped ({dropped})")
check(late["callers_connected"] == 3, f"a caller after the drops is accepted ({late['callers_connected']} connected)")
for name in ("a", "b"):
    p = sorted(pts(name))
    steps = [b - a for a, b in zip(p, p[1:])]
    gaps = [s for s in steps if s > 3600 * 1.5]
    expected = seconds * 25
    check(len(p) >= expected - 25 * 1.5, f"caller {name}: {len(p)} frames of about {expected:.0f}")
    check(not gaps, f"caller {name}: no gap in the PTS ({gaps[:5]})")
for c in after["callers"]:
    print("caller", c["peer"], "rtt", c["rtt_ms"], "loss", c["loss"], "retrans", c["retrans"], "queue_ms", c["queue_ms"], "sent", c["sent_bytes"])
sys.exit(0 if ok else 1)
PY

kill -TERM "$GW" || true
wait "$GW" || true
echo "multi caller ok"
