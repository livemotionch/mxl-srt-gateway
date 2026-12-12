#!/usr/bin/env bash
# RTMP inputs and listeners end to end (SPECIFICATION.md §6.6, §6.7), without a registry:
# 1. An ingest listener: FFmpeg publishes a test pattern (H.264 + AAC, as OBS would) to
#    rtmp://127.0.0.1:<port>/live/<key>; the channel decodes it (state running, frames, source
#    format) and gives its peer_url without the key. A publisher with another stream name is
#    refused (the FFmpeg patch) and counted; the right one publishes again afterwards.
# 2. An ingest caller: an FFmpeg RTMP server serves a stream; the channel plays url/stream_key.
# 3. An egress listener: mxl-srt-flow-writer -> mxl-encoder (H.264 + AAC) -> a gateway egress with
#    rtmp.mode listener; a player with another stream name is refused, the right one gets FLV with
#    H.264 and AAC that decodes cleanly; when it leaves, the next player gets the stream again.
# The stream keys are never in the status, the channel JSON or the log.
# Needs ffmpeg and ffprobe on PATH (any version that can listen for and serve RTMP).
# Usage: tests/integration/rtmp_listen.sh [gateway] [mxl-encoder] [flow-writer]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
GWBIN="${1:-$ROOT/build/mxl-srt-gateway}"
ENCBIN="${2:-$(dirname "$GWBIN")/mxl-encoder}"
WRITER="${3:-$(dirname "$GWBIN")/mxl-srt-flow-writer}"
WORK="$(mktemp -d "${CODED_TEST_DIR:-/dev/shm}/rtmp-listen.XXXXXX")"
SRC_ID=5a5a5a5a-0000-4000-8000-000000000005
VIDEO=5a5a5a5a-0000-4000-8000-0000000000f1
AUDIO=5a5a5a5a-0000-4000-8000-0000000000f2
GW_PORT=18410; A_PORT=18420
IN_PORT=19910; OUT_PORT=19911; SERVER_PORT=19360
IN_KEY="obs-key-0815"; OUT_KEY="player-key-4242"; SERVER_KEY="server-key-77"
PIDS=()
trap 'rc=$?; [ "$rc" = 0 ] || { tail -n 60 "$WORK/gw.log"; tail -n 8 "$WORK"/*.ff.log; } >&2 || true; kill ${PIDS[@]:-} 2>/dev/null || true; wait 2>/dev/null || true; rm -rf "$WORK"' EXIT

http() {
  python3 - "$@" <<'PY'
import sys, urllib.request, urllib.error
method, url = sys.argv[1], sys.argv[2]
body = sys.argv[3].encode() if len(sys.argv) > 3 else None
req = urllib.request.Request(url, data=body, method=method, headers={"content-type": "application/json"})
try:
    print(urllib.request.urlopen(req, timeout=10).read().decode())
except urllib.error.HTTPError as e:
    print(e.read().decode()); sys.exit(1)
PY
}
jget() { python3 -c 'import json,sys; d=json.load(sys.stdin); exec("print(" + sys.argv[1] + ")")' "$1"; }
status() { http GET "http://127.0.0.1:$GW_PORT/api/v1/channels/$1/status"; }
fail() { echo "FAIL: $*"; exit 1; }
# A test pattern as an RTMP publisher (OBS-like: H.264 + AAC); extra ffmpeg output args follow.
publish() { # url seconds log
  ffmpeg -hide_banner -loglevel info -re -f lavfi -i "testsrc2=size=1280x720:rate=25" -f lavfi -i "sine=frequency=1000:sample_rate=48000" \
    -t "$2" -c:v libx264 -preset ultrafast -tune zerolatency -g 25 -pix_fmt yuv420p -c:a aac -ac 2 -b:a 128k -f flv "$1" > "$3" 2>&1
}

