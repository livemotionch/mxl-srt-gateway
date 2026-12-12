# mxl-srt-gateway

Bridges compressed SRT contribution streams and uncompressed MXL flows, in both
directions, on one host.

Part of [mxl-stack](https://github.com/LeeO86/mxl-stack), a collection of open-source MXL media functions with Docker Compose and Kubernetes examples.

![mxl-srt-gateway dashboard: an SRT ingest and an egress channel](docs/images/web-ui.png)

- **Ingest (SRT → MXL):** MPEG-TS over SRT, decode, adapt to the target raster,
  frame-synchronise to TAI, write `video/v210` and `audio/float32`.
- **Egress (MXL → SRT):** read MXL, optionally adapt, encode, mux MPEG-TS, send SRT.

One process serves many channels. A failing channel does not stop the others.
The MXL side is a normal NMOS node (IS-04 / IS-05, BCP-007-03). The SRT side is
configured in the UI, the REST API or `SRTGW_CONFIG_FILE`.

The container image links libx264 and libx265, so the image is
**GPL-2.0-or-later**. The gateway sources in this repository stay MIT. See
`THIRD_PARTY_NOTICES.md`.

## Prefer caller mode

When the far end can listen, configure the channel as **caller**. Only outbound
UDP is required. Use an internet-facing **listener** only with the NAT rule in
`docs/network.md`, a passphrase (AES-256 by default) and a stream-id allow-list.
`exposure=internet` refuses to start without those.

SRT is UDP and does not pass a corporate HTTP proxy.

## Build

C++20, CMake ≥ 3.24, Ninja, GCC ≥ 12 or Clang ≥ 16. The unit tests need no
media libraries. The `mxl-srt-gateway` binary needs FFmpeg (libavformat,
libavcodec, libavfilter, libswresample, libswscale) and libsrt.

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="/opt/mxl;$HOME/mxl/build/vcpkg_installed/x64-linux" \
  -DSRTGW_WITH_NMOS=ON -DNMOS_CPP_DIR=/tmp/nmos-cpp/Development
cmake --build build -j"$(nproc)"
./build/unit-tests
SRTGW_TEST_SECONDS=8 tests/integration/ci.sh ./build/mxl-srt-gateway
tests/integration/reopen.sh ./build/mxl-srt-gateway
tests/integration/reconnect.sh ./build/mxl-srt-gateway
tests/integration/caller_diag.sh ./build/mxl-srt-gateway
tests/integration/startup.sh ./build/mxl-srt-gateway
tests/integration/stop.sh ./build/mxl-srt-gateway
tests/integration/avsync.sh ./build/mxl-srt-gateway
tests/integration/egress_gaps.sh ./build/mxl-srt-gateway
tests/integration/multi_caller.sh ./build/mxl-srt-gateway
```

Pins, recorded in `IMPLEMENTATION_PLAN.md`:

| Component | Pin |
| --- | --- |
| MXL `main` (event flows) | `ce5ac2bffa5d4cc14e1202d5a1ccca3b68f67ca3` (`-DMXL_ENABLE_FABRICS_OFI=OFF`) |
| nmos-cpp | `fe303849527394b03bdedc8f161f377fe458bb62` |
| libsrt | `v1.5.4` (OpenSSL encryption in the image) |
| FFmpeg | `n7.1.5` |

`docker/Dockerfile` is the build that produces `ghcr.io/leeo86/mxl-srt-gateway`.
It is labelled `io.dmf.mxl.revision`.

## Run

Environment overrides the stored settings (`STATE_DIR/settings.json`, or the
JSON file `SRTGW_CONFIG_FILE` when it is set), which override the defaults
(see "Settings, export and import" below). Unknown environment variables are ignored. Invalid configuration
exits **78**. A port that cannot be bound, or a domain that cannot be created,
exits **75**. SIGTERM exits **143**. A clean run that is stopped another way
exits **0**. On SIGTERM every channel is asked to stop at once and they end in
parallel: reconnect backoffs and a caller's connect wake within 20 ms, so a
gateway with any number of channels, connected or not, exits in under a second
on the lab host (`tests/integration/stop.sh`; the Kubernetes examples give 30 s,
`terminationGracePeriodSeconds`).

State the process writes lives under `STATE_DIR` (default `/config`):
`settings.json` (the settings it owns), `channel-state.json` (the audio
matrices) and `routes.json` (IS-05 activations). Mount that directory if it
must survive a restart. With `SRTGW_CONFIG_FILE` the settings and the channels
go into that file instead. Passphrases are stored in the config file in plain
text, because that file is the secret; they are never logged and are omitted
from the API unless `GET /api/v1/channels/:id/peer-url?secrets=1`. Without a
config file the gateway does not store channels or passphrases at all.

| Key | Default | Meaning |
| --- | --- | --- |
| `WEB_PORT` | `8120` | UI, REST, `/livez`, `/readyz`, `/metrics`, widgets |
| `WIDGET_FRAME_ANCESTORS` | `'self'` | CSP `frame-ancestors` of the `/widget` pages; `/widgets` answers these origins with CORS. `;`, `,` or control characters exit 78 |
| `NMOS_PORT` | `3272` | IS-04/IS-05 node API. WebSocket is `NMOS_PORT`+1 |
| `SRT_PORT_RANGE` | `9000-9099` | listener ports this process may bind |
| `MXL_DOMAIN_SCAN_PATH` | `/Volumes/mxl` | parent of every domain directory, mirrors included |
| `MXL_OUTPUT_DOMAIN_DIR` | `/Volumes/mxl/srtgw-<seed>` | this function's domain, created if missing |
| `MXL_OUTPUT_DOMAIN_ID` | UUIDv5 from `NMOS_SEED` | stable domain id. An existing `domain_def.json` with a different id is not overwritten |
| `MXL_HISTORY_DURATION_MS` | `1000` | `history_duration` written when this process creates `options.json`. `SRTGW_HISTORY_DURATION_NS` is the old name |
| `MXL_CLEANUP_ON_EXIT` | `false` | on SIGTERM, delete only this function's output domain directory |
| `STATE_DIR` | `/config` | writable state directory |
| `SHUTDOWN_TIMEOUT_S` | `10` | bound on SIGTERM work |
| `DECODER` / `ENCODER` | `auto` | `auto`, `nvdec`/`nvenc`, or `cpu` |
| `GPU_FLOWS` | `auto` | `auto`: with NVDEC an ingest's video goes straight into its flow's GPU copy (below); `off`: as 1.5.1-lm.3 |
| `GPU_FLOWS_HOST` | `on-demand` | with GPU copies, the host (RAM) grains: `on-demand` only while a reader wants them, `always` every grain |
| `NMOS_SEED` | `HOST_ID-srtgw` | UUIDv5 seed for the node, device, flows, senders, receivers and domain id |
| `NMOS_LABEL` | node label is `HOST_ID`, device label is `MXL SRT Gateway` | node label and device label |
| `NMOS_TAGS` | empty | JSON object of tag name to array of strings, copied onto the node and device |
| `NMOS_REGISTRY_ADDRESS` / `NMOS_REGISTRY_PORT` | empty / `3210` | Registration API. Empty address means the node does not register |
| `NMOS_QUERY_ADDRESS` | the registry address | Query API host used by `/readyz` |
| `NMOS_QUERY_PORT` | registry port + 1 | Query API port. The registry's Query WebSocket is that port + 1 (`P+2` when registration is `P`) |
| `NMOS_DNS_SD` | `false` | `false` disables DNS-SD browse and mDNS advertisement (`pri` and `highest_pri` are max int). No Avahi daemon is required |
| `NMOS_HOST_ADDRESS` | first non-loopback IPv4 | address announced on the node, in IS-05, and in the UI request line. Must be an IPv4 literal, not `0.0.0.0`, `127.0.0.1` or a hostname. `SRTGW_PUBLIC_IP` is the same setting |
| `SRT_PEER_URL_HOST` | empty | host name or IP in the channels' `peer_url` (the copyable `srt://` line) instead of the announced address, e.g. the node's or an edge's name when the announced address is a pod IP that nobody outside the cluster can reach. Only the peer URL uses it |
| `HOST_ID` | hostname | identity used in the default seed. It is not announced as an address |
| `LOG_LEVEL` | `info` | |
| `SRTGW_CONFIG_FILE` | unset | standalone: one JSON file of the settings above, `channels` and `channel_state`, written on every change. Replaces `settings.json` and `channel-state.json` |

### Settings, export and import

Each setting has one owner. The gateway owns and stores **`DECODER`,
`ENCODER`, `GPU_FLOWS`, `GPU_FLOWS_HOST` and `LOG_LEVEL`**, its own choices
that do not depend on the host,
plus the **audio matrices** set on the Audio tab (`PUT /channels/:id/matrix`).
Everything else in the table describes the host or the deployment (addresses,
ports, the NMOS identity, the MXL domain, `STATE_DIR`, shutdown and history)
and comes from the environment. The channels belong to whoever creates them
through the channel API or `SRTGW_CHANNELS_JSON` (in Livemotion's stack, the
orchestrator), and the A/V delays to whoever sets them through `/api/v1/av`.

- **Without `SRTGW_CONFIG_FILE`** (the default in a container):
  `PUT /api/v1/config` takes only the owned settings, writes them to
  `STATE_DIR/settings.json` (atomically: a temporary file, fsync, rename) and
  answers 400 with `fields` for any other key (it would not survive a
  restart) and for an unknown one (`FOO`, `decoder` in lower case); nothing
  of a refused `PUT` applies. A `null` resets a setting: it leaves the file.
  A setting the environment sets is refused, with a value or `null`
  (`fields` says so); it shows as `origin: env`, wins at start and is never
  written: a value stored before the environment set it is not used, and it
  is dropped from the file the next time the file is written (the next `PUT`
  or import). At start `settings.json` is read under the environment; other
  keys in it are ignored (`settings_file_key_ignored`), a value this version
  does not take falls back to the default (`settings_file_value_ignored`, e.g.
  after a rollback), and an unreadable file means the defaults
  (`settings_file_unreadable`): the gateway starts either way. The file has
  no channels.
  `channel-state.json` keeps each channel's matrix by channel id; a channel
  created with that id gets it back (the stack's channels after a restart),
  a channel document that sets the audio itself (`audio_outputs`,
  `audio_preset`, `egress.audio_tracks`, `egress.audio_preset`), on a `PUT`
  or in `SRTGW_CHANNELS_JSON` at start, replaces it, and `DELETE` removes it.
  An entry that does not apply is skipped and dropped
  (`channel_state_entry_ignored`). Entries dropped at start are written out
  at once (`channel_state_rewritten`), so a later restart does not bring them
  back. A state volume that cannot be written logs
  `channel_state_not_saved` (the matrix still applies).
- **With `SRTGW_CONFIG_FILE`** (standalone): that file holds every setting
  that was set, the channels with their passphrases and `channel_state`, as
  before 1.5.1-lm.5. `PUT /api/v1/config` takes every setting (not one the
  environment sets). `STATE_DIR/settings.json` is not used. Back up that
  file to keep the channels: the export no longer carries them.

`GET /api/v1/config/export` holds only what the gateway owns, the same in both
modes:

```json
{"format": "mxl-srt-gateway", "version": 2,
 "settings": {"DECODER": "cpu"},
 "channel_state": {"srt-1": {"audio_outputs": [{"channels": 16, "preset": "custom", "routes": [...]}]},
                   "out-1": {"egress": {"audio_tracks": [...]}}}}
```

`settings` has the owned settings that are stored (not defaults, not the
environment's). No channels, no secrets (`?secrets=1` is ignored), no host
values. `?format=env` gives the stored owned settings as `KEY=value` lines.

`POST /api/v1/config/import` applies that document: it replaces the stored
owned settings (one that is missing is reset; a value it cannot take is
skipped with a warning and the current one stays) and replaces the channel
state as a whole: the channels `channel_state` names get that audio (only
`audio_outputs` and `egress.audio_tracks`; for an id with no channel yet it
is kept and applies when the channel is created; with a config file it is
skipped), each entry on its own (one that does not apply is skipped with a
warning: that channel's matrix is dropped and it goes back to its own audio),
and a channel whose matrix is not in it goes back, live, to the audio of its
own document or the defaults. An import without a `channel_state` object
leaves the matrices as they are (with a warning when it has `settings`). It never
changes the channel list, a passphrase or a host setting. Importing the
gateway's own export is a no-op, and `restart_required` is set only when
`DECODER`, `ENCODER`, `GPU_FLOWS` or `GPU_FLOWS_HOST` changed (`LOG_LEVEL` and
the matrices apply at once).
Everything it skips is listed in the answer's `warnings` (and logged as
`config_import_warning`). An export of 1.5.1-lm.1 to lm.4 (every setting at
the top, `origin`, `channels`) imports without error: of the owned settings
only those the exporting gateway had stored (`origin: file`) and that are not
the default are taken (lm.3 and lm.4 marked everything an import carried as `file`); its
channels, its host and environment settings are skipped with a warning.
Such an export, and `KEY=value` lines, leave the channel state as it is.

`/readyz` is 200 only when channels are up and, if `NMOS_REGISTRY_ADDRESS` is
set, the Query API lists this node. `/livez` is 200 while the process is up.
`/metrics` is Prometheus text with the `mxl_srt_gateway_` prefix: per channel
state, SRT statistics, frames, frame sync, audio, decode and encode rates,
`codec_delay_ms`, `encode_latency_seconds`, `codec_info`, `failover_active`,
`mxl_flow_reopens_total` (label `reason`: `recreated`, `stalled`),
`av_resyncs_total` and `av_resync_jump_ms` (label `essence`: `video`, `audio`),
`egress_repeated_frames_total`, `egress_slate_frames_total`,
`egress_audio_silent_grains_total`, `srt_connect_failures_total` (failed connect
attempts of a caller or rendezvous channel's main link), the `gpu_flow_*` series of
an ingest's GPU copy (below); per process `process_resident_bytes`. It has no GPU gauges (1.4.2): the node's
DCGM exporter has GPU memory and NVENC/NVDEC load. Whether a channel's video
runs on NVDEC or NVENC is its status's `video_codec_hw` (`nvdec`, `nvenc`,
`none`) and the `codec_opened` log line of each decoder or encoder open, with
`fallback` saying why the CPU codec took over (`no_nvdec_decoder`,
`no_nvenc_encoder`, `cuda_unavailable`, `open_failed`).

REST, all under `/api/v1`: `GET /status`, `GET /info`, `GET /nmos`,
`GET /domains`, `GET|PUT /config`, `GET /config/export` (`?format=env`),
`POST /config/import`, `GET|POST /channels`,
`GET|PUT|DELETE /channels/:id`, `PUT /channels/:id/matrix`,
`POST /channels/:id/route`, `GET /channels/:id/status`, `GET /channels/:id/thumbnail`,
`GET /channels/:id/peer-url` (`?secrets=1`, below),
WebSocket `/api/v1/events`. Outside it: `GET /widgets` and `GET /widget/channel-status`
(below). `GET /info` has the versions, the node label, the
announced address, the config file and `settings_file` (where the settings are
stored). `GET /domains` lists the MXL domains
under `MXL_DOMAIN_SCAN_PATH` with their flows. `egress.preset` is the x264
preset; `egress.audio_preset` picks the audio tracks (`8x-stereo-aac`,
`16ch-302m`, `5.1+stereo`, `stereo`).

The web UI on `WEB_PORT` has the tabs Dashboard (every channel with picture,
SRT statistics and meters), Channels (all channel settings, new, enable,
delete, the egress MXL source), Audio (ingest matrix, egress tracks), NMOS &
MXL, Status and Settings (origins, export, import). Edits stay drafts until
they are applied, across tab switches and reconnects. Passphrases are
write-only; only the peer URL's "With passphrase" button shows one (below).

Widgets: operator screens can frame one channel. `GET /widgets` lists the widgets as
`[{id, title, params, min_size, version}]` (`params` is a JSON schema of the
query). `GET /widget/channel-status?channel=<id>[&theme=dark|light|transparent]`
(`min_size` 360×200) shows the channel's state, whether it is listening,
calling or connected and to which peer, rate, RTT, lost and retransmitted
packets, latency, SRT buffer, dropped packets, the MXL audio meters (ingest),
errors and alarms, and a Start/Stop button (the channel's `enabled`; Stop asks
once more). The page uses the gateway's own API and posts `widget-ready` and
`widget-size` to its parent. Only the pages that `WIDGET_FRAME_ANCESTORS` names
may frame it; on the platform set it to `'self' https://designer.<fqdn>`.

On the platform, set `NMOS_HOST_ADDRESS` to the pod IP (or the node IP on a
host network), `NMOS_SEED` to `<production>-srtgw`, `NMOS_LABEL` and
`NMOS_TAGS`, `MXL_CLEANUP_ON_EXIT=true`, and mount `/Volumes/mxl` plus a
writable `/config`. `deploy/mxl-srt-gateway.yaml` is that shape. Two instances
on one node need distinct `WEB_PORT`, `NMOS_PORT` and `SRT_PORT_RANGE`.

The image is built with NVDEC, NVENC and the CUDA filters (`bwdif_cuda`,
`yadif_cuda`, `scale_cuda`). Those libraries are loaded when a device is
opened, so the process starts on a host with no GPU and stays on the CPU
codecs. To use the GPU, run it with the NVIDIA Container Toolkit
(`docker run --gpus all` or `runtimeClassName: nvidia`). The image sets
`NVIDIA_DRIVER_CAPABILITIES=compute,utility,video` so the toolkit mounts
`libcuda`, `libnvidia-encode` and `libnvcuvid`. `auto` tries NVDEC, the CUDA
filters on those frames, and NVENC, and falls back per stream when the device
or the graph cannot be opened.

### GPU copies (`GPU_FLOWS`, Livemotion)

With `GPU_FLOWS=auto` (the default) and NVDEC, an ingest's video is a GPU-only
source: its pictures go into the video flow's GPU copy
([mxl-gpu](https://github.com/livemotionch/mxl-gpu) 0.2, `libmxl-gpu.so` in the
image, loaded at run time) and reach RAM only on demand. Core MXL readers still
see an ordinary flow; nothing changes for NMOS.

- The decoded NV12/P010 surface is converted to v210 by the same CUDA kernels as
  before (`nv12ToV210`, `p010ToV210`, the colour handling of the CPU path), into a
  buffer that stays on the GPU. For each grain the writer copies the picture the
  frame synchroniser picked into the copy's slot (device to device; one field's
  rows for an interlaced flow), waits for the GPU and publishes it. It is the copy's
  native writer (`MXL_GPU_WRITER_NATIVE`): an `mxl-gpu-agent` stops uploading it.
  The slate and pictures decoded on the CPU are uploaded into the copy.
- Host grains, `GPU_FLOWS_HOST=on-demand`: downloaded from the slot only while a
  core MXL reader reads the flow (it read within the last 200 ms) or a GPU reader
  that fell back to RAM asks for them (`mxlGpuReaderWantHost`). Otherwise the grain
  is committed `MXL_GRAIN_FLAG_INVALID` (its index and time count, no pixels). A
  reader that starts reading from RAM gets one invalid grain, then valid ones.
  `always` downloads every grain (the copy and RAM hold the same bytes).
- The ring has 16 slots from the start (a recorder asks for 15, and growing a
  running ring costs its readers about 4 grains) and grows when a reader asks for
  more (`{"slots": N}`, up to 64: a new generation, readers import it again).
- Until NVDEC gives its first picture (connecting, a CPU decoder for the stream)
  the gateway writes its host flow as before, and an agent may fill the copy. If the
  copy fails (a CUDA error), the channel goes on with the host flow alone, as with
  `GPU_FLOWS=off`, and logs `gpu_flow_failed`.
- `GPU_FLOWS=off`, `DECODER=cpu` (or the channel's), a stream NVDEC cannot decode,
  a build or image without libmxl-gpu, or a host without CUDA: as 1.5.1-lm.3.

The channel status has `gpu_flow`: `state` (`off`, `waiting`, `active`, `error`),
`reason` (`gpu_flows_off`, `cpu_decoder`, `cpu_adaptation`, `no_libmxl_gpu`, `no_cuda`,
`filler_busy`, …), `host`, `host_written_now`, `gpu` (CUDA ordinal), `slots`,
`generation`, `grains` (published in the copy), `host_written`, `host_skipped`,
`grows`, and smoothed times in ms: `convert_ms` (the kernel), `copy_ms` (the
picture into the slot) and `host_ms` (the slot into a host grain). `/metrics`
has `gpu_flow_active`, `gpu_flow_grains_total`,
`gpu_flow_host_grains_total{written="true"|"false"}`, `gpu_flow_slots`,
`gpu_flow_grows_total` and `gpu_flow_ms{step="convert"|"copy"|"host"}`. Logs:
`gpu_flow_filling` (gpu, slots, generation), `gpu_flow_host` (written true or
false, on each change), `gpu_flow_grown`, `gpu_flow_failed`,
`gpu_flow_unavailable`. The Channels tab shows the copy under the decoder.

Measured on lm-ob1-io1 (RTX 4000 Ada on PCIe 4.0 x8), one H.264 ingest, `off`
against `auto` with `on-demand` and no RAM reader (CPU of the gateway container,
`docker stats`; PCIe from `nvidia-smi dmon`, other tenants on the GPU included):

| | 1080p50 `off` | 1080p50 `auto` | 2160p50 `off` | 2160p50 `auto` |
| --- | --- | --- | --- | --- |
| gateway CPU (one core = 100 %) | 17.4 % | 8.8 % | 36.4 % | 16.2 % |
| GPU → host | 415 MB/s | 15 MB/s | 925 MB/s | 2 MB/s |
| with a GPU reader: gateway + agent CPU | 21.1 % + 1.4 % | 6.7 % | 34.0 % + 1.7 % | 13.6 % |
| with a GPU reader: host → GPU (the agent's upload) | 299 MB/s | 4 MB/s | 1.1 GB/s (computed: that sample had another tenant's traffic) | 10 MB/s |
| kernel / copy into the slot | | 0.06 / 0.14 ms | | 0.17 / 0.25 ms |

A 1080p50 v210 stream is 276 MB/s, 2160p50 1.1 GB/s: `off` downloads it in the
gateway and an agent uploads it again for GPU readers; `auto` keeps it on the GPU.

On the CPU (no GPU, or `ENCODER=cpu`), egress encodes with libx264 at the
channel's `egress.preset` (default `veryfast`) and `egress.tune` (default
`zerolatency`). `egress.threads` sets libx264's thread count: 0 (default)
leaves it to x264, which takes 16 slice threads at 1080p; 4 used 22 % less
CPU at 8 × 1080p50 on the lab host and kept p95 encode latency at ≤ 10 ms
([docs/hardware.md](docs/hardware.md)). NVENC ignores it.

Ingest audio follows the video: each track is queued with its source
timestamps and plays `sync_latency_ms` after the time its PTS maps to, like the
video frames, plus the part of a grain the video frames wait for the output
grid (measured on the frames shown, about 20 frames' mean). The mapping follows the earliest video frames (the minimum over
50 frames), so frames that come late (a sender's bursts, a busy decoder) use up
`sync_latency_ms` instead of moving it; it moves by at most 1 ms per window for
a drifting source and steps only when it is off by more than
max(40 ms, `sync_latency_ms` / 2) for two windows, and the queued audio steps
with it (a step above 1 s clears the audio queues instead). The 33-bit MPEG-TS
PTS wrap every 26.5 h is undone on ingest, so it is no step. A gap in the source audio's timestamps is filled with silence where it
is. At the start the gateway drops or inserts samples until the error
is within 20 ms. After that the resampler plays the audio up to 0.5 % faster or
slower, so a drifting source or a decoder that falls behind does not click. An
error beyond `av_resync_ms` (default 40, 40–1000; a timestamp jump, a long
stall, a source restart) is stepped again at once. Audio that arrives in bursts
later than `sync_latency_ms` (FFmpeg's MPEG-TS muxer does that) is held back as
late as it arrived (at most 1 s), and released slowly, and the video waits as long (up to
80 ms): a little later, in lip sync, rather than with gaps. A rise or fall of
that hold by more than `av_resync_ms` is made only when two windows of 25
grains in a row ask for it, and then at once: one late batch of audio (what a
sender's muxer kept back while its source restarted) is not held, and a hold
that is no longer needed is dropped instead of being released over minutes.
Each such re-anchor, and each step of the video mapping, logs `av_resync`
(`channel`, `essence` `video` or `audio`, `track`, `jump_ms`: + later,
− earlier) and counts in `av_resyncs_total{channel,essence}`;
`av_resync_jump_ms{channel,essence}` is the last one's size, and the channel
status has `av_resyncs` (`video`, `audio`). `audio_offset_ms` (−1000 to 1000,
+: later) moves an ingest channel's audio against its video, for a source that
is out of lip sync; egress ignores it. In the channel status,
`audio_fifo_ms` is the queued audio and `audio_drift_ppm` the first track's
resampling correction, averaged over about a minute from 10 s after the
alignment (+: the source audio runs fast against TAI). The other thresholds
are fixed (`SPECIFICATION.md` §5.4).

### A/V delays (A/V sync contract v1)

An ingest channel's `av: {"video_delay_ms": 0, "audio_delay_ms": 0}` (each 0 to 1000) stamps
that path that much later than the arrival-based stamp, so a source whose picture or sound
comes early can be lined up with the rest of a production. The video moves in whole frames of
the target rate, rounded up; the excess goes to the audio, so the A/V difference stays exact to
the sample (50p, video 30 ms: 2 frames = 40 ms, audio 10 ms). The writer keeps writing at real
time and shows older content: the video is the frame that many frames earlier, the audio is
queued that much longer. `audio_offset_ms` still adds to it.

`av` is applied live: a change does not restart the channel (it is not part of the channel's
restart signature); the changed path has one short discontinuity (a frozen or skipped frame,
some silence or a skip of audio). It comes from the channel document (POST/PUT of a channel,
`SRTGW_CHANNELS_JSON`) and from:

```
GET /api/v1/av
→ {"version": 1, "channels": [{"id": "cam1", "direction": "input", "video_delay_ms": 30, "audio_delay_ms": 0,
    "applied": {"video_frames": 2, "audio_samples": 480, "video_ms": 40, "audio_ms": 10},
    "state": "ok", "error": null}]}
PUT /api/v1/av/{id}  {"video_delay_ms": 30, "audio_delay_ms": 0}   (a missing key keeps its value)
→ 200 the entry; 404 unknown channel; 422 not 0-1000, or an egress channel
```

`{id}` is the channel id (URL-encoded). The values are saved in the channel document.
`state` is `pending` while the channel is not running. Egress channels have no delays and are
not listed. `/metrics` has `mxl_srt_gateway_av_delay_ms{channel,essence="video"|"audio"}`, the
applied delays (after rounding), and the log has `av_delay` on each change.

`codec_delay_ms` (channel status and `mxl_srt_gateway_codec_delay_ms`) is the
video codec delay, smoothed over about 20 frames: on ingest from a packet's
arrival to its decoded (and adapted) picture, on egress from a frame into the
encoder to its packet (lookahead, B-frames, NVENC's frames in flight). The
timestamps carry it, so it adds latency, not an A/V offset.

`sync_latency_ms` (default 120, at most 2000) is how far the ingest's output
lags the source's mapped time. The ingest queues that much decoded video plus
100 ms (at least 8 frames); a queued 1080p frame takes 3–5.5 MB, so 2000 ms
at 50p holds up to about 580 MB per channel.

Egress reads each output grain's video and audio `egress.read_offset_grains`
(default 2) source frames before its time, so that the writer has finished
them, and stamps each encoded audio frame with the time of its first sample.
Its timestamps follow the output grain's TAI time: a loop that falls more than
4 grains behind continues at the current grain and leaves a gap. It waits for a
source grain at most until half a grain after the output grain's tick (the
frame's send deadline; the rest is the encoder's), and for its audio at most
until the next tick, so a source that commits late cannot make it fall behind.
A source grain that is missing, invalid or not there by then repeats the last
good frame (`egress_repeated_frames_total`); only when no good grain came for
longer than the channel's `hold_ms` (default 500, as on ingest; 0: the slate at
once) is the slate sent (`egress_slate_frames_total`, which also counts the
slate while a route waits for its flow). 500 ms is long enough that a source
under load (one late or missing grain in five) never shows the slate, short
enough that a lost source shows it within half a second, and shorter than the
1 s grain history the repeated frame is copied from. Audio the open flow does
not have by its deadline is sent as silence
(`egress_audio_silent_grains_total`): repeating audio would be heard, and the
samples keep their times.
A writer that restarts (a multiviewer, a player) deletes its flow and creates
it again under the same id. The egress checks its video and audio flows on
their own, 4 times a second, and opens a flow again when its data file is gone
or has a new inode, or when MXL reports it invalid. When the head of either
has not moved for 1 s it opens both again, once per stall. Each such reopen
logs `mxl_flow_reopen` (`reason` `recreated` or `stalled`) and counts in
`mxl_flow_reopens_total{channel,reason}`, each open logs `mxl_flow_open`. Each activation
(also of the same flow) and each channel start opens the flows in a new MXL
instance, so no reader of a deleted flow is kept. While no audio flow is open
(a source restarting, no audio route) the egress encodes silence on the grain
clock, so its audio timestamps go on and the stream never stalls.
Each audio track goes to its encoder in that encoder's sample format (SMPTE
302M: 24 bit, MP2: 16 bit). A track whose encoder does not open is left out of
the TS and logs `audio_encoder_failed`. An egress channel whose document has
neither `egress.audio_tracks` nor `egress.audio_preset` keeps the channel
default, 8 stereo AAC tracks of MXL channels 1–16 (`8x-stereo-aac`); on the
lab host those 8 encoders take about 0.9 of a core in the egress loop. Set
`audio_preset` (`stereo` is one track of channels 1–2) or the tracks.

## Several callers on one egress listener (`srt.max_callers`, Livemotion)

An egress in listener mode can serve up to `srt.max_callers` callers at once
(1–64, default 1), as an SRT exchange does: each gets the same TS from the moment
it connects.

```json
{"id": "xchg", "direction": "egress",
 "srt": {"mode": "listener", "local_port": 9010, "latency_ms": 200, "max_callers": 8,
         "passphrase": "…", "accepted_streamids": ["partner-a", "partner-b"]}}
```

- One queue and sender thread per caller: the mux never waits on SRT. A caller
  that falls behind (its oldest queued chunk older than 2 × `latency_ms`, at
  least 1 s) is dropped, so a slow or frozen receiver neither holds up nor drops
  the others; a caller whose link breaks is dropped too. Either can call again.
- Passphrase, `accepted_streamids`, `peer_allow` and the attempt limiter apply to
  every caller. With `max_callers` connected, the next one is turned away
  (`srt_rejected`, reason `max_callers`).
- The raw egress starts a new caller with an IDR; the coded egress passes the
  encoder's GOP, so a new caller decodes from the next keyframe.
- `GET /api/v1/channels/:id/status`: `srt.callers` (peer, stream id, RTT,
  loss, retransmits, drops, bitrate, SRT buffer, the gateway's queue), `max_callers`,
  `callers_connected`, `callers_rejected_full`, `callers_dropped` {behind, lost}.
  The channel's `srt` figures are the callers' together (highest RTT, summed bitrate).
- Metrics `mxl_srt_gateway_srt_callers`, `…_srt_caller_*{caller="<ip>:<port>"}`
  (SPECIFICATION §9).
- Every caller costs one copy of the stream's bandwidth on the uplink. Each
  caller draws at most the stream's rate plus `overhead` % (25 by default) for
  retransmissions (1.5.1-lm.11; `max_bandwidth`, when set, instead), so a caller
  on a link that cannot take the stream does not flood the uplink.

## Caller failures and the peer URL

A caller (or rendezvous) channel that cannot connect says so at the default log
level. Its first failed attempt is logged at `warn`, and so is every attempt
whose reason differs from the one before. The same reason again is `debug`, so a
far end that stays away for hours costs one line. The lines are
`srt_connect_failed` (`error`, e.g. `Connection timeout`), `srt_resolve_failed`
(`host`) and `srt_rejected` (`reason` `passphrase`), each with
`failed_attempts`, the failed attempts in a row so far. When the link connects
after failed attempts, its `srt_connected` line (info) has `failed_attempts`
once. The next failure after a connect warns again.

The channel status (`GET /api/v1/status`, `GET /api/v1/channels/:id/status`)
has, for the main link:

| Field | Meaning |
| --- | --- |
| `connect_failures` | failed connect attempts since the channel started (also `srt_connect_failures_total`) |
| `last_failure` | the last one, `<event>: <detail>`, e.g. `srt_connect_failed: Connection timeout`; empty when none. It stays after a connect |
| `last_failure_at` | when, UTC, ISO 8601 with ms (`2026-01-31T12:00:00.250Z`) |
| `peer_url` | the `srt://` URL the far end opens, never with the passphrase |

`peer_url` is what the other side puts into ffplay, VLC, ffmpeg or
srt-live-transmit: a player for an egress channel, a sender for an ingest.

- **Listener channel:** `srt://<host>:<local_port>?mode=caller&latency=<ms>`,
  plus `&streamid=<id>` with the first of `accepted_streamids`. `<host>` is the
  channel's `local_address` when it is a specific address, else the announced
  address (`NMOS_HOST_ADDRESS`, the same as in the UI's request line).
  `SRT_PEER_URL_HOST` replaces both, for a pod IP or a NAT (`exposure=internet`)
  where the far end uses another address.
- **Caller channel:** the gateway calls out, so the far end must **listen**:
  `srt://0.0.0.0:<remote_port>?mode=listener&latency=<ms>`. The stream id is
  what the gateway sends, so the listener needs none.
- **Rendezvous channel:** `srt://<host>:<local_port>?mode=rendezvous&latency=<ms>`
  (`<host>` as for a listener);
  the far end must bind its local port to the channel's `remote_port`. The URL
  has no key for that: srt-live-transmit calls it `port`, FFmpeg has none (it
  binds the URL's port, so it works only when both ports are equal) and
  FFmpeg 8.1 refuses unknown keys; VLC has no rendezvous mode.

The announced address is the first non-loopback IPv4 when `NMOS_HOST_ADDRESS`
is not set. A channel without its port has an empty `peer_url`, and the UI
shows no URL row.

A stream id or passphrase with `&`, `#`, `%`, `+`, a space or `?` is
percent-encoded; VLC does not decode it, so keep such values to letters,
digits and `-._~` when VLC is the far end (VLC 3.0.17 or later reads the
query; VLC 3.0.24 or later can listen; CHANGELOG has the details). `latency` is in milliseconds, as libsrt and srt-live-transmit
read it. FFmpeg reads `latency` in microseconds, but SRT uses the larger of the
two sides' latencies, so the gateway's value still applies.

`GET /api/v1/channels/:id/peer-url` answers `{"peer_url", "passphrase_set"}`;
with `?secrets=1` the URL has `&passphrase=` (and `&pbkeylen=` when the key is
not AES-128), like the config export. The Channels tab shows the URL under the
request line with a Copy button and, for a channel with a passphrase, a "With
passphrase" button that fetches that.

## mxl-encoder

A second program built from the same sources (`build/mxl-encoder`, image target
`encoder-runtime`, `ghcr.io/leeo86/mxl-encoder`). It encodes once what SRT outputs send: one
video (H.264/HEVC, NVENC when available, else libx264/libx265) and up to 16 audio tracks (AAC
in ADTS, MPEG-1 Layer II, SMPTE 302M), and writes one **encoded flow** per stream: an MXL event
flow of access units (the wire format of `lm-mxl-stack` `docs/encoded-flows-contract.md` §1,
code in `src/coded/`). It reuses the egress encode path of the gateway (`src/media/encode.cpp`,
the frame sync, hold and loss picture, the adaptation, the audio encoders and 302M packing).

- **Video**: one raw v210 receiver. Frames at the document's rate whatever the source does: a
  missing grain repeats the last good frame up to `loss.hold_ms`, then `loss.then` (`hold`: the
  last frame, `black`, `slate`) with header flag bit 3 (substitute). A source whose head stands
  still for 3 grains (a paused writer) is lost too. Another raster is scaled/deinterlaced as the
  gateway does. SPS/PPS (VPS) before every IDR, an IDR exactly every `gop_seconds`.
- **Audio**: 16 raw audio receivers; `routes[i]` = output channel i+1 of a track from (receiver,
  channel). A receiver without audio gives silence with bit 3. One thread reads the receivers on
  the video's frame clock (25 fps without video) and feeds every track.
- **Timestamps**: TAI ns of the source media (the grain read, `read_offset_grains` = 2 frames
  before the output tick; the audio samples of the same time). DTS = PTS without B-frames.
- **Flow ids**: UUIDv5(UUIDv5(URL namespace, `NMOS_SEED`), `/coded/video` |
  `/coded/audio/<track id>`); the NMOS flow has the same id. A settings change replaces the
  flow (other `grain_rate` and tag) under the same id: readers see it gone and open it again,
  the first AU has the discontinuity flag. A restart with the same settings adopts the flow.

Environment (the gateway's names where they exist): `NMOS_*`, `MXL_DOMAIN_SCAN_PATH`,
`MXL_OUTPUT_DOMAIN_DIR` (`MXL_OUTPUT_DOMAIN_ID`, `MXL_HISTORY_DURATION_MS`), `STATE_DIR`,
`SHUTDOWN_TIMEOUT_S`, `WEB_PORT` (default 8130), `NMOS_PORT` (default 3282, IS-05 on +1),
`LOG_LEVEL`, and:

| Variable | Meaning |
| --- | --- |
| `ENCODER_CONFIG_JSON` | The encoder document at start. Without it, the last `PUT` (saved as `STATE_DIR/encoder.json`), else no streams. |
| `ENCODER_NAME` | The name in labels (`"<name> video"`, `"<name> audio <track id>"`); the document's `name` when unset. |
| `ENCODER` | `auto` \| `nvenc` \| `cpu`: what a document's `video.encoder: auto` uses. |
| `GPU_FLOWS` | `auto` (default) \| `off`: read the video from the flow's GPU copy when it encodes on NVENC (below). From the environment (the encoder has no settings file). |
| `NMOS_SEED` | Seed of every id. Default `<host id>-enc-<name>`. |
| `LM_HANDOVER=standby` | Start as the standby of a handover (below) when another process of this instance runs (it holds the presence lock in `STATE_DIR`, or writes any flow in the output domain); else active. |
| `ENCODER_NMOS=off` | Tests: no NMOS node. |
| `ENCODER_TEST_VIDEO_FLOW` | Tests: `<domain id>/<flow id>`, the video receiver's flow without IS-05. |
| `ENCODER_TEST_AUDIO_FLOWS` | Tests: `<domain id>/<flow id>[,…]`, audio receivers 1, 2, … without IS-05. |

The document (`GET`/`PUT /api/v1/config`; a `PUT` restarts only the streams whose settings
changed, an invalid one is a `400 {"error": …}`):

```json
{
  "name": "PGM HD",
  "video": {
    "codec": "h264", "width": 1920, "height": 1080, "rate": "50", "scan": "progressive",
    "bitrate": 15000000, "gop_seconds": 1.0, "bframes": 0, "profile": "high", "level": "4.2",
    "encoder": "auto", "preset": "veryfast", "tune": "zerolatency", "threads": 0,
    "nvenc_preset": "p4", "nvenc_tune": "ull", "loss": { "hold_ms": 500, "then": "slate" },
    "delay_ms": 0
  },
  "audio_tracks": [
    { "id": "de", "codec": "aac", "layout": "stereo", "bitrate": 192000, "language": "deu", "label": "Deutsch",
      "routes": [ { "receiver": 1, "channel": 1 }, { "receiver": 1, "channel": 2 } ], "delay_ms": 0 }
  ]
}
```

`video.delay_ms` and `audio_tracks[i].delay_ms` (0 to 1000, default 0; A/V sync contract v1)
read that stream later by as much: the video the grain that many frames earlier (rounded up to
whole frames of the video rate; the excess goes to every audio track), the audio that many
samples earlier. The AUs keep the PTS of the undelayed read, so a delayed stream carries older
content at the same output time and a mux by PTS carries the shift. A `PUT` that changes only
delays applies live, without restarting a stream (one discontinuity on that stream). A delay the
MXL history cannot hold (delay + 3 grains > `MXL_HISTORY_DURATION_MS`, default 1000: at most
940 ms at 50p) is a `422 {"error": …}`, and the document stays as it was.

`video` may be `null`. Rasters 1920x1080, 1280x720, 3840x2160; interlaced is 1080 at rate 25
or 29.97 (the frame rate: `"25"` is 1080i50, as the gateway's targets). Refused with a 400:
HEVC `main10` (the encoder feeds 8-bit 4:2:0), H.264 `baseline` with B-frames or interlaced,
a level that is not like `4.2`. Layouts: `mono`, `stereo`, `5.1` (AAC),
`mono`, `stereo` (MP2), `302m-2|4|6|8` (302M). A missing key takes the gateway's egress default.

Other routes: `GET /livez`, `GET /readyz`, the handover's under `/api/v1/handover` (below),
`GET /api/v1/status` (`handover`, `video {state, fps,
bitrate_bps, codec_hw, codec_delay_ms, substitute, flow_id, sender_id, …}`, `audio [{id, state,
flow_id, sender_id, substitute, …}]`), `GET /api/v1/info`, `GET /metrics` (`mxl_encoder_*`:
`video_state`, `video_fps`, `video_bitrate_bps`, `codec_delay_ms`, `video_frames_total`,
`video_substitute`, `video_substitute_frames_total`, `video_repeated_frames_total`,
`video_idr_total`, `audio_aus_total{track}`, `audio_bitrate_bps{track}`,
`audio_substitute{track}`, `write_errors_total{stream}`, `av_delay_ms{stream}` (`video`,
`audio:<track id>`: the applied read delay), process).

### Updates without interruption in mxl-encoder (the handover, Livemotion)

`lm-mxl-stack` moves a running encoder to another version without a missing AU
(`docs/function-handover.md` there; catalog `handover`). The new version starts next to the
running one as a **standby**: `LM_HANDOVER=standby`, the same `NMOS_SEED`, output domain and
`STATE_DIR`, a `WEB_PORT`/`NMOS_PORT` of its own. The state machine, the start-up check, the
routes under `/api/v1/handover` and the control guard are the vendored
[mxl-handover](https://github.com/livemotionch/mxl-handover) C++ header
(`third_party/mxl_handover/mxl_handover.hpp`, tag `v0.3.0`, unchanged).

- **Standby.** It opens its encoded flows (the same ones: MXL lets several writers hold a flow;
  one of another definition is not removed but refused), registers nothing in NMOS (its node
  does not start), saves nothing, answers `503` with `Retry-After: 1` to everything but a
  `GET` and the handover, and encodes nothing until it is loaded. Whether another process of
  the instance runs is decided first thing at start, before any flow is opened, by a presence
  lock: every encoder holds a shared lock on `STATE_DIR/.mxl-handover.lock` for its whole run,
  and a standby sees the running one by it (or, for a version before 1.5.1-lm.8 without the
  lock, by its writing any flow in the output domain), whatever its own document (another
  document means other flow ids). It starts active instead when no other process runs, so a
  later restart of that container does not wait for a handover.
- **Snapshot** (`POST /api/v1/handover/freeze` on the running one, under the lock of
  `PUT /api/v1/config`): `{"format": "mxl-encoder-handover", "version": 1, "document": {the
  encoder document}, "routes": [{"receiver": 0…16, "active", "domain_id", "flow_id",
  "sender_id"}]}`, the receivers' IS-05 activations. `load` refuses (`422`) a document whose
  flows exist with another definition, applies the document and the routes, and the standby
  encodes every frame and audio frame from then on without writing them (warm). It is `ready`
  once the video sent 10 frames and every track 5 audio frames to their encoders. Nothing ever
  moves in an encoder: `busy` is always false.
- **The switch at grain `at`** (output ticks of the video, 25 fps without video; `index` and
  `grain_rate` in `GET /api/v1/handover`): the running one writes the AUs of the frames below
  `at`, the new one those from `at`. An audio AU belongs to the grain its PTS falls in. Both
  sides frame the audio at multiples of the codec's frame size from the TAI epoch (AAC 1024,
  MP2 1152 samples; 302M per tick, as before), so their AUs have the same PTS and the switch is
  at a frame boundary: none twice, none missing. The new side's first frame is forced an IDR
  (with SPS/PPS; its GOP restarts there, the old one's last GOP is cut short). With B-frames the
  old side's last frame is forced a P, so nothing it writes refers to a frame it does not
  write. The new side's first AU of each flow waits until the old side committed its last one
  (it reads the flow up to the head; at most 500 ms) and continues its sequence numbers,
  without the discontinuity flag: readers see one stream, no gap, no resync, timestamps one
  frame apart throughout (`coded_flow_follow` in the log: `followed` or `timeout`).
- **After.** The old one stops; it never saved its state, removes no flow and deregisters as
  usual. `POST /api/v1/handover/register` starts the new one's NMOS node; its receivers show
  the activations from the snapshot (`subscription` and IS-05 `active`), so the stack does not
  connect them again. `abort`: the running one writes again (its first frame written is an
  IDR, after one sequence number left out, so readers resync there); a standby goes back to
  waiting for a load.

`GET /api/v1/status` has `handover` (the phase). `tests/integration/handover.sh` runs two
encoders on libmxl through a trial that is aborted and a handover and checks every encoded
flow through the switch.

### GPU copies in mxl-encoder (`GPU_FLOWS`, Livemotion)

With `GPU_FLOWS=auto` (the default) the video stream reads its flow's GPU copy
([mxl-gpu](https://github.com/livemotionch/mxl-gpu) 0.2, `libmxl-gpu.so` in the image)
instead of its host (RAM) grains when it encodes on NVENC with CUDA frames and the source
has the target's raster (no scaling, progressive). A reader of the copy on NVENC's GPU
(the CUDA device of the encoder's frames, by UUID; the same primary context) imports the
copy's memory; per output frame it

1. waits for the grain in the copy until the tick's deadline (half a frame after the tick,
   as for the host grain);
2. converts it from the slot straight into the NVENC NV12 frame (`v210ToNv12`, the kernel
   of the host path, device to device: no host read, no upload);
3. synchronizes, then `mxlGpuReaderCheckGrain`: only a checked frame is encoded.

Anything else is a miss, counted by reason: `no_copy` (no memory imported yet),
`not_ready` (no filler, stale heartbeat), `timeout`, `too_late` (the slot holds a newer
grain), `stale` (a new filler: the memory is imported again), `check_failed`,
`other_gpu`, `error`. The frame then reads the host grain as before, so a frame is never
skipped and never unchecked. The encoder holds no host demand while the copy serves;
from a miss it asks for host grains (`mxlGpuReaderWantHost`) until 2 s pass without a miss,
so a writer with `GPU_FLOWS_HOST=on-demand` (the gateway's ingest; the vision mixer, replay,
playout when they write GPU-only) writes RAM grains only then. The head and the format still
come from the host flow; its grains committed invalid are normal and not read while the copy
has the grain. A missed grain whose host grain is invalid too (the writer had not seen the
demand yet) is a lost grain: the last frame is repeated (`loss.hold_ms`), from the GPU. 50
`error` misses in a row drop the GPU read for the stream (`gpu_flow_read_failed`). A
`video.delay_ms` deeper than 16 slots asks for a deeper ring (`{"slots": N}`, delay + 6, up to 64).

Stays on host grains (with the reason): `gpu_flows_off`, `cpu_encoder` (libx264/libx265),
`no_cuda_frames`, `no_libmxl_gpu` / `no_cuda` (runtime missing), `gpu_convert_failed`,
`field_grains` (interlaced sources: two field grains per frame, woven on the CPU),
`adapt` (another raster or scan: scaled/deinterlaced on the CPU), `reader_<status>` (the
reader could not be created; tried again after 5 s).

`GET /api/v1/status` has `video.input`: `gpu_flows`, `path` (`gpu` | `host`: where the newest
grain came from), `reason` (when `host`: one above, or the newest miss), `gpu` (CUDA
ordinal), `host_wanted`, `gpu_frames`, `host_frames`, `imports`, `generation` and
`fallbacks` (by reason). `/metrics`: `mxl_encoder_video_input_gpu` (1 on the copy),
`mxl_encoder_video_input_info{path,reason,gpu_flows}`,
`mxl_encoder_video_input_frames_total{path="gpu"|"host"}`,
`mxl_encoder_video_gpu_fallbacks_total{reason}`, `mxl_encoder_video_gpu_imports_total`,
`mxl_encoder_video_gpu_host_wanted`. Logs: `gpu_flow_reader`, `gpu_flow_imported`,
`gpu_flow_want_host`, `gpu_flow_other_gpu`, `gpu_flow_import_failed`,
`gpu_flow_reader_failed`, `gpu_flow_read_failed`.

NMOS: receivers `"<name> video"` (v210) and `"<name> audio 1…16"`; per stream a source, a coded
flow (`video/H264`|`video/H265`, `audio/mpeg4-generic`|`audio/MPA`|`audio/smpte302m`, `bit_rate`
in kbit/s, and the tag `urn:x-lm:coded/v1.0` with the same JSON string as the MXL flow) and an MXL sender whose active transport params carry `mxl_domain_id` and
`mxl_flow_id`, tagged `urn:x-lm:internal: ["true"]` and `urn:x-lm:coded-stream/v1.0:
["video"]` or `["audio:<track id>"]`.

`mxl-coded-probe --domain <dir> --flow <id> [--seconds S] [--count N] [--decode] [--quiet]`
prints an encoded flow's AUs (sequence, PTS, DTS, size, flags) as JSON lines and a summary;
`--decode` decodes them with libavcodec. `tests/integration/encoder.sh` runs the encoder against
`mxl-srt-flow-writer` and checks the flows with it.

## Coded egress

An egress channel with `"egress": {"source": "coded", …}` opens no encoder: it muxes encoded
flows (written by `mxl-encoder`) into its TS. `source: "raw"` (the default) is the egress as
before.

```json
"egress": {
  "source": "coded",
  "streams": [
    { "receiver": "video" },
    { "receiver": "audio-1", "pid": 257 },
    { "receiver": "audio-2", "language": "fra", "label": "Commentaire" }
  ],
  "service_name": "CDN 2", "provider": "Livemotion", "pcr_ms": 40, "mux": "cbr", "pmt_pid": 4096, "video_pid": 256
}
```

- `streams` is the TS order. `receiver`: `video` or `audio-<n>` (n 1…16), each a coded receiver
  of the channel. PIDs default to `video_pid` for the video and `video_pid + 1 + i` for the i-th
  audio stream (0-based, in `streams` order). `language` overrides the flow tag's (ISO 639
  descriptor); `label` is accepted and shown in the status, but MPEG-TS has no standard
  descriptor for it, so it is not in the TS.
- Codecs from the flow tags: H.264 (0x1B), HEVC (0x24), AAC in ADTS (0x0F), MPEG-1 Layer II
  (0x03/0x04, FFmpeg's choice), SMPTE 302M (0x06 with registration `BSSD`).
- One reader thread per stream (its own MXL instance) puts the access units together; the mux
  writes time T once every stream that is up has passed T, or after 200 ms. PTS/DTS are the
  AUs' TAI times on the 90 kHz clock (zero 2 s before the channel started). A reader that opens
  a flow skips its history and starts at a sync point at most 300 ms old.
- CBR `muxrate`, per stream from its tag: AUs/s × ⌈(1.05 × bitrate / 8 / AUs/s + PES header)
  / 184⌉ × 188 × 8 (PES header 19 bytes video, 14 audio; AUs/s the video frame rate, AAC
  46.875, MP2 41.667, 302M 50), summed, plus PAT/PMT/SDT (22 packets/s) and a PCR packet every
  `pcr_ms`, × 1.02 (`codedMuxrate`, the channel status shows it as `muxrate`). The TS (and its
  continuity counters) start again only when the streams change (codec, raster, a stream that
  becomes known, for 1 s) or the total bitrate rises; a lower bitrate keeps the muxrate (more
  null packets). The first TS waits up to 3 s for all streams. A stream re-routed to a flow of
  another layout is dropped until then. Codecs the mux cannot carry are left out.
- A stream without an AU for 500 ms is lost (`coded_input_lost {channel, stream}`, back:
  `coded_input_back`, metric `mxl_srt_gateway_egress_coded_input_up{channel,stream}`): the TS
  and the SRT session go on with the others. A flow that is removed or replaced (encoder
  stopped, settings changed) is opened again and resumes at its next sync point (the next IDR).
- When nothing can be written for 250 ms (every input lost), the TS goes on at the muxrate:
  the last PAT, PMT and SDT again (every 100/500 ms, continuity counters carried on), PCR-only
  packets every `pcr_ms` with the PCR running on, and null packets (`coded_fill_start`,
  `fill_bytes` in the status). The first sync point afterwards starts a new TS
  (`coded_mux_rebase`: PCR from its time, every PID with the discontinuity indicator), so the
  outage is never sent as a burst.
- Status: `source` and `coded: [{receiver, state (unrouted|waiting|up|lost), flow, domain,
  codec, pid, language, label, bitrate, in_mux, aus, dropped, reopens, overruns, gaps}]` in
  `GET /api/v1/channels/:id/status`.
- NMOS: per coded channel the receivers `"<label> coded video"` (`video/H264`, `video/H265`)
  and `"<label> coded audio <n>"`, n 1…16 (`audio/mpeg4-generic`, `audio/MPA`,
  `audio/smpte302m`), MXL transport, tagged `urn:x-lm:internal`. An IS-05 activation's
  `mxl_domain_id`/`mxl_flow_id` connect them. The raw receivers stay.
- Without IS-05 (tests, tools): `POST /api/v1/channels/:id/coded-route` with
  `{"receiver": "audio-1", "domain_id": "…", "flow_id": "…", "active": true}`. Routes are kept in
  `STATE_DIR/routes.json` like the raw ones.

`tests/integration/coded_egress.sh` runs two encoders and two coded channels into
srt-live-transmit recorders and checks the TS with ffprobe/ffmpeg.

## RTMP egress (Livemotion)

An egress channel with `rtmp` publishes its coded egress to an RTMP or RTMPS server instead of
SRT (from 1.5.1-lm.9):

```json
{ "id": "youtube", "direction": "egress",
  "rtmp": { "url": "rtmp://a.rtmp.youtube.com/live2", "stream_key": "xxxx-xxxx-xxxx-xxxx" },
  "egress": { "source": "coded", "streams": [ { "receiver": "video" }, { "receiver": "audio-1" } ] } }
```

- FLV carries the video (H.264; HEVC as enhanced RTMP, which not every server takes) and one
  AAC track: the first AAC stream of `streams`; other streams stay out (`in_mux` false).
- The publish URL is `url/stream_key` (or `url` alone when it holds the key). The key is never
  logged; the channel JSON says `stream_key_set`, `?secrets=1` returns it.
- Status `rtmp`: `mode`, `server`, `connected`, `connects`, `failures`, `last_error`, `bytes`,
  `bitrate_bps`, `video`, `audio`. `srt` and `backup` are unused.

### Listeners and RTMP ingest (1.5.1-lm.12)

`rtmp.mode` is `caller` (the default, above) or `listener`. A listener waits on `local_port`
(TCP, inside `SRT_PORT_RANGE`) and needs a `stream_key`, which the peer gives as stream name;
another name is refused (the image's FFmpeg is patched for that):

```json
{ "id": "obs", "direction": "ingest",
  "rtmp": { "mode": "listener", "local_port": 9010, "stream_key": "a-long-random-key" } }
```

- An ingest listener takes one publisher: in OBS, server `rtmp://<host>:9010/live`, stream key
  the key. An ingest caller (`url`, `stream_key`) plays a server's stream. Either is decoded like
  an SRT ingest.
- An egress listener serves one player at a time at `rtmp://<host>:<port>/live/<stream_key>`.
- `peer_url` is the listener's `rtmp://<host>:<port>/live` (without the key).

## Layout

`src/` is the gateway, `web/` the Vue 3 UI embedded in the binary, `tests/`
doctest plus `tests/integration/ci.sh`, `reopen.sh`, `reconnect.sh` and `startup.sh`, `deploy/` the Kubernetes manifests and
Grafana dashboard, `docker/` the image and Compose examples.
