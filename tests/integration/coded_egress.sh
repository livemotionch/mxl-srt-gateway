#!/usr/bin/env bash
# Coded egress end to end, without a registry: mxl-srt-flow-writer ("marks": black with 3 white
# frames and a 100 ms tone every 5 s) -> mxl-encoder A (H.264 + AAC "de" + AAC "en") and
# mxl-encoder B (audio only, AAC "fr") -> two gateway egress channels with egress.source "coded",
# their coded receivers bound with POST /api/v1/channels/:id/coded-route (instead of IS-05):
#   cdn1: A's full encoding (video, de, en);
#   cdn2: remap + add (video, en, fr from B with label/language overrides and PID 300).
# Each calls an srt-live-transmit listener that records the TS. Checks with ffprobe/ffmpeg:
# streams, order, codecs, PIDs, languages, a clean decode without continuity errors, 25 fps,
# A/V of the marks within a frame, the muxrate; then encoder B is killed (the SRT session stays
# up, the other streams go on, fr comes back when B starts again) and A's bitrate is changed by
# PUT (the video resumes at the next IDR).
# Usage: tests/integration/coded_egress.sh [gateway] [mxl-encoder] [flow-writer]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
GWBIN="${1:-$ROOT/build/mxl-srt-gateway}"
ENCBIN="${2:-$(dirname "$GWBIN")/mxl-encoder}"
WRITER="${3:-$(dirname "$GWBIN")/mxl-srt-flow-writer}"
WORK="$(mktemp -d "${CODED_TEST_DIR:-/dev/shm}/coded-egress.XXXXXX")"
SRC_ID=5a5a5a5a-0000-4000-8000-000000000003
VIDEO=5a5a5a5a-0000-4000-8000-0000000000d1
AUDIO=5a5a5a5a-0000-4000-8000-0000000000d2
GW_PORT=18210; A_PORT=18220; B_PORT=18230; SRT1=19811; SRT2=19812; SRT3=19813
PIDS=()
trap 'rc=$?; [ "$rc" = 0 ] || { tail -n 30 "$WORK/gw.log"; tail -n 10 "$WORK/A.log" "$WORK/B.log"; } >&2 || true; kill ${PIDS[@]:-} 2>/dev/null || true; wait 2>/dev/null || true; rm -rf "$WORK"' EXIT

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

start_encoder() { # name port doc
  MXL_DOMAIN_SCAN_PATH="$WORK/mxl" MXL_OUTPUT_DOMAIN_DIR="$WORK/mxl/enc-$1" STATE_DIR="$WORK/state-$1" WEB_PORT="$2" NMOS_PORT="$(($2 + 5))" \
    ENCODER=cpu NMOS_SEED="coded-test-$1" ENCODER_NAME="Enc $1" ENCODER_CONFIG_JSON="$3" \
    ENCODER_TEST_VIDEO_FLOW="$SRC_ID/$VIDEO" ENCODER_TEST_AUDIO_FLOWS="$SRC_ID/$AUDIO" \
    stdbuf -oL -eL "$ENCBIN" >> "$WORK/$1.log" 2>&1 &
  PIDS+=($!)
  eval "ENC_$1=$!"
  for _ in $(seq 1 40); do http GET "http://127.0.0.1:$2/livez" >/dev/null 2>&1 && break; sleep 0.25; done
}

mkdir -p "$WORK/mxl"
"$WRITER" "$WORK/mxl/src" "$SRC_ID" "$VIDEO" 600 "$AUDIO" marks > "$WORK/writer.log" 2>&1 &
PIDS+=($!)
for _ in $(seq 1 40); do [ -e "$WORK/mxl/src/$VIDEO.mxl-flow/data" ] && break; sleep 0.05; done