# The coded sources for the egress listener (started first: the encoder takes a few seconds).
mkdir -p "$WORK/mxl"
"$WRITER" "$WORK/mxl/src" "$SRC_ID" "$VIDEO" 600 "$AUDIO" marks > "$WORK/writer.log" 2>&1 &
PIDS+=($!)
for _ in $(seq 1 40); do [ -e "$WORK/mxl/src/$VIDEO.mxl-flow/data" ] && break; sleep 0.05; done
DOC_A='{"name":"Enc A","video":{"codec":"h264","width":1280,"height":720,"rate":"25","bitrate":3000000,"gop_seconds":1.0,"preset":"ultrafast"},
 "audio_tracks":[{"id":"de","codec":"aac","layout":"stereo","bitrate":160000,"language":"deu","label":"Deutsch","routes":[{"receiver":1,"channel":1},{"receiver":1,"channel":2}]}]}'
MXL_DOMAIN_SCAN_PATH="$WORK/mxl" MXL_OUTPUT_DOMAIN_DIR="$WORK/mxl/enc-A" STATE_DIR="$WORK/state-A" WEB_PORT="$A_PORT" NMOS_PORT="$((A_PORT + 5))" \
  ENCODER=cpu NMOS_SEED="rtmp-listen-A" ENCODER_NAME="Enc A" ENCODER_CONFIG_JSON="$DOC_A" \
  ENCODER_TEST_VIDEO_FLOW="$SRC_ID/$VIDEO" ENCODER_TEST_AUDIO_FLOWS="$SRC_ID/$AUDIO" \
  stdbuf -oL -eL "$ENCBIN" >> "$WORK/A.log" 2>&1 &
PIDS+=($!)
for _ in $(seq 1 40); do http GET "http://127.0.0.1:$A_PORT/livez" >/dev/null 2>&1 && break; sleep 0.25; done
SA="$(http GET "http://127.0.0.1:$A_PORT/api/v1/status")"
DOM_A="$(echo "$SA" | jget 'd["domain_id"]')"
A_VIDEO="$(echo "$SA" | jget 'd["video"]["flow_id"]')"
A_DE="$(echo "$SA" | jget "[t['flow_id'] for t in d['audio'] if t['id']=='de'][0]")"

# The RTMP server the caller ingest plays from (stock FFmpeg serves any stream name).
ffmpeg -hide_banner -loglevel info -re -f lavfi -i "testsrc2=size=1920x1080:rate=50" -f lavfi -i "sine=frequency=440:sample_rate=48000" \
  -c:v libx264 -preset ultrafast -tune zerolatency -g 50 -pix_fmt yuv420p -c:a aac -ac 2 \
  -f flv -listen 1 -timeout 60 "rtmp://127.0.0.1:$SERVER_PORT/live/$SERVER_KEY" > "$WORK/server.ff.log" 2>&1 &
PIDS+=($!)

cat > "$WORK/gw.json" <<EOF
{
  "WEB_PORT": $GW_PORT, "NMOS_PORT": $((GW_PORT + 5)), "LOG_LEVEL": "info", "SRT_PORT_RANGE": "19900-19999", "DECODER": "cpu",
  "MXL_DOMAIN_SCAN_PATH": "$WORK/mxl", "MXL_OUTPUT_DOMAIN_DIR": "$WORK/mxl/gw", "STATE_DIR": "$WORK/gwstate",
  "SRT_PEER_URL_HOST": "gw.example.net",
  "channels": [
    {"id": "obs", "label": "OBS", "direction": "ingest",
     "rtmp": {"mode": "listener", "local_port": $IN_PORT, "stream_key": "$IN_KEY"},
     "target": {"width": 1920, "height": 1080, "scan": "progressive", "rate": "50"}},
    {"id": "pull", "label": "Pull", "direction": "ingest",
     "rtmp": {"url": "rtmp://127.0.0.1:$SERVER_PORT/live", "stream_key": "$SERVER_KEY"},
     "target": {"width": 1920, "height": 1080, "scan": "progressive", "rate": "50"}},
    {"id": "play", "label": "Player", "direction": "egress",
     "rtmp": {"mode": "listener", "local_port": $OUT_PORT, "stream_key": "$OUT_KEY"},
     "egress": {"source": "coded", "streams": [{"receiver": "video"}, {"receiver": "audio-1"}]}}
  ]
}
EOF
SRTGW_CONFIG_FILE="$WORK/gw.json" stdbuf -oL -eL "$GWBIN" > "$WORK/gw.log" 2>&1 &
PIDS+=($!)
for _ in $(seq 1 40); do http GET "http://127.0.0.1:$GW_PORT/api/v1/channels" >/dev/null 2>&1 && break; sleep 0.25; done
route() { http POST "http://127.0.0.1:$GW_PORT/api/v1/channels/play/coded-route" "{\"receiver\":\"$1\",\"domain_id\":\"$DOM_A\",\"flow_id\":\"$2\"}" > /dev/null; }
route video "$A_VIDEO"; route audio-1 "$A_DE"

