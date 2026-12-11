#!/usr/bin/env bash
# RTMP egress end to end, without a registry: mxl-srt-flow-writer ("marks") -> mxl-encoder (H.264 +
# AAC "de" + AAC "en" + MP2 "it") -> a gateway egress channel with `rtmp` and egress.source "coded"
# (receivers bound with POST /api/v1/channels/:id/coded-route) -> an FFmpeg RTMP listener that
# records the FLV. Checks with ffprobe/ffmpeg: FLV with H.264 and one AAC track (the first AAC
# stream: de), 25 fps, a clean decode; the stream key is not in the status or the log. Then the
# listener goes away (the channel reports the lost connection and retries) and comes back (the
# channel publishes again, from an IDR).
# Needs ffmpeg and ffprobe on PATH (any version that can listen for RTMP).
# Usage: tests/integration/rtmp_egress.sh [gateway] [mxl-encoder] [flow-writer]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
GWBIN="${1:-$ROOT/build/mxl-srt-gateway}"
ENCBIN="${2:-$(dirname "$GWBIN")/mxl-encoder}"
WRITER="${3:-$(dirname "$GWBIN")/mxl-srt-flow-writer}"
WORK="$(mktemp -d "${CODED_TEST_DIR:-/dev/shm}/rtmp-egress.XXXXXX")"
SRC_ID=5a5a5a5a-0000-4000-8000-000000000004
VIDEO=5a5a5a5a-0000-4000-8000-0000000000e1
AUDIO=5a5a5a5a-0000-4000-8000-0000000000e2
GW_PORT=18310; A_PORT=18320; RTMP_PORT=19350
KEY="s3cret-key-4711"
PIDS=()
trap 'rc=$?; [ "$rc" = 0 ] || { tail -n 40 "$WORK/gw.log"; tail -n 10 "$WORK/A.log" "$WORK"/rtmp*.log; } >&2 || true; kill ${PIDS[@]:-} 2>/dev/null || true; wait 2>/dev/null || true; rm -rf "$WORK"' EXIT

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

# An RTMP server: FFmpeg listening once, writing what it is sent.
listen() { # out-file log-file
  ffmpeg -hide_banner -loglevel info -y -listen 1 -timeout 60 -i "rtmp://127.0.0.1:$RTMP_PORT/live/$KEY" -c copy -f flv "$1" > "$2" 2>&1 &
  RTMP_PID=$!
  PIDS+=($RTMP_PID)
}

mkdir -p "$WORK/mxl"
"$WRITER" "$WORK/mxl/src" "$SRC_ID" "$VIDEO" 600 "$AUDIO" marks > "$WORK/writer.log" 2>&1 &
PIDS+=($!)
for _ in $(seq 1 40); do [ -e "$WORK/mxl/src/$VIDEO.mxl-flow/data" ] && break; sleep 0.05; done

DOC_A='{"name":"Enc A","video":{"codec":"h264","width":1280,"height":720,"rate":"25","bitrate":3000000,"gop_seconds":1.0,"preset":"ultrafast"},
 "audio_tracks":[
  {"id":"it","codec":"mp2","layout":"stereo","bitrate":192000,"language":"ita","label":"Italiano","routes":[{"receiver":1,"channel":1},{"receiver":1,"channel":2}]},
  {"id":"de","codec":"aac","layout":"stereo","bitrate":160000,"language":"deu","label":"Deutsch","routes":[{"receiver":1,"channel":1},{"receiver":1,"channel":2}]},
  {"id":"en","codec":"aac","layout":"stereo","bitrate":128000,"language":"eng","label":"English","routes":[{"receiver":1,"channel":1},{"receiver":1,"channel":2}]}]}'
