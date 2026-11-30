#!/usr/bin/env bash
# mxl-encoder end to end, without a registry: mxl-srt-flow-writer writes 720p25 bars and a stereo
# tone into an MXL domain; the encoder (CPU, receivers connected by its test knobs
# ENCODER_TEST_VIDEO_FLOW / ENCODER_TEST_AUDIO_FLOWS instead of IS-05) encodes H.264 + AAC + MP2 +
# SMPTE 302M into encoded flows; mxl-coded-probe --decode reads them back.
# Checks: video decodes at about 25 fps with an IDR (and SPS/PPS) every GOP, the audio tracks
# decode, timestamps are monotonic, the substitute flag is set while the writer is paused and
# after it stopped, the streams recover when it starts again, a PUT of another bitrate restarts
# the video only (discontinuity flag, new tag, measured bitrate), and an invalid PUT is a 400.
# Usage: tests/integration/encoder.sh [mxl-encoder] [flow-writer] [coded-probe]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BIN="${1:-$ROOT/build/mxl-encoder}"
WRITER="${2:-$(dirname "$BIN")/mxl-srt-flow-writer}"
PROBE="${3:-$(dirname "$BIN")/mxl-coded-probe}"
PORT="${ENCODER_TEST_PORT:-18190}"
WORK="$(mktemp -d "${ENCODER_TEST_DIR:-/dev/shm}/encoder-test.XXXXXX")"
SRC_ID=5a5a5a5a-0000-4000-8000-000000000003
VIDEO=5a5a5a5a-0000-4000-8000-0000000000f1
AUDIO=5a5a5a5a-0000-4000-8000-0000000000f2
WPID=""
ENC=""
trap 'rc=$?; [ "$rc" = 0 ] || tail -n 40 "$WORK/enc.log" >&2 || true; kill $ENC $WPID 2>/dev/null || true; wait 2>/dev/null || true; rm -rf "$WORK"' EXIT

api() {
  python3 - "$PORT" "$@" <<'PY'
import sys, urllib.request, urllib.error
port, method, path = sys.argv[1], sys.argv[2], sys.argv[3]
body = sys.argv[4].encode() if len(sys.argv) > 4 else None
req = urllib.request.Request("http://127.0.0.1:%s%s" % (port, path), data=body, method=method, headers={"content-type": "application/json"})
try:
    r = urllib.request.urlopen(req, timeout=10)
    print(r.status, r.read().decode())
except urllib.error.HTTPError as e:
    print(e.code, e.read().decode())
PY
}
status() { api GET /api/v1/status | cut -d' ' -f2-; }
flow_of() { status | python3 -c 'import json,sys; s=json.load(sys.stdin); a={t["id"]: t["flow_id"] for t in s["audio"]}; print(s["video"]["flow_id"] if sys.argv[1]=="video" else a[sys.argv[1]])' "$1"; }
probe() { "$PROBE" --domain "$WORK/mxl/enc" --flow "$(flow_of "$1")" --seconds "$2" --decode > "$WORK/$3.jsonl"; }
start_writer() {
  "$WRITER" "$WORK/mxl/src" "$SRC_ID" "$VIDEO" 600 "$AUDIO" > "$WORK/writer.log" 2>&1 &
  WPID=$!
  for _ in $(seq 1 40); do
    [ -e "$WORK/mxl/src/$VIDEO.mxl-flow/data" ] && break
    sleep 0.05
  done
}

DOC='{"name":"Test Enc","video":{"codec":"h264","width":1280,"height":720,"rate":"25","scan":"progressive","bitrate":4000000,"gop_seconds":1.0,
 "preset":"ultrafast","loss":{"hold_ms":300,"then":"slate"}},
 "audio_tracks":[
  {"id":"en","codec":"aac","layout":"stereo","bitrate":192000,"language":"eng","label":"English","routes":[{"receiver":1,"channel":1},{"receiver":1,"channel":2}]},
  {"id":"fr","codec":"mp2","layout":"mono","bitrate":128000,"language":"fra","label":"Francais","routes":[{"receiver":1,"channel":1}]},
  {"id":"mics","codec":"s302m","layout":"302m-2","language":"und","label":"Mics","routes":[{"receiver":1,"channel":2},{"receiver":1,"channel":1}]}]}'