# 1. Ingest listener.
ST="$(status obs)"
[ "$(echo "$ST" | jget 'd["protocol"], d["rtmp"]["mode"]')" = "rtmp listener" ] || fail "obs protocol/mode"
[ "$(echo "$ST" | jget 'd["peer_url"]')" = "rtmp://gw.example.net:$IN_PORT/live" ] || fail "obs peer_url $(echo "$ST" | jget 'd["peer_url"]')"
# Another stream name: refused.
if publish "rtmp://127.0.0.1:$IN_PORT/live/wrong-key" 3 "$WORK/wrong-in.ff.log"; then fail "a wrong key published"; fi
sleep 1
ST="$(status obs)"
echo "obs after a wrong key: $(echo "$ST" | jget 'd["rtmp"]["connected"], d["rtmp"]["failures"], d["rtmp"]["last_error"]')"
[ "$(echo "$ST" | jget 'd["rtmp"]["failures"] >= 1 and not d["rtmp"]["connected"]')" = True ] || fail "wrong key not refused"
publish "rtmp://127.0.0.1:$IN_PORT/live/$IN_KEY" 14 "$WORK/obs.ff.log" &
PUB=$!; PIDS+=($PUB)
sleep 9
ST="$(status obs)"
echo "obs: $(echo "$ST" | jget 'd["state"], d["source_format"], d["frames"], d["rtmp"]["connected"], d["rtmp"]["bitrate_bps"]')"
[ "$(echo "$ST" | jget 'd["state"]')" = running ] || fail "obs not running"
[ "$(echo "$ST" | jget 'd["rtmp"]["connected"] and d["srt"]["connected"]')" = True ] || fail "obs not connected"
[ "$(echo "$ST" | jget 'd["rtmp"]["bitrate_bps"] > 100000')" = True ] || fail "obs bitrate"
echo "$ST" | jget 'd["source_format"]' | grep -q "1280x720\|720p" || fail "obs source format"
F1="$(status obs | jget 'd["frames"]')"; sleep 2; F2="$(status obs | jget 'd["frames"]')"
[ "$F2" -gt "$F1" ] || fail "obs frames do not advance"
wait "$PUB" || true
sleep 7
ST="$(status obs)"
echo "obs after the publisher left: $(echo "$ST" | jget 'd["state"], d["rtmp"]["connected"], d["rtmp"]["last_error"]')"
[ "$(echo "$ST" | jget 'd["rtmp"]["connected"]')" = False ] || fail "obs still connected"
# It listens again: a second publish is taken.
publish "rtmp://127.0.0.1:$IN_PORT/live/$IN_KEY" 8 "$WORK/obs2.ff.log" &
PUB=$!; PIDS+=($PUB)
sleep 6
[ "$(status obs | jget 'd["rtmp"]["connected"] and d["rtmp"]["connects"] >= 2')" = True ] || fail "obs second publish"
wait "$PUB" || true

