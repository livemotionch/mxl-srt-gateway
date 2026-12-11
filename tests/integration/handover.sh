#!/usr/bin/env bash
# mxl-encoder updates without interruption (the handover, lm-mxl-stack docs/function-handover.md),
# end to end on libmxl, without a registry: mxl-srt-flow-writer writes 720p50 (a moving bar) and
# two sines ("tone"); encoder A encodes H.264 + AAC + MP2 + SMPTE 302M; encoder B starts as a
# standby (LM_HANDOVER=standby, the same seed, output domain and state directory, ports of its
# own) and takes A's state and flows over at grain `at` as the orchestrator does it (freeze, load,
# ready, release/activate, A stops, register). mxl-coded-probe reads every encoded flow through
# the switch and dumps it.
# Checks, per flow: no AU missing (sequence numbers without a gap, no resync, no reopen), no
# discontinuity flag, PTS step by step (one frame or one audio frame each), every AU decodes; the
# first AU of B is an IDR with SPS/PPS; FFmpeg decodes the dumped elementary streams with
# -err_detect explode; the bar moves one step per frame through the switch (no frame missing or
# repeated); the decoded AAC and MP2 follow the written sines through the switch (no gap, no
# overlap, no jump); the standby refuses control (503) and writes nothing until `at`; a standby
# whose document differs from A's (other flow ids) is still a standby (the presence lock in
# STATE_DIR) and, stopped, leaves A's flows and output domain alone.
# Usage: tests/integration/handover.sh [mxl-encoder] [flow-writer] [coded-probe]
# Env: HANDOVER_TEST_DIR (default /dev/shm), HANDOVER_BFRAMES (default 0; 2 tests B-frames with
# tune film), HANDOVER_SECONDS (probe length, default 30).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BIN="${1:-$ROOT/build/mxl-encoder}"
WRITER="${2:-$(dirname "$BIN")/mxl-srt-flow-writer}"
PROBE="${3:-$(dirname "$BIN")/mxl-coded-probe}"
WORK="$(mktemp -d "${HANDOVER_TEST_DIR:-/dev/shm}/handover-test.XXXXXX")"
export WORK BIN WRITER PROBE
trap 'rc=$?; pkill -P $$ 2>/dev/null || true; [ "$rc" = 0 ] || { tail -n 30 "$WORK/a.log" "$WORK/b.log" >&2 || true; }; wait 2>/dev/null || true; rm -rf "$WORK"' EXIT
python3 - <<'PY'
import atexit, json, math, os, signal, subprocess, sys, time, urllib.error, urllib.request

WORK, BIN, WRITER, PROBE = (os.environ[k] for k in ("WORK", "BIN", "WRITER", "PROBE"))
BFRAMES = int(os.environ.get("HANDOVER_BFRAMES", "0"))
SECONDS = float(os.environ.get("HANDOVER_SECONDS", "30"))
SRC, VIDEO, AUDIO = "5a5a5a5a-0000-4000-8000-000000000003", "5a5a5a5a-0000-4000-8000-0000000000f1", "5a5a5a5a-0000-4000-8000-0000000000f2"
PORTS = {"a": 18301, "b": 18302, "c": 18303, "d": 18304}
FPS = 50
failures = []


def check(name, ok, detail=""):
    print(("PASS " if ok else "FAIL ") + name + (f"  ({detail})" if detail else ""), flush=True)
    if not ok:
        failures.append(name)


def call(side, method, path, body=None):
    data = None if body is None else (body if isinstance(body, bytes) else json.dumps(body).encode())
    req = urllib.request.Request(f"http://127.0.0.1:{PORTS[side]}{path}", data, {"content-type": "application/json"}, method=method)
    try:
        with urllib.request.urlopen(req, timeout=10) as r:
            raw = r.read()
            return r.status, json.loads(raw) if raw[:1] in (b"{", b"[") else raw.decode(), dict(r.headers)
    except urllib.error.HTTPError as e:
        raw = e.read()
        return e.code, json.loads(raw) if raw[:1] == b"{" else raw.decode(), dict(e.headers)


def wait(what, f, timeout=20):
    end = time.time() + timeout
    while time.time() < end:
        try:
            v = f()
            if v:
                return v
        except Exception:
            pass
        time.sleep(0.05)
    raise SystemExit(f"timed out waiting for {what}")