MXL_DOMAIN_SCAN_PATH="$WORK/mxl" MXL_OUTPUT_DOMAIN_DIR="$WORK/mxl/enc-A" STATE_DIR="$WORK/state-A" WEB_PORT="$A_PORT" NMOS_PORT="$((A_PORT + 5))" \
  ENCODER=cpu NMOS_SEED="rtmp-test-A" ENCODER_NAME="Enc A" ENCODER_CONFIG_JSON="$DOC_A" \
  ENCODER_TEST_VIDEO_FLOW="$SRC_ID/$VIDEO" ENCODER_TEST_AUDIO_FLOWS="$SRC_ID/$AUDIO" \
  stdbuf -oL -eL "$ENCBIN" >> "$WORK/A.log" 2>&1 &
PIDS+=($!)
for _ in $(seq 1 40); do http GET "http://127.0.0.1:$A_PORT/livez" >/dev/null 2>&1 && break; sleep 0.25; done
SA="$(http GET "http://127.0.0.1:$A_PORT/api/v1/status")"
DOM_A="$(echo "$SA" | jget 'd["domain_id"]')"
A_VIDEO="$(echo "$SA" | jget 'd["video"]["flow_id"]')"
flow() { echo "$SA" | jget "[t['flow_id'] for t in d['audio'] if t['id']=='$1'][0]"; }
A_IT="$(flow it)"; A_DE="$(flow de)"; A_EN="$(flow en)"

listen "$WORK/out1.flv" "$WORK/rtmp1.log"
sleep 0.5

cat > "$WORK/gw.json" <<EOF
{
  "WEB_PORT": $GW_PORT, "NMOS_PORT": $((GW_PORT + 5)), "LOG_LEVEL": "info", "SRT_PORT_RANGE": "19900-19999",
  "MXL_DOMAIN_SCAN_PATH": "$WORK/mxl", "MXL_OUTPUT_DOMAIN_DIR": "$WORK/mxl/gw", "STATE_DIR": "$WORK/gwstate",
  "channels": [
    {"id": "yt", "label": "YouTube", "direction": "egress",
     "rtmp": {"url": "rtmp://127.0.0.1:$RTMP_PORT/live", "stream_key": "$KEY"},
     "egress": {"source": "coded", "streams": [{"receiver": "video"}, {"receiver": "audio-1"}, {"receiver": "audio-2"}, {"receiver": "audio-3"}]}}
  ]
}
EOF
SRTGW_CONFIG_FILE="$WORK/gw.json" stdbuf -oL -eL "$GWBIN" > "$WORK/gw.log" 2>&1 &
PIDS+=($!)
for _ in $(seq 1 40); do http GET "http://127.0.0.1:$GW_PORT/api/v1/channels" >/dev/null 2>&1 && break; sleep 0.25; done
route() { http POST "http://127.0.0.1:$GW_PORT/api/v1/channels/yt/coded-route" "{\"receiver\":\"$1\",\"domain_id\":\"$DOM_A\",\"flow_id\":\"$2\"}" > /dev/null; }
route video "$A_VIDEO"; route audio-1 "$A_IT"; route audio-2 "$A_DE"; route audio-3 "$A_EN"
status() { http GET "http://127.0.0.1:$GW_PORT/api/v1/channels/yt/status"; }

sleep 12
ST="$(status)"
echo "status: $(echo "$ST" | jget 'd["state"], d["protocol"], d["rtmp"]')"
echo "coded: $(echo "$ST" | jget '" ".join(c["receiver"] + "=" + c["state"] + ("*" if c["in_mux"] else "") for c in d["coded"])')"
[ "$(echo "$ST" | jget 'd["rtmp"]["connected"]')" = True ] || { echo "FAIL: not connected"; exit 1; }
[ "$(echo "$ST" | jget 'd["protocol"]')" = rtmp ] || { echo "FAIL: protocol"; exit 1; }
# FLV: the video and the first AAC stream (audio-2 = de), not the MP2 nor the second AAC.
[ "$(echo "$ST" | jget '[c["receiver"] for c in d["coded"] if c["in_mux"]]')" = "['video', 'audio-2']" ] || { echo "FAIL: in_mux"; exit 1; }
[ "$(echo "$ST" | jget 'd["rtmp"]["bitrate_bps"] > 1000000')" = True ] || { echo "FAIL: bitrate"; exit 1; }
# The key: never in the status, the channel JSON or the log.
if echo "$ST" | grep -q "$KEY" || http GET "http://127.0.0.1:$GW_PORT/api/v1/channels/yt" | grep -q "$KEY" || grep -q "$KEY" "$WORK/gw.log"; then
  echo "FAIL: the stream key leaked"; exit 1