DOC_A='{"name":"Enc A","video":{"codec":"h264","width":1280,"height":720,"rate":"25","bitrate":4000000,"gop_seconds":1.0,"preset":"ultrafast"},
 "audio_tracks":[
  {"id":"de","codec":"aac","layout":"stereo","bitrate":192000,"language":"deu","label":"Deutsch","routes":[{"receiver":1,"channel":1},{"receiver":1,"channel":2}]},
  {"id":"en","codec":"aac","layout":"stereo","bitrate":128000,"language":"eng","label":"English","routes":[{"receiver":1,"channel":1},{"receiver":1,"channel":2}]}]}'
DOC_B='{"name":"Enc B","video":null,"audio_tracks":[
  {"id":"fr","codec":"aac","layout":"stereo","bitrate":96000,"language":"fra","label":"Francais","routes":[{"receiver":1,"channel":1},{"receiver":1,"channel":2}]},
  {"id":"it","codec":"mp2","layout":"stereo","bitrate":192000,"language":"ita","label":"Italiano","routes":[{"receiver":1,"channel":1},{"receiver":1,"channel":2}]},
  {"id":"pcm","codec":"s302m","layout":"302m-2","language":"und","label":"PCM","routes":[{"receiver":1,"channel":1},{"receiver":1,"channel":2}]}]}'
start_encoder A "$A_PORT" "$DOC_A"
start_encoder B "$B_PORT" "$DOC_B"
SA="$(http GET "http://127.0.0.1:$A_PORT/api/v1/status")"
SB="$(http GET "http://127.0.0.1:$B_PORT/api/v1/status")"
DOM_A="$(echo "$SA" | jget 'd["domain_id"]')"; DOM_B="$(echo "$SB" | jget 'd["domain_id"]')"
A_VIDEO="$(echo "$SA" | jget 'd["video"]["flow_id"]')"
A_DE="$(echo "$SA" | jget '[t["flow_id"] for t in d["audio"] if t["id"]=="de"][0]')"
A_EN="$(echo "$SA" | jget '[t["flow_id"] for t in d["audio"] if t["id"]=="en"][0]')"
B_FR="$(echo "$SB" | jget '[t["flow_id"] for t in d["audio"] if t["id"]=="fr"][0]')"
B_IT="$(echo "$SB" | jget '[t["flow_id"] for t in d["audio"] if t["id"]=="it"][0]')"
B_PCM="$(echo "$SB" | jget '[t["flow_id"] for t in d["audio"] if t["id"]=="pcm"][0]')"

# Recorders: srt-live-transmit listeners writing what they receive.
srt-live-transmit -q "srt://127.0.0.1:$SRT1?mode=listener&latency=120" file://con > "$WORK/cdn1.ts" 2> "$WORK/slt1.log" &
PIDS+=($!)
srt-live-transmit -q "srt://127.0.0.1:$SRT2?mode=listener&latency=120" file://con > "$WORK/cdn2.ts" 2> "$WORK/slt2.log" &
PIDS+=($!)
srt-live-transmit -q "srt://127.0.0.1:$SRT3?mode=listener&latency=120" file://con > "$WORK/cdn3.ts" 2> "$WORK/slt3.log" &
PIDS+=($!)