video = {"codec": "h264", "width": 1280, "height": 720, "rate": "50", "scan": "progressive", "bitrate": 6000000, "gop_seconds": 1.0,
         "bframes": BFRAMES, "preset": "veryfast", "tune": "film" if BFRAMES else "zerolatency", "loss": {"hold_ms": 300, "then": "slate"}}
doc = {"name": "Handover", "video": video, "audio_tracks": [
    {"id": "en", "codec": "aac", "layout": "stereo", "bitrate": 192000, "language": "eng", "label": "English",
     "routes": [{"receiver": 1, "channel": 1}, {"receiver": 1, "channel": 2}]},
    {"id": "fr", "codec": "mp2", "layout": "mono", "bitrate": 192000, "language": "fra", "label": "Francais", "routes": [{"receiver": 1, "channel": 1}]},
    {"id": "mics", "codec": "s302m", "layout": "302m-2", "language": "und", "label": "Mics",
     "routes": [{"receiver": 1, "channel": 1}, {"receiver": 1, "channel": 2}]}]}

os.makedirs(f"{WORK}/mxl", exist_ok=True)
procs = []


@atexit.register
def stop_all():
    for p in procs:
        if p.poll() is None:
            p.kill()
            p.wait()

writer = subprocess.Popen([WRITER, f"{WORK}/mxl/src", SRC, VIDEO, str(int(SECONDS) + 60), AUDIO, "tone"], env=dict(os.environ, SRTGW_WRITER_RATE="50"),
                          stdout=open(f"{WORK}/writer.log", "w"), stderr=subprocess.STDOUT)
procs.append(writer)
wait("the source", lambda: os.path.exists(f"{WORK}/mxl/src/{VIDEO}.mxl-flow/data"))


def encoder(side, extra=None):
    env = dict(os.environ)
    for k in ["LM_HANDOVER", "NMOS_REGISTRY_ADDRESS", "ENCODER_CONFIG_JSON"]:
        env.pop(k, None)
    env.update({"MXL_DOMAIN_SCAN_PATH": f"{WORK}/mxl", "MXL_OUTPUT_DOMAIN_DIR": f"{WORK}/mxl/enc", "STATE_DIR": f"{WORK}/state",
                "WEB_PORT": str(PORTS[side]), "NMOS_PORT": str(PORTS[side] + 10), "ENCODER": "cpu", "ENCODER_NMOS": "off",
                "NMOS_SEED": "handover-test", "ENCODER_NAME": "Handover", "ENCODER_CONFIG_JSON": json.dumps(doc),
                "ENCODER_TEST_VIDEO_FLOW": f"{SRC}/{VIDEO}", "ENCODER_TEST_AUDIO_FLOWS": f"{SRC}/{AUDIO}"})
    env.update(extra or {})
    p = subprocess.Popen([BIN], env=env, stdout=open(f"{WORK}/{side}.log", "w"), stderr=subprocess.STDOUT)
    procs.append(p)
    wait(f"encoder {side}", lambda: call(side, "GET", "/livez")[0] == 200)
    return p


a = encoder("a")
status = wait("A's flows", lambda: (lambda s: s if s["video"]["state"] == "running" else None)(call("a", "GET", "/api/v1/status")[1]))
check("A starts active", call("a", "GET", "/api/v1/handover")[1]["phase"] == "active")
flows = {"video": status["video"]["flow_id"], **{t["id"]: t["flow_id"] for t in status["audio"]}}
time.sleep(1)
probes = {}
for name, flow in flows.items():
    probes[name] = subprocess.Popen([PROBE, "--domain", f"{WORK}/mxl/enc", "--flow", flow, "--seconds", str(SECONDS), "--decode", "--dump", f"{WORK}/{name}.es"],
                                    stdout=open(f"{WORK}/{name}.jsonl", "w"), stderr=subprocess.STDOUT)
    procs.append(probes[name])
time.sleep(3)

# B: the new version as the orchestrator starts it (its own ports).
b = encoder("b", {"LM_HANDOVER": "standby"})
st = call("b", "GET", "/api/v1/handover")[1]
check("B starts as a standby", st["phase"] == "standby", st["phase"])
code, body, headers = call("b", "PUT", "/api/v1/config", doc)
check("the standby refuses control (503, Retry-After)", code == 503 and headers.get("Retry-After") == "1", f"{code}")
time.sleep(2)
check("the standby encodes nothing before its load", call("b", "GET", "/api/v1/status")[1]["video"]["state"] == "standby")