fi
http GET "http://127.0.0.1:$GW_PORT/api/v1/channels/yt" | grep -q '"stream_key_set":true' || { echo "FAIL: stream_key_set"; exit 1; }

# The first server goes away: the channel loses it and retries.
kill -INT "$RTMP_PID"; wait "$RTMP_PID" 2>/dev/null || true
cp "$WORK/out1.flv" "$WORK/a.flv"
sleep 4
ST="$(status)"
echo "after the server went: $(echo "$ST" | jget 'd["state"], d["rtmp"]["connected"], d["rtmp"]["failures"], d["rtmp"]["last_error"]')"
[ "$(echo "$ST" | jget 'd["rtmp"]["connected"]')" = False ] || { echo "FAIL: still connected"; exit 1; }
[ "$(echo "$ST" | jget 'd["rtmp"]["failures"] >= 1')" = True ] || { echo "FAIL: no failure counted"; exit 1; }

# It comes back: published again (within the 10 s backoff and a GOP).
listen "$WORK/out2.flv" "$WORK/rtmp2.log"
for _ in $(seq 1 60); do [ "$(status | jget 'd["rtmp"]["connected"]')" = True ] && break; sleep 0.5; done
sleep 6
ST="$(status)"
echo "back: $(echo "$ST" | jget 'd["state"], d["rtmp"]["connects"], d["rtmp"]["failures"]')"
[ "$(echo "$ST" | jget 'd["rtmp"]["connects"] >= 2')" = True ] || { echo "FAIL: no reconnect"; exit 1; }
kill -INT "$RTMP_PID"; wait "$RTMP_PID" 2>/dev/null || true

analyse() { # file
  python3 - "$1" <<'PY'
import json, subprocess, sys
path = sys.argv[1]
probe = json.loads(subprocess.run(["ffprobe", "-v", "error", "-show_streams", "-show_format", "-of", "json", path], capture_output=True, text=True).stdout)
got = [(s["codec_type"], s["codec_name"]) for s in probe["streams"]]
print("  %s: format %s, streams %s, duration %s" % (path.split("/")[-1], probe["format"]["format_name"], got, probe["format"].get("duration")))
assert probe["format"]["format_name"] == "flv", "not FLV"
assert sorted(got) == [("audio", "aac"), ("video", "h264")], "streams"
v = [s for s in probe["streams"] if s["codec_type"] == "video"][0]
a = [s for s in probe["streams"] if s["codec_type"] == "audio"][0]
assert (v["width"], v["height"]) == (1280, 720), "raster"
assert v["avg_frame_rate"] in ("25/1", "25"), "rate %s" % v["avg_frame_rate"]
assert int(a["sample_rate"]) == 48000 and int(a["channels"]) == 2, "audio"
frames = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v", "-count_frames", "-show_entries", "stream=nb_read_frames", "-of", "csv=p=0", path], capture_output=True, text=True).stdout.strip()
print("  decoded video frames:", frames)
assert int(frames) >= 100, "too few frames"
dec = subprocess.run(["ffmpeg", "-hide_banner", "-v", "error", "-i", path, "-map", "0", "-f", "null", "-"], capture_output=True, text=True).stderr
bad = [l for l in dec.splitlines() if l.strip()]
# The recording is cut while the sender goes on: the last tag may be incomplete.
assert len(bad) <= 2, "decode errors: %s" % bad[:5]
PY
}
analyse "$WORK/a.flv"
analyse "$WORK/out2.flv"
echo "rtmp egress OK"