cat > "$WORK/gw.json" <<EOF
{
  "WEB_PORT": $GW_PORT, "NMOS_PORT": $((GW_PORT + 5)), "LOG_LEVEL": "info", "SRT_PORT_RANGE": "19800-19899",
  "MXL_DOMAIN_SCAN_PATH": "$WORK/mxl", "MXL_OUTPUT_DOMAIN_DIR": "$WORK/mxl/gw", "STATE_DIR": "$WORK/gwstate",
  "channels": [
    {"id": "cdn1", "label": "CDN 1", "direction": "egress",
     "srt": {"mode": "caller", "remote_host": "127.0.0.1", "remote_port": $SRT1, "latency_ms": 120},
     "egress": {"source": "coded", "service_name": "CDN 1", "provider": "Livemotion",
                "streams": [{"receiver": "video"}, {"receiver": "audio-1"}, {"receiver": "audio-2"}]}},
    {"id": "cdn2", "label": "CDN 2", "direction": "egress",
     "srt": {"mode": "caller", "remote_host": "127.0.0.1", "remote_port": $SRT2, "latency_ms": 120},
     "egress": {"source": "coded", "service_name": "CDN 2", "provider": "Livemotion",
                "streams": [{"receiver": "video"}, {"receiver": "audio-1"},
                            {"receiver": "audio-2", "pid": 300, "language": "fre", "label": "Commentaire"},
                            {"receiver": "audio-3"}, {"receiver": "audio-4"}]}},
    {"id": "cdn3", "label": "CDN 3", "direction": "egress",
     "srt": {"mode": "caller", "remote_host": "127.0.0.1", "remote_port": $SRT3, "latency_ms": 120},
     "egress": {"source": "coded", "service_name": "CDN 3", "provider": "Livemotion", "streams": [{"receiver": "audio-1"}]}}
  ]
}
EOF
SRTGW_CONFIG_FILE="$WORK/gw.json" stdbuf -oL -eL "$GWBIN" > "$WORK/gw.log" 2>&1 &
PIDS+=($!)
for _ in $(seq 1 40); do http GET "http://127.0.0.1:$GW_PORT/api/v1/channels" >/dev/null 2>&1 && break; sleep 0.25; done
route() { http POST "http://127.0.0.1:$GW_PORT/api/v1/channels/$1/coded-route" "{\"receiver\":\"$2\",\"domain_id\":\"$3\",\"flow_id\":\"$4\"}" > /dev/null; }
route cdn1 video "$DOM_A" "$A_VIDEO"; route cdn1 audio-1 "$DOM_A" "$A_DE"; route cdn1 audio-2 "$DOM_A" "$A_EN"
route cdn2 video "$DOM_A" "$A_VIDEO"; route cdn2 audio-1 "$DOM_A" "$A_EN"; route cdn2 audio-2 "$DOM_B" "$B_FR"
route cdn2 audio-3 "$DOM_B" "$B_IT"; route cdn2 audio-4 "$DOM_B" "$B_PCM"
route cdn3 audio-1 "$DOM_B" "$B_FR"
gwstatus() { http GET "http://127.0.0.1:$GW_PORT/api/v1/channels/$1/status"; }
coded_state() { gwstatus "$1" | jget '" ".join(c["receiver"] + "=" + c["state"] for c in d["coded"]) + " srt=" + str(d["srt"]["connected"])'; }

sleep 14
echo "cdn1: $(coded_state cdn1)"; echo "cdn2: $(coded_state cdn2)"
cp "$WORK/cdn1.ts" "$WORK/cdn1-a.ts"; cp "$WORK/cdn2.ts" "$WORK/cdn2-a.ts"