mkdir -p "$WORK/mxl"
start_writer
MXL_DOMAIN_SCAN_PATH="$WORK/mxl" MXL_OUTPUT_DOMAIN_DIR="$WORK/mxl/enc" STATE_DIR="$WORK/state" WEB_PORT="$PORT" NMOS_PORT="$((PORT + 10))" \
  ENCODER=cpu NMOS_SEED=encoder-test ENCODER_NAME="Test Enc" ENCODER_CONFIG_JSON="$DOC" \
  ENCODER_TEST_VIDEO_FLOW="$SRC_ID/$VIDEO" ENCODER_TEST_AUDIO_FLOWS="$SRC_ID/$AUDIO" \
  stdbuf -oL -eL "$BIN" > "$WORK/enc.log" 2>&1 &
ENC=$!
for _ in $(seq 1 40); do
  api GET /livez 2>/dev/null | grep -q '^200' && break
  sleep 0.25
done
sleep 3

check() {
  python3 - "$WORK" "$@" <<'PY'
import json, sys
work, mode = sys.argv[1], sys.argv[2]
def load(name):
    lines = [json.loads(l) for l in open("%s/%s.jsonl" % (work, name)) if l.strip()]
    head = lines[0]
    aus = [l for l in lines if "seq" in l]
    summary = [l for l in lines if l.get("summary")][0]
    return head, aus, summary, lines
def live_substitutes(aus):
    # AUs written before the source was open (start-up) are rightly substitute.
    first = next((i for i, a in enumerate(aus) if not a["sub"]), len(aus))
    return sum(a["sub"] for a in aus[first:])
def bitrate(aus):
    if len(aus) < 2: return 0
    span = (aus[-1]["pts"] - aus[0]["pts"]) / 1e9
    return sum(a["size"] for a in aus[:-1]) * 8 / span
if mode == "steady":
    head, aus, s, _ = load("video")
    tag = json.loads(head["tag"])
    print("video: %s aus %d, decoded %d, errors %d, %.2f AU/s, sync every %.1f, SPS/PPS missing on %d IDRs, %dx%d, %.2f Mbit/s, pts/dts monotonic %s/%s"
          % (tag["codec"], s["aus"], s["decoded"], s["decode_errors"], s["aus_per_s"], s["sync_interval"], s["sync_without_parameter_sets"],
             s["width"], s["height"], bitrate(aus) / 1e6, s["pts_monotonic"], s["dts_monotonic"]))
    assert s["aus"] >= 90 and s["decoded"] >= s["aus"] - 2 and s["decode_errors"] == 0
    assert 24.5 <= s["aus_per_s"] <= 25.5, "video is not 25 fps"
    assert s["sync_interval"] == 25, "IDR interval is not the GOP (25)"
    assert s["sync_without_parameter_sets"] == 0
    assert s["width"] == 1280 and s["height"] == 720
    assert s["pts_monotonic"] and s["dts_monotonic"]
    assert live_substitutes(aus) == 0, "substitute frames while the source runs"
    assert tag["bitrate"] == 4000000 and tag["dit"] == "x-lm:h264-au/v1" and tag["bframes"] == 0
    assert 3.0e6 <= bitrate(aus) <= 5.0e6, "video bitrate off"
    for name, codec, rate in (("en", "aac", 46.875), ("fr", "mp2", 41.667), ("mics", "s302m", 25.0)):
        head, aus, s, _ = load(name)
        tag = json.loads(head["tag"])
        print("audio %s: %s aus %d, decoded %d, errors %d, %.3f AU/s, samples %d, pts/dts monotonic %s/%s, tag %s"
              % (name, tag["codec"], s["aus"], s["decoded"], s["decode_errors"], s["aus_per_s"], s["decoded_samples"], s["pts_monotonic"], s["dts_monotonic"], head["tag"]))
        assert tag["codec"] == codec and s["aus"] > 50
        assert s["decoded"] >= s["aus"] - 2 and s["decode_errors"] == 0, "audio does not decode"
        assert abs(s["aus_per_s"] - rate) < 0.6, "audio AU rate off"
        assert s["pts_monotonic"] and s["dts_monotonic"] and s["sync"] == s["aus"]
        assert live_substitutes(aus) == 0, "substitute AUs while the source runs"
elif mode == "lost":
    for name in ("video", "en"):
        head, aus, s, _ = load(name)
        tail = aus[-20:]
        print("%s while the source is %s: last 20 AUs substitute %d, %.2f AU/s" % (name, sys.argv[3], sum(a["sub"] for a in tail), s["aus_per_s"]))
        assert all(a["sub"] for a in tail), "no substitute flag"
        if name == "video":
            assert 24.5 <= s["aus_per_s"] <= 25.5, "video does not continue at 25 fps"
            assert s["decode_errors"] == 0
elif mode == "back":
    for name in ("video", "en"):
        head, aus, s, _ = load(name)
        tail = aus[-20:]
        print("%s after the source came back: last 20 AUs substitute %d, decoded %d, errors %d" % (name, sum(a["sub"] for a in tail), s["decoded"], s["decode_errors"]))
        assert not any(a["sub"] for a in tail), "still substitute"
        assert s["decode_errors"] == 0
elif mode == "put":
    head, aus, s, lines = load("video")
    reopen = [l for l in lines if l.get("reopen")]
    disc = [a for a in aus if a["disc"]]
    assert reopen, "the reader did not see the new flow"
    tag = json.loads(reopen[-1]["tag"])
    i = aus.index(disc[-1]) if disc else 0
    new = aus[i:]
    print("video PUT: reopens %d, discontinuity AUs %d (first new AU sync %d), tag bitrate %d, measured %.2f Mbit/s over %d AUs, decode errors %d"
          % (len(reopen), len(disc), new[0]["sync"], tag["bitrate"], bitrate(new) / 1e6, len(new), s["decode_errors"]))
    assert disc and new[0]["sync"] == 1 and new[0]["seq"] == 0
    assert tag["bitrate"] == 2000000
    assert 1.5e6 <= bitrate(new) <= 2.5e6, "new bitrate not applied"
    assert s["decode_errors"] == 0
    head, aus, s, lines = load("en")
    print("audio en across the PUT: aus %d, discontinuity %d, reopens %d, gaps %d" % (s["aus"], s["discontinuity"], s["reopens"], s["gaps"]))
    assert s["discontinuity"] == 0 and s["reopens"] == 0 and s["gaps"] == 0, "audio was restarted"
PY
}