# 2. Ingest caller.
ST="$(status pull)"
echo "pull: $(echo "$ST" | jget 'd["state"], d["source_format"], d["rtmp"]["server"], d["rtmp"]["connected"]')"
[ "$(echo "$ST" | jget 'd["state"]')" = running ] || fail "pull not running"
echo "$ST" | jget 'd["source_format"]' | grep -q "1920x1080\|1080p" || fail "pull source format"
[ "$(echo "$ST" | jget 'd["peer_url"]')" = "" ] || fail "pull peer_url"

# 3. Egress listener: a wrong stream name, then a player that records 6 s.
if timeout 15 ffmpeg -hide_banner -loglevel error -i "rtmp://127.0.0.1:$OUT_PORT/live/wrong-key" -t 2 -c copy -f flv "$WORK/wrong.flv" > "$WORK/wrong-out.ff.log" 2>&1; then
  fail "a wrong key played"
fi
sleep 1
ST="$(status play)"
echo "play after a wrong key: $(echo "$ST" | jget 'd["rtmp"]["connected"], d["rtmp"]["failures"], d["rtmp"]["last_error"]')"
[ "$(echo "$ST" | jget 'd["rtmp"]["failures"] >= 1')" = True ] || fail "wrong player not refused"
timeout 30 ffmpeg -hide_banner -loglevel info -i "rtmp://127.0.0.1:$OUT_PORT/live/$OUT_KEY" -t 6 -c copy -f flv "$WORK/p1.flv" > "$WORK/p1.ff.log" 2>&1 || fail "player 1"
sleep 2
timeout 30 ffmpeg -hide_banner -loglevel info -i "rtmp://127.0.0.1:$OUT_PORT/live/$OUT_KEY" -t 6 -c copy -f flv "$WORK/p2.flv" > "$WORK/p2.ff.log" 2>&1 || fail "player 2"
ST="$(status play)"
echo "play: $(echo "$ST" | jget 'd["state"], d["rtmp"]["connects"], d["rtmp"]["server"]')"
[ "$(echo "$ST" | jget 'd["rtmp"]["connects"] >= 2')" = True ] || fail "play connects"
[ "$(echo "$ST" | jget 'd["peer_url"]')" = "rtmp://gw.example.net:$OUT_PORT/live" ] || fail "play peer_url"

analyse() { # file
  python3 - "$1" <<'PY'
import json, subprocess, sys
path = sys.argv[1]
probe = json.loads(subprocess.run(["ffprobe", "-v", "error", "-show_streams", "-show_format", "-of", "json", path], capture_output=True, text=True).stdout)
got = sorted((s["codec_type"], s["codec_name"]) for s in probe["streams"])
print("  %s: %s, duration %s" % (path.split("/")[-1], got, probe["format"].get("duration")))
assert got == [("audio", "aac"), ("video", "h264")], "streams"
frames = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v", "-count_frames", "-show_entries", "stream=nb_read_frames", "-of", "csv=p=0", path], capture_output=True, text=True).stdout.strip()
print("  decoded video frames:", frames)
assert int(frames) >= 100, "too few frames"
dec = subprocess.run(["ffmpeg", "-hide_banner", "-v", "error", "-i", path, "-map", "0", "-f", "null", "-"], capture_output=True, text=True).stderr
bad = [l for l in dec.splitlines() if l.strip()]
assert len(bad) <= 2, "decode errors: %s" % bad[:5]
PY
}
analyse "$WORK/p1.flv"
analyse "$WORK/p2.flv"

# The keys: never in a status, the channel JSON or the log.
for ch in obs pull play; do
  for key in "$IN_KEY" "$OUT_KEY" "$SERVER_KEY"; do
    if status "$ch" | grep -q "$key" || http GET "http://127.0.0.1:$GW_PORT/api/v1/channels/$ch" | grep -q "$key"; then fail "a stream key leaked ($ch)"; fi
  done
done
for key in "$IN_KEY" "$OUT_KEY" "$SERVER_KEY"; do grep -q "$key" "$WORK/gw.log" && fail "a stream key is in the log"; done
echo "rtmp listen OK"