analyse() { # file expected-json
  python3 - "$1" "$2" <<'PY'
import json, subprocess, sys
path, want = sys.argv[1], json.loads(sys.argv[2])
probe = json.loads(subprocess.run(["ffprobe", "-v", "error", "-show_streams", "-show_format", "-show_programs", "-of", "json", path], capture_output=True, text=True).stdout)
streams = probe["streams"]
got = [(s["codec_name"], int(s["id"], 16), s.get("tags", {}).get("language", "")) for s in streams]
print("  streams:", got)
assert [g[0] for g in got] == [w[0] for w in want["streams"]], "codecs/order"
assert [g[1] for g in got] == [w[1] for w in want["streams"]], "PIDs"
assert [g[2] for g in got] == [w[2] for w in want["streams"]], "languages"
fmt = probe["format"]
dur = float(fmt["duration"]); rate = int(fmt["size"]) * 8 / dur
ptags = probe["programs"][0].get("tags", {}) if probe.get("programs") else {}
print("  service: %s / %s, duration %.1f s, TS rate %.2f Mbit/s (muxrate %.2f expected)" % (ptags.get("service_name"), ptags.get("service_provider"), dur, rate / 1e6, want["muxrate"] / 1e6))
assert ptags.get("service_name") == want["service"] and ptags.get("service_provider") == "Livemotion"
assert abs(rate - want["muxrate"]) / want["muxrate"] < 0.15, "TS rate is not the muxrate"
dec = subprocess.run(["ffmpeg", "-hide_banner", "-v", "warning", "-i", path, "-map", "0", "-f", "null", "-"], capture_output=True, text=True).stderr
bad = [l for l in dec.splitlines() if l.strip() and "Last message repeated" not in l]
# The recording is cut while the sender goes on: each stream's last PES may be incomplete. Its
# "Packet corrupt" (and the lines that come with it) are the cut, anything else is an error.
import re
pk = json.loads(subprocess.run(["ffprobe", "-v", "error", "-show_entries", "packet=stream_index,dts", "-of", "json", path], capture_output=True, text=True).stdout)["packets"]
last = {}
for p in pk:
    if p.get("dts") is not None:
        last[p["stream_index"]] = max(last.get(p["stream_index"], 0), int(p["dts"]))
cut = set()
for l in bad:
    m = re.search(r"Packet corrupt \(stream = (\d+), dts = (\d+)\)", l)
    if m and last.get(int(m.group(1))) == int(m.group(2)):
        cut.add(int(m.group(1)))
companions = ("PES packet size mismatch", "frame has invalid header", "Error submitting packet", "Invalid data found")
bad = [l for l in bad if not (cut and (any(c in l for c in companions) or re.search(r"Packet corrupt \(stream = (\d+)", l) and int(re.search(r"stream = (\d+)", l).group(1)) in cut
                                   or re.search(r"corrupt input packet in stream (\d+)", l) and int(re.search(r"stream (\d+)", l).group(1)) in cut))]
if cut: print("  the cut of the recording: last PES of streams %s incomplete (ignored)" % sorted(cut))
print("  decode warnings/errors: %d" % len(bad)); [print("   ", l) for l in bad[:10]]
assert not [l for l in bad if "ontinuity" in l], "continuity errors"
assert not bad, "decode not clean"
frames = json.loads(subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-count_frames", "-show_entries", "stream=nb_read_frames", "-of", "json", path], capture_output=True, text=True).stdout)["streams"][0]["nb_read_frames"]
vstart = float(streams[0]["start_time"])
fps = int(frames) / (dur - (vstart - float(fmt["start_time"])))
print("  video frames %s, %.2f fps" % (frames, fps))
assert 24.0 <= fps <= 26.0
# A/V of the marks: first white frame vs the tone onset of the first audio stream.
pts = [float(f["pts_time"]) for f in json.loads(subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries", "frame=pts_time", "-of", "json", path], capture_output=True, text=True).stdout)["frames"]]
raw = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-map", "0:v:0", "-vf", "scale=8:8,format=gray", "-fps_mode", "passthrough", "-f", "rawvideo", "-"], capture_output=True).stdout
lum = [sum(raw[i:i + 64]) / 64 for i in range(0, len(raw), 64)]
whites = [pts[i] for i in range(1, min(len(lum), len(pts))) if lum[i] > 128 and lum[i - 1] <= 128]
for a in range(1, len(streams)):
    astart = float(streams[a]["start_time"])
    pcm = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-map", "0:%d" % a, "-ac", "1", "-ar", "48000", "-f", "s16le", "-"], capture_output=True).stdout
    samples = [int.from_bytes(pcm[i:i + 2], "little", signed=True) for i in range(0, len(pcm), 2)]
    tones, run = [], 0
    for i, s in enumerate(samples):
        if abs(s) > 3000:
            if run == 0 and (not tones or i / 48000 - (tones[-1] - astart) > 1.0):
                tones.append(astart + i / 48000)
            run = 1
        else:
            run = 0
    pairs = [(w, min(tones, key=lambda t: abs(t - w))) for w in whites if tones]
    offsets = [round((t - w) * 1000, 1) for w, t in pairs if abs(t - w) < 1.0]
    print("  %s: marks %d, A/V (audio - video, ms) %s" % (streams[a]["codec_name"] + "/" + streams[a].get("tags", {}).get("language", ""), len(offsets), offsets))
    if want.get("tone", [True] * len(streams))[a]:
        assert len(offsets) >= 2, "marks missing"
        assert all(abs(o) <= 40 for o in offsets), "A/V off by more than a frame"
PY
}
# The muxrate each channel reports (the packet model of codedMuxrate) is what the TS must carry.
MR1="$(gwstatus cdn1 | jget 'd["muxrate"]')"; MR2="$(gwstatus cdn2 | jget 'd["muxrate"]')"; MR3="$(gwstatus cdn3 | jget 'd["muxrate"]')"
echo "muxrates: cdn1 $MR1, cdn2 $MR2, cdn3 $MR3"
python3 -c "import sys; a,b,c=map(int,sys.argv[1:]); assert a > 4320000 and b > 7104000 and c > 96000, 'muxrate below the stream bitrates'" "$MR1" "$MR2" "$MR3"
echo "cdn1 (full encoding of A):"
analyse "$WORK/cdn1-a.ts" '{"service":"CDN 1","muxrate":'"$MR1"',"streams":[["h264",256,""],["aac",257,"deu"],["aac",258,"eng"]]}'
echo "cdn2 (A video + A en + B fr as fre on PID 300 + B MP2 it + B 302M):"
analyse "$WORK/cdn2-a.ts" '{"service":"CDN 2","muxrate":'"$MR2"',"streams":[["h264",256,""],["aac",257,"eng"],["aac",300,"fre"],["mp2",259,"ita"],["s302m",260,"und"]]}'
python3 - "$WORK/cdn2-a.ts" <<'PY'
import sys
# The PMT: 302M is stream type 0x06 with a registration descriptor "BSSD"; MP2 is 0x03.
data = open(sys.argv[1], "rb").read()
assert b"BSSD" in data, "no BSSD registration descriptor"
print("  PMT has the BSSD registration descriptor")
PY

# Encoder B goes away: cdn2's fr is lost, the session and the other streams go on. cdn3 (B only)
# loses every input: its TS must go on at the muxrate (PSI, PCR, null packets), and must not
# burst when B is back. Its recorded size is sampled every 250 ms throughout.
( while :; do echo "$(date +%s.%N) $(stat -c %s "$WORK/cdn3.ts")"; sleep 0.25; done ) > "$WORK/cdn3.rate" &
SAMPLER=$!; PIDS+=($SAMPLER)
sleep 2
size_before=$(stat -c %s "$WORK/cdn2.ts")
kill -TERM "$ENC_B"; wait "$ENC_B" 2>/dev/null || true
sleep 4
echo "B stopped, cdn2: $(coded_state cdn2)"
gwstatus cdn2 | jget 'd["coded"][2]["state"] == "lost" and d["coded"][0]["state"] == "up" and d["srt"]["connected"]' | grep -q True || { echo "cdn2 did not keep going without B"; exit 1; }
aus_v=$(gwstatus cdn2 | jget 'd["coded"][0]["aus"]'); sleep 2
[ "$(gwstatus cdn2 | jget 'd["coded"][0]["aus"]')" -gt "$aus_v" ] || { echo "video stopped with B"; exit 1; }
[ "$(stat -c %s "$WORK/cdn2.ts")" -gt "$size_before" ] || { echo "the TS stopped"; exit 1; }
curl -s "http://127.0.0.1:$GW_PORT/metrics" | grep 'egress_coded_input_up{channel="cdn2"'
start_encoder B "$B_PORT" "$DOC_B"
sleep 5
echo "B started again, cdn2: $(coded_state cdn2)"
gwstatus cdn2 | jget 'all(c["state"] == "up" for c in d["coded"])' | grep -q True || { echo "B's streams did not come back"; exit 1; }
grep -E '"coded_input_(lost|back)"' "$WORK/gw.log" | cut -c1-160
sleep 4
kill "$SAMPLER"
echo "cdn3 (every input lost for about 11 s): $(gwstatus cdn3 | jget '"fill_bytes %d, state %s" % (d["fill_bytes"], d["coded"][0]["state"])')"
python3 - "$WORK/cdn3.rate" "$MR3" <<'PY'
import sys
rows = [tuple(map(float, l.split())) for l in open(sys.argv[1]) if len(l.split()) == 2]
muxrate = float(sys.argv[2])
# Byte rate over sliding 1 s windows.
rates = []
for i, (t, n) in enumerate(rows):
    j = next((k for k in range(i, len(rows)) if rows[k][0] >= t + 1.0), None)
    if j is not None:
        rates.append((rows[j][1] - n) * 8 / (rows[j][0] - t))
print("  cdn3 bit rate per 1 s window over %d s: min %.0f, max %.0f, muxrate %.0f" % (rows[-1][0] - rows[0][0], min(rates), max(rates), muxrate))
assert max(rates) < 1.5 * muxrate, "a burst"
assert min(rates) > 0.6 * muxrate, "the TS did not keep the muxrate"
PY
grep -E '"coded_(fill_start|mux_rebase)".*cdn3' "$WORK/gw.log" | cut -c1-160

# A's video bitrate changes: the flow is replaced, the egress resumes at the next IDR.
reopens=$(gwstatus cdn1 | jget 'd["coded"][0]["reopens"]')
http PUT "http://127.0.0.1:$A_PORT/api/v1/config" "${DOC_A/\"bitrate\":4000000/\"bitrate\":3000000}" > /dev/null
sleep 6
echo "after A's PUT, cdn1: $(coded_state cdn1), video reopens $reopens -> $(gwstatus cdn1 | jget 'd["coded"][0]["reopens"]')"
[ "$(gwstatus cdn1 | jget 'd["coded"][0]["reopens"]')" -gt "$reopens" ] || { echo "the replaced video flow was not opened again"; exit 1; }
gwstatus cdn1 | jget 'd["coded"][0]["state"]' | grep -q up || { echo "video did not resume"; exit 1; }

# The whole recordings (kill, restart, PUT included) still decode cleanly.
for c in cdn1 cdn2 cdn3; do
  bad="$(ffmpeg -hide_banner -v warning -i "$WORK/$c.ts" -map 0 -f null - 2>&1 | grep -v 'Last message repeated' || true)"
  echo "$c whole recording ($(stat -c %s "$WORK/$c.ts") bytes): $(echo -n "$bad" | grep -c . || true) decode warnings/errors (the end cut included)"
  echo "$bad" | grep -v -e "PES packet size mismatch" -e "Packet corrupt" -e "corrupt input packet" -e "invalid header" -e "Error submitting" -e "Invalid data" | head -5 || true
  ! echo "$bad" | grep -q ontinuity || { echo "continuity errors in $c"; exit 1; }
  [ "$(echo "$bad" | grep -c "Packet corrupt" || true)" -le 4 ] || { echo "corrupt packets in $c beyond the end cut"; exit 1; }
done
# One TS per channel, plus cdn3's new TS when B came back (the PCR rebased); the PUT on A and
# B's restart in cdn2 (other streams kept going) start no new TS.
starts="$(grep -c '"coded_mux_open"' "$WORK/gw.log")"
echo "TS mux starts: $starts (4 expected: 3 channels + cdn3's rebase)"
[ "$starts" = 4 ] || { grep '"coded_mux_' "$WORK/gw.log" | cut -c1-200; exit 1; }
echo "coded egress ok"