# 1. Steady state.
probe video 4 video & P1=$!
probe en 4 en & P2=$!
probe fr 4 fr & P3=$!
probe mics 4 mics & P4=$!
wait $P1 $P2 $P3 $P4
check steady

# 2. The writer pauses (heads stand still): hold 300 ms, then the slate and silence, flagged.
kill -USR1 "$WPID"
sleep 2
probe video 2 video & P1=$!
probe en 2 en & P2=$!
wait $P1 $P2
check lost paused

# 3. Back.
kill -USR1 "$WPID"
sleep 3
probe video 2 video & P1=$!
probe en 2 en & P2=$!
wait $P1 $P2
check back

# 4. The writer stops (its flows are deleted) and starts again (new flows, same ids).
kill -TERM "$WPID"; wait "$WPID" 2>/dev/null || true
sleep 2
probe video 2 video & P1=$!
probe en 2 en & P2=$!
wait $P1 $P2
check lost stopped
start_writer
sleep 4
probe video 2 video & P1=$!
probe en 2 en & P2=$!
wait $P1 $P2
check back

# 5. A PUT of another video bitrate restarts the video only.
probe video 6 video & P1=$!
probe en 6 en & P2=$!
sleep 2
NEW="${DOC/\"bitrate\":4000000/\"bitrate\":2000000}"
api PUT /api/v1/config "$NEW" | head -c 200; echo
wait $P1 $P2
check put
api GET /api/v1/config | grep -q '"bitrate":2000000' || { echo "GET config does not show the new bitrate"; exit 1; }