# A standby whose document differs from the running one's (other tracks, no video: it computes
# other flow ids, none of which A writes) is still a standby: A holds the presence lock in the
# instance's state directory. Stopped as the orchestrator's undo stops it, it removes nothing: A's
# flows and output domain stay and A goes on writing.
other = {"name": "Other", "video": None, "audio_tracks": [
    {"id": "other", "codec": "aac", "layout": "stereo", "bitrate": 128000, "language": "deu", "label": "Other",
     "routes": [{"receiver": 1, "channel": 1}, {"receiver": 1, "channel": 2}]}]}
for side, extra, what in [("c", {}, "the same output domain"),
                          ("d", {"MXL_OUTPUT_DOMAIN_DIR": f"{WORK}/mxl/enc-empty"}, "an output domain nobody writes (the lock alone)")]:
    p = encoder(side, {"LM_HANDOVER": "standby", "ENCODER_CONFIG_JSON": json.dumps(other), **extra})
    st = call(side, "GET", "/api/v1/handover")[1]
    check(f"a standby with another document ({what}) starts as a standby", st["phase"] == "standby", st["phase"])
    check(f"it refuses control (503)", call(side, "PUT", "/api/v1/config", other)[0] == 503)
    before = call("a", "GET", "/api/v1/handover")[1]["last_written"]
    p.send_signal(signal.SIGTERM)
    check("stopped (SIGTERM), it exits", p.wait(timeout=20) in (0, 143), str(p.returncode))
    check("A's flows and output domain are still there", all(os.path.exists(f"{WORK}/mxl/enc/{f}.mxl-flow/data") for f in flows.values()))
    check("A goes on writing, active", wait("A writing on", lambda: (lambda h: h["phase"] == "active" and h["last_written"] > before + 5)(call("a", "GET", "/api/v1/handover")[1]), 10))

# A handover that is aborted before its grain (the orchestrator's undo): A goes on writing, B is
# a standby again; nothing in the flows shows it.
code, frozen, _ = call("a", "POST", "/api/v1/handover/freeze", {"timeout_ms": 60000})
call("b", "POST", "/api/v1/handover/load", json.dumps(frozen["snapshot"]).encode())
wait("B ready (trial)", lambda: call("b", "GET", "/api/v1/handover")[1]["ready"], 30)
trial_at = call("a", "GET", "/api/v1/handover")[1]["index"] + FPS
call("a", "POST", "/api/v1/handover/release", {"at": trial_at})
call("b", "POST", "/api/v1/handover/activate", {"at": trial_at})
ra, rb = call("a", "POST", "/api/v1/handover/abort", {}), call("b", "POST", "/api/v1/handover/abort", {})
check("abort: A active again, B a standby again", ra[1]["phase"] == "active" and rb[1]["phase"] == "standby" and not rb[1]["loaded"],
      f"{ra[1]['phase']} / {rb[1]['phase']}")
check("abort: A takes control again", call("a", "PUT", "/api/v1/config", doc)[0] == 200)
check("abort: A wrote past the trial grain", wait("A past the trial grain", lambda: call("a", "GET", "/api/v1/handover")[1]["last_written"] > trial_at + 5, 10))

t0 = time.time()
code, frozen, _ = call("a", "POST", "/api/v1/handover/freeze", {"timeout_ms": 60000})
check("freeze A answers its snapshot", code == 200 and frozen["snapshot"]["format"] == "mxl-encoder-handover", json.dumps(frozen)[:300])
code, body, _ = call("a", "PUT", "/api/v1/config", doc)
check("frozen A refuses control", code == 503, str(code))
code, body, _ = call("b", "POST", "/api/v1/handover/load", json.dumps(frozen["snapshot"]).encode())
check("B loads it", code == 200, json.dumps(body))
wait("B ready", lambda: call("b", "GET", "/api/v1/handover")[1]["ready"], 30)
st = call("a", "GET", "/api/v1/handover")[1]
at = st["index"] + FPS  # 1 s ahead, as the orchestrator
code, body, _ = call("a", "POST", "/api/v1/handover/release", {"at": at})
check("release A at grain at", code == 200, json.dumps(body)[:200])
code, body, _ = call("b", "POST", "/api/v1/handover/activate", {"at": at})
check("activate B at grain at", code == 200, json.dumps(body)[:200])
wait("B wrote at", lambda: call("b", "GET", "/api/v1/handover")[1]["last_written"] >= at, 15)
a.send_signal(signal.SIGTERM)
a.wait(timeout=15)
code, body, _ = call("b", "POST", "/api/v1/handover/register", {})
ms = (time.time() - t0) * 1000
st = call("b", "GET", "/api/v1/handover")[1]
check("B is active and registered", code == 200 and st["phase"] == "active" and st["registered"], json.dumps(st))
print(f"handover at grain {at}, {ms:.0f} ms from freeze to register", flush=True)
code, body, _ = call("b", "PUT", "/api/v1/config", doc)
check("B takes control after the handover", code == 200, str(code))
for p in probes.values():
    p.wait(timeout=SECONDS + 30)

blog = open(f"{WORK}/b.log").read()
follows = [json.loads(l) for l in blog.splitlines() if "coded_flow_follow" in l]
print("follow:", [(f.get("flow", "")[:8], f.get("result"), f.get("predecessor_sequence"), f.get("waiting_aus")) for f in follows], flush=True)
check("each of B's flows followed A's last AU (no timeout)", len(follows) == 4 and all(f.get("result") == "followed" for f in follows))
first_b = {f["flow"]: int(f["predecessor_sequence"]) + 1 for f in follows if f.get("predecessor_sequence")}

AU_NS = {"video": 1e9 / FPS, "en": 1024 / 48000 * 1e9, "fr": 1152 / 48000 * 1e9, "mics": 1e9 / FPS}
for name, flow in flows.items():
    lines = [json.loads(l) for l in open(f"{WORK}/{name}.jsonl") if l.strip().startswith("{")]
    aus = [l for l in lines if "seq" in l]
    summ = [l for l in lines if l.get("summary")][0]
    seqs = [x["seq"] for x in aus]
    steps = [aus[i + 1]["pts"] - aus[i]["pts"] for i in range(len(aus) - 1)]
    sw = [i for i, x in enumerate(aus) if x["seq"] == first_b.get(flow)]
    check(f"{name}: B's first AU is in the capture", len(sw) == 1)
    i = sw[0] if sw else 0
    print(f"{name}: {len(aus)} AUs, B from seq {first_b.get(flow)} (AU {i}, pts {aus[i]['pts'] if aus else 0})", flush=True)
    check(f"{name}: sequence numbers without a gap", all(seqs[k + 1] == seqs[k] + 1 for k in range(len(seqs) - 1)) and summ["gaps"] == 0 and summ["dropped"] == 0
          and summ["overruns"] == 0 and summ["reopens"] == 0, json.dumps(summ))
    # A's first AU (sequence 0) carries it when the capture reaches back to A's start.
    check(f"{name}: no discontinuity flag but on A's first AU", all(not x["disc"] or x["seq"] == 0 for x in aus), str(summ["discontinuity"]))
    check(f"{name}: no substitute AU", summ["substitute"] == 0, str(summ["substitute"]))
    check(f"{name}: decodes without an error", summ["decode_errors"] == 0, f"{summ['decoded']} decoded")
    if name == "video" and BFRAMES == 0:
        check("video: PTS one frame apart throughout", all(abs(d - AU_NS[name]) <= 1 for d in steps), f"steps {sorted(set(steps))}")
    elif name == "video":
        pts = sorted(x["pts"] for x in aus)
        # The capture's last AUs in decode order may be a P whose B-frames came after it ended.
        pts = pts[:len(pts) - (BFRAMES + 1)]
        bad = [(k, len(pts), (pts[k] - aus[i]["pts"]) // AU_NS[name], pts[k + 1] - pts[k]) for k in range(len(pts) - 1) if abs(pts[k + 1] - pts[k] - AU_NS[name]) > 1]
        check("video: every frame's PTS once (B-frames)", not bad, f"(index, of, frames from the switch, step) {bad[:6]}")
        dts = [x["dts"] for x in aus]
        check("video: DTS increasing through the switch", all(dts[k + 1] > dts[k] for k in range(len(dts) - 1)))
    else:
        check(f"{name}: PTS one audio frame apart throughout", all(abs(d - AU_NS[name]) <= 2 for d in steps), f"steps {sorted(set(steps))[:6]}")
    if name == "video" and sw:
        x = aus[i]
        check("video: B's first AU is an IDR with its parameter sets", x["sync"] == 1 and x["ps"] == 1, json.dumps(x))
        syncs = [k for k, y in enumerate(aus) if y["sync"]]
        gaps = [syncs[k + 1] - syncs[k] for k in range(len(syncs) - 1)]
        print(f"video: IDRs at AU {syncs}, GOPs {gaps}", flush=True)
        check("video: one GOP cut short (at the switch), no other extra IDR (the aborted trial left none)",
              sum(1 for g in gaps if g != FPS) <= 1 and i in syncs and all(g == FPS for g in gaps[syncs.index(i):]))
    if name in ("en", "fr") and sw:
        print(f"{name}: around the switch pts {[aus[k]['pts'] for k in range(max(0, i - 2), min(len(aus), i + 2))]}", flush=True)

# FFmpeg on the dumps.
def ff(args):
    r = subprocess.run(["ffmpeg", "-nostdin", "-hide_banner", "-v", "error", *args], capture_output=True)
    return r.returncode, r.stderr.decode(), r.stdout


rc, err, _ = ff(["-err_detect", "explode", "-f", "h264", "-i", f"{WORK}/video.es", "-f", "null", "-"])
check("ffmpeg decodes the H.264 dump (-err_detect explode)", rc == 0 and not err.strip(), err[:300])
rc, err, raw = ff(["-f", "h264", "-i", f"{WORK}/video.es", "-vf", "crop=1280:8:0:360,scale=1280:1,format=gray", "-f", "rawvideo", "-"])
frames = [raw[k:k + 1280] for k in range(0, len(raw) - 1279, 1280)]
pos = []
for f in frames:
    w = [c for c in range(1280) if f[c] > 128]
    pos.append(sum(w) / len(w) if w else -1)
moves = [round((pos[k + 1] - pos[k]) % (210 * 6)) for k in range(len(pos) - 1)]
bad = [k for k, m in enumerate(moves) if m != 6]
# B's first frame in display order; the 2 s on either side of it are the handover's.
vaus = [json.loads(l) for l in open(f"{WORK}/video.jsonl") if l.strip().startswith("{") and '"seq"' in l]
first = [x for x in vaus if x["seq"] == first_b.get(flows["video"])]
shown = sum(1 for x in vaus if first and x["pts"] < first[0]["pts"])
near = [k for k in bad if abs(k - shown) <= 2 * FPS]
print(f"bar: B's first frame is decoded frame {shown}; odd steps anywhere: {len(bad)} (a source grain late on a loaded VM repeats a frame)", flush=True)
check("the bar moves one step per frame through the switch (no frame missing or twice)", len(frames) > 100 and shown > 2 * FPS and not near,
      f"{len(frames)} frames, odd steps at {bad[:10]}: {[moves[k] for k in bad[:10]]}")


def tone_check(name, fmt, channels):
    lines = [json.loads(l) for l in open(f"{WORK}/{name}.jsonl") if l.strip().startswith("{")]
    aus = [l for l in lines if "seq" in l]
    rc, err, raw = ff(["-f", fmt, "-i", f"{WORK}/{name}.es", "-f", "f32le", "-ac", str(channels), "-ar", "48000", "-"])
    import array
    s = array.array("f")
    s.frombytes(raw[: len(raw) // 4 * 4])
    n0 = aus[0]["pts"] * 3 // 62500  # sample index of the first AU (sampleNs inverse)
    sw = [k for k, x in enumerate(aus) if x["seq"] == first_b.get(flows[name])][0]
    per = 1024 if name == "en" else 1152
    total = len(s) // channels
    check(f"{name}: decoded samples = AUs × frame size", total == len(aus) * per, f"{total} vs {len(aus) * per}")
    def frame_errors(shift):
        errs = []
        for f in range(len(aus)):
            e = 0.0
            for k in range(per):
                i = f * per + k
                if i >= total:
                    break
                ideal = 0.25 * math.sin(2 * math.pi * 1000 * ((n0 + i + shift) % 96) / 48000)
                e = max(e, abs(s[i * channels] - ideal))
            errs.append(e)
        return errs
    # The codec's own delay: the shift (samples) that fits best, the same for the whole capture.
    shift = min(range(-4, 5), key=lambda d: sorted(frame_errors(d)[3:203])[100])
    errs = frame_errors(shift)
    body = sorted(errs[3:])
    median = body[len(body) // 2]
    around = errs[sw - 2: sw + 3]
    print(f"{name}: per-frame max error vs the written sine (shift {shift}): median {median:.5f}, worst {max(errs[3:]):.5f}, "
          f"frames around the switch {[round(x, 5) for x in around]}", flush=True)
    check(f"{name}: the decoded audio follows the sine through the switch", max(around) < max(4 * median, 0.01) and median < 0.02)


tone_check("en", "aac", 2)
tone_check("fr", "mp3", 1)

print("\n" + ("ALL PASS" if not failures else f"FAILED: {failures}"), flush=True)
sys.exit(1 if failures else 0)
PY