# 6. An invalid document is a 400 with an error and changes nothing.
BAD="$(api PUT /api/v1/config '{"video":{"codec":"vp9"}}')"
echo "invalid PUT: $BAD"
case "$BAD" in 400*'"error"'*) ;; *) echo "invalid PUT was not a 400"; exit 1 ;; esac
api GET /api/v1/config | grep -q '"codec":"h264"' || { echo "the invalid PUT changed the document"; exit 1; }

# 7. Metrics.
api GET /metrics | grep -E '^mxl_encoder_(video_fps|video_substitute_frames_total|audio_aus_total\{track="en"\})'
grep -c '"event":"coded_flow_writer"' "$WORK/enc.log" | xargs echo "flow writers created (3 audio + 2 video expected):"
[ "$(grep -c '"event":"coded_flow_writer"' "$WORK/enc.log")" = 5 ] || { echo "unexpected stream restarts"; exit 1; }

kill -TERM "$ENC"
wait "$ENC" || true
ENC=""

# 8. 1080i25 with "encoder": "auto" (and ENCODER=auto): without a GPU NVENC fails to open and the
# CPU encodes instead; that fallback must keep interlacing (MBAFF/PAFF, top field first) and the
# BT.709 colour description, as "cpu" does.
IDOC='{"name":"Test Int","video":{"codec":"h264","width":1920,"height":1080,"rate":"25","scan":"interlaced","bitrate":8000000,"preset":"ultrafast","encoder":"auto"},"audio_tracks":[]}'
MXL_DOMAIN_SCAN_PATH="$WORK/mxl" MXL_OUTPUT_DOMAIN_DIR="$WORK/mxl/enc-i" STATE_DIR="$WORK/state-i" WEB_PORT="$((PORT + 1))" NMOS_PORT="$((PORT + 12))" \
  ENCODER=auto NMOS_SEED=encoder-test-i ENCODER_NAME="Test Int" ENCODER_CONFIG_JSON="$IDOC" ENCODER_TEST_VIDEO_FLOW="$SRC_ID/$VIDEO" \
  stdbuf -oL -eL "$BIN" > "$WORK/enc-i.log" 2>&1 &
ENC=$!
sleep 5
ISTATUS="$(curl -s "http://127.0.0.1:$((PORT + 1))/api/v1/status")"
IFLOW="$(echo "$ISTATUS" | python3 -c 'import json,sys; print(json.load(sys.stdin)["video"]["flow_id"])')" || { echo "1080i encoder: $ISTATUS"; tail -5 "$WORK/enc-i.log"; exit 1; }
"$PROBE" --domain "$WORK/mxl/enc-i" --flow "$IFLOW" --seconds 3 --quiet --dump "$WORK/i.h264" > /dev/null
grep '"codec_opened"' "$WORK/enc-i.log" | grep '"video"' | cut -c1-160
python3 - "$WORK/i.h264" "$WORK/enc-i.log" <<'PY'
import json, subprocess, sys
s = json.loads(subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_streams", "-of", "json", sys.argv[1]], capture_output=True, text=True).stdout)["streams"][0]
frames = json.loads(subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_frames", "-read_intervals", "%+#10", "-show_entries", "frame=interlaced_frame,top_field_first", "-of", "json", sys.argv[1]], capture_output=True, text=True).stdout)["frames"]
opened = [json.loads(l) for l in open(sys.argv[2]) if '"codec_opened"' in l and '"video"' in l][-1]
print("1080i auto (%s, hw %s, fallback %s): %dx%d field_order %s, colour %s/%s/%s, interlaced frames %d of %d"
      % (opened["codec"], opened["hw"], opened["fallback"] or "-", s["width"], s["height"], s.get("field_order"), s.get("color_primaries"), s.get("color_transfer"),
         s.get("color_space"), sum(f.get("interlaced_frame", 0) for f in frames), len(frames)))
assert s["width"] == 1920 and s["height"] == 1080
assert s.get("field_order") == "tt", "not interlaced top field first"
assert all(f.get("interlaced_frame") == 1 and f.get("top_field_first") == 1 for f in frames), "progressive frames"
assert s.get("color_primaries") == "bt709" and s.get("color_transfer") == "bt709" and s.get("color_space") == "bt709", "no BT.709 colour description"
PY
kill -TERM "$ENC"
wait "$ENC" || true
ENC=""
echo "encoder ok"
