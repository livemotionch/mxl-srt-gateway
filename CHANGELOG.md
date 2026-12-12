# Changelog

## 1.5.1-lm.12

### Features

- **RTMP ingest.** An ingest channel with `rtmp` reads FLV over RTMP instead of MPEG-TS over SRT and decodes it like an SRT ingest (the demuxer probes the format; video, audio, frame sync and flows are the same). `rtmp.mode` `caller` (the default) plays `url/stream_key` from a server (`rtmp://` or `rtmps://`), reconnecting after 1 s doubling to 10 s; `listener` waits on `rtmp.local_port` (TCP, inside `SRT_PORT_RANGE`, never the same port as another listener) for a publisher such as OBS at `rtmp://<host>:<port>/live` with the stream key as stream name. A connection is a new stream (demuxer restarted); no data for 5 s ends it. No backup link.
- **RTMP egress listener.** An egress channel with `rtmp.mode` `listener` serves its coded egress to one player at a time at `rtmp://<host>:<port>/live/<stream_key>` (VLC, ffplay, a restreamer): a thread waits for the player and hands its connection to the muxer, which starts it at the next IDR; when the player leaves, the port listens again.
- A listener's `stream_key` is required (at most 100 characters, no `/ ? #`): FFmpeg's RTMP server only warned about another stream name, the image's FFmpeg is patched (`docker/ffmpeg-rtmp-listen-key.patch`) to refuse a publisher or player with another one (status `rtmp.last_error` "publisher refused" / "player refused"). A listener waits 30 s for a peer, then listens again; the handshake gets 10 s more. RTMPS listeners do not exist (FFmpeg's RTMP server is plain RTMP).
- Status: `rtmp` for ingest channels too, with `mode`; `peer_url` of a listener is `rtmp://<host>:<port>/live` (`SRT_PEER_URL_HOST` or the announced address), without the key. An ingest's `srt.connected` and `srt.bitrate_bps` (and their metrics) count the RTMP connection; `request` names the TCP port or server.
- Ingest: a demuxer only reads bytes of the connection it started on. A connection that began while the demuxer waited for data gave it the new stream's first bytes before it restarted, so the next demuxer missed them: harmless for MPEG-TS (it resyncs), fatal for FLV (no header, "Invalid data" until the next connection). Log `ingest_demux_ended` when a demuxer ends on an error.
- `tests/integration/rtmp_listen.sh`: an OBS-like publisher (a wrong key refused, a second publish taken), a caller ingest from an FFmpeg server, an egress listener with a refused and two accepted players (FLV H.264 + AAC, clean decode); no key in status, channel JSON or log.

## 1.5.1-lm.11

### Fixes

- **A caller of an egress listener with several callers (`srt.max_callers` > 1) draws at most the stream's rate plus `overhead` % (25 by default).** Each accepted caller gets `SRTO_MAXBW` 0 (relative to SRT's estimate of the input rate) with `SRTO_OHEADBW` `overhead`, unless `max_bandwidth` is set. SRT's default is no limit: on Livemotion's dev VM a caller on a link policed to 6 Mbit/s drew 149 Mbit/s of retransmissions from a 17 Mbit/s output, from the uplink every caller shares; with the cap about 25 Mbit/s. The other callers were not affected either way (no loss, every frame). One caller per listener (`max_callers` 1) is unchanged.

## 1.5.1-lm.10

### Features

- **An egress listener serves several callers at once (`srt.max_callers`, 1–64, default 1).** Each caller gets the same TS from the moment it connects (the raw egress makes its next frame an IDR; the coded egress passes the encoder's GOP, so a new caller decodes from the next IDR). The mux hands every TS chunk to `SrtFanout`, which copies it into one queue per caller and never waits on SRT; one sender thread per caller drains its queue. A caller whose oldest queued chunk is older than twice the SRT latency (at least 1 s; 64 MiB at most) has fallen behind and is dropped (`srt_caller_dropped`, reason `behind`); one whose link breaks or that hangs up is dropped as `lost`. The other callers go on undisturbed. While `max_callers` are connected, a further caller that passes the access checks is turned away (`srt_rejected`, reason `max_callers`). Passphrase, `accepted_streamids`, `peer_allow` and the attempt limiter apply to each caller as to the single one. It works for every egress source (raw and coded) since it sits where the TS leaves the mux; a later source (the relay of lm-mxl-stack's `docs/srt-passthrough.md`) gets it the same way. `max_callers` above 1 needs an egress in listener mode (else the channel is refused). With 1 nothing changes: one peer, a second is turned away as `second_peer`.
- Status `srt`: `max_callers`, `callers_connected`, `callers_accepted`, `callers_rejected_full`, `callers_dropped` {`behind`, `lost`} and `callers` (per caller: `peer`, `streamid`, `connected_at`, `connected_s`, `rtt_ms`, `loss`, `retrans`, `drop`, `bitrate_bps`, `buffer_ms`, `queue_ms`, `queue_bytes`, `sent_bytes`), for every egress listener (with one caller: the peer while connected). With several callers the channel's own `srt` figures are the callers' together: connected while any is, the first caller's peer, the highest RTT and buffer, the summed bitrate, and loss, retransmits and drops summed over every caller since the channel started.
- Metrics for an egress listener: `srt_callers`, `srt_max_callers`, `srt_callers_accepted_total`, `srt_callers_rejected_full_total`, `srt_callers_dropped_total{reason}` and per caller (label `caller` = `<ip>:<port>`) `srt_caller_rtt_ms`, `srt_caller_pkt_loss_total`, `srt_caller_pkt_retrans_total`, `srt_caller_pkt_drop_total`, `srt_caller_bitrate_bps`, `srt_caller_buffer_ms`, `srt_caller_queue_ms`, `srt_caller_connected_seconds`.
- Web UI: "Callers at most" for an egress listener; the Status tab lists the callers.
- `tests/integration/multi_caller.sh`: four ffmpeg callers, one killed, one frozen (SIGSTOP), a fifth turned away; the two others get every frame without a PTS gap.

### Fixes

- An egress's SRT loss, drops and buffer read the sender's counters (`pktSndLossTotal`, `pktSndDropTotal`, `msSndBuf`); they read the receiver's before, which are always 0 on a link that only sends.

## 1.5.1-lm.9

### Features

- **RTMP egress.** An egress channel with `"rtmp": {"url": "rtmp://host/app", "stream_key": "…"}` publishes its coded egress (`egress.source` `coded`) to an RTMP or RTMPS server (a CDN's ingest, YouTube, Twitch, Facebook, a restreamer) instead of sending MPEG-TS over SRT. It encodes nothing: FFmpeg's FLV muxer, which speaks RTMP and, with OpenSSL, RTMPS, carries the encoder's video (H.264, or HEVC as enhanced RTMP) and the first AAC stream of `egress.streams` (FLV has one audio track; the others stay out, `in_mux` false). The parameter sets of the IDR a connection starts at become the decoder configuration record, the ADTS header of the AAC frames the AudioSpecificConfig (the frames go raw). Each connection starts at a video sync point with timestamps from 0; a failed connect or a lost connection is retried after 1 s, doubling to 10 s; a change of the streams' codecs or rasters starts it again (after 1 s). The channel's `srt` and `backup` are not used (a backup is a second RTMP channel).
- The stream key is a secret like the SRT passphrase: never logged, `stream_key_set` in the channel's JSON, the key itself only with `?secrets=1`; `"stream_key": null` keeps it, `""` clears it; `"rtmp": null` makes the channel an SRT egress again. The URL may also hold the key (an empty `stream_key`).
- Status `protocol` (`srt`|`rtmp`) and, for an RTMP channel, `rtmp` (`server` without user info or key, `connected`, `connects`, `failures`, `last_error`, `last_error_at`, `bytes`, `bitrate_bps`, `video`, `audio`); `state` `connecting` until the server took the stream. The SRT `connected` and `bitrate_bps` (and their metrics) count the RTMP connection, `connect_failures`/`last_failure` its failures.
- `tests/integration/rtmp_egress.sh`: an encoder's H.264 and two AAC tracks to an RTMP listener (FFmpeg), checked with ffprobe (FLV, H.264 + one AAC, 25 fps, decodes), then the listener goes away and comes back (the channel reconnects).

### Changes

- The coded receivers' readers are their own unit (`src/media/coded_inputs.cpp`), shared by the TS and the FLV mux.

## 1.5.1-lm.8

### Fixes

- **`mxl-encoder`: a standby is a standby whenever another process of the instance runs, not only when that one writes the flow ids the standby computes.** Until now the start-up check looked at one fixed flow (the video, else the first track) computed from the standby's own document: a standby whose document differed from the running one's (other tracks, no video) found nobody writing it, started active, registered the same NMOS node and, stopped by the orchestrator's undo, removed the running process's output domain (seen with the multiviewer on Livemotion's dev VM). The encoder now takes a presence lock first thing at start, before any flow is opened, and holds it for the whole run: a shared lock on `STATE_DIR/.mxl-handover.lock` (the instance's volume, shared by both versions). `LM_HANDOVER=standby` starts a standby when another process holds it, or (1.5.1-lm.7, without the lock) writes any flow in the output domain; else active. The vendored [mxl-handover](https://github.com/livemotionch/mxl-handover) C++ header is `v0.3.0` (`Handover::start`, `Presence`; `third_party/mxl_handover/`, unchanged).
- `tests/integration/handover.sh`: a standby with another document (other flow ids), in the same output domain and in one nobody writes (the lock alone), starts as a standby, refuses control and, stopped, leaves the running one's flows and output domain alone while it goes on writing. With B-frames the check of every frame's PTS leaves out the capture's last AUs (a P whose B-frames came after the capture ended).

## 1.5.1-lm.7

### Features

- **`mxl-encoder`: updates without interruption (the handover of Livemotion's stack, `docs/function-handover.md` there).** A new version started with `LM_HANDOVER=standby` next to the running one (the same `NMOS_SEED`, output domain and `STATE_DIR`, ports of its own) opens the same encoded flows, writes, registers and saves nothing, refuses control (`503`, `Retry-After: 1`) and encodes nothing until it is loaded. `POST /api/v1/handover/freeze` on the running one answers its snapshot (the document and the receivers' IS-05 activations, sender ids included); `load` applies it in the standby (`422` when a flow exists with another definition), which then encodes without writing (warm, `ready` after 10 video and 5 audio frames per track). At grain `at` the old one writes the AUs of the frames below `at`, the new one those from `at`; `register` starts the new one's NMOS node with its receivers showing the activations, so the stack does not connect them again. `abort` undoes either side. The state machine, routes and control guard are the vendored [mxl-handover](https://github.com/livemotionch/mxl-handover) C++ header `v0.2.0` (`third_party/mxl_handover/`, unchanged).
- The switch is one stream for every reader: the new side's first frame is forced an IDR with its parameter sets (the old side's last GOP is cut short; with B-frames the old side's last frame is forced a P); an audio AU belongs to the grain its PTS falls in; each flow's first new AU waits until the old side committed its last one (it reads the flow to its head, 500 ms at most; log `coded_flow_follow`) and continues its sequence numbers without the discontinuity flag. Readers (SRT outputs, the recorder) see no gap, no resync, no discontinuity, timestamps one frame apart throughout.
- `GET /api/v1/status` has `handover` (the phase).
- `tests/integration/handover.sh` (and CI): two encoders on libmxl, a trial that is aborted, then a handover at 720p50 with H.264, AAC, MP2 and 302M; every AU of every flow is read through the switch and checked (sequence numbers, PTS steps, an IDR at the switch, decoding, FFmpeg with `-err_detect explode` on the dumps, a moving bar one step per frame, the decoded AAC and MP2 against the written sines). `mxl-srt-flow-writer` writes that source with `tone`.

### Changes

- **The audio is framed at multiples of the codec's frame size from the TAI epoch** (AAC 1024, MP2 1152 samples; 302M per tick as before): at start, and when the queue starts again after skipped ticks, up to one frame of samples is left out so the first frame starts on such a sample. Two encoders of the same audio therefore cut the same frames (the handover's switch at a frame boundary). The AUs' PTS stay those of their first sample.

## 1.5.1-lm.6

### Features

- **`mxl-encoder` reads the video from the flow's GPU copy (`GPU_FLOWS`, default `auto`).** When the video encodes on NVENC with CUDA frames at the source's raster, each grain is converted from the copy's slot (mxl-gpu 0.2, on NVENC's GPU by UUID) straight into the NVENC NV12 frame: no host read and no upload. The rules of lm-mxl-stack's preview reader: wait for the grain only until the tick's deadline, convert, synchronize, `mxlGpuReaderCheckGrain`, encode only a checked frame; any miss (`no_copy`, `not_ready`, `timeout`, `too_late`, `stale`, `check_failed`, `other_gpu`, `error`) reads the host grain for that frame, and `stale` imports the memory again. The encoder holds no host demand while the copy serves and asks for host grains (`mxlGpuReaderWantHost`) only from a miss until 2 s without one, so sources with `GPU_FLOWS_HOST=on-demand` stay GPU-only while only encoders read them. Interlaced sources (field grains) and scaled sources stay on host grains. `GPU_FLOWS=off`, a CPU encoder, or no libmxl-gpu/CUDA: as 1.5.1-lm.5 (README, "GPU copies in mxl-encoder").
- `GET /api/v1/status` `video.input` (`path` gpu|host, `reason`, `gpu`, `host_wanted`, `gpu_frames`, `host_frames`, `imports`, `generation`, `fallbacks` by reason); metrics `mxl_encoder_video_input_gpu`, `mxl_encoder_video_input_info{path,reason,gpu_flows}`, `mxl_encoder_video_input_frames_total{path}`, `mxl_encoder_video_gpu_fallbacks_total{reason}`, `mxl_encoder_video_gpu_imports_total`, `mxl_encoder_video_gpu_host_wanted`.
- The gateway itself is unchanged; it is released with the encoder under the same version.

## 1.5.1-lm.5

The gateway follows the settings ownership model of Livemotion's stack: it stores the settings it owns, and its export and import carry only those.

### Changes

- **The gateway keeps its own settings.** Without `SRTGW_CONFIG_FILE`, `DECODER`, `ENCODER`, `GPU_FLOWS`, `GPU_FLOWS_HOST` and `LOG_LEVEL` (the settings it owns: its own choices, not fixed by the host) are stored in `STATE_DIR/settings.json`, written atomically (temporary file, fsync, rename). Until now they were only in memory without a config file, so the restart meant to apply a `DECODER`/`ENCODER`/`GPU_FLOWS`/`GPU_FLOWS_HOST` change reset them to the default. `GPU_FLOWS` and `GPU_FLOWS_HOST` (1.5.1-lm.4, `x-store: function` in the stack's catalog) are owned settings like `DECODER`. At start the file is read under the environment: a key the environment sets wins, shows as `origin: env`, and is never written. The file has no channels.
- **`PUT /api/v1/config`** stores the given owned settings; `null` resets one (it leaves the file). Without a config file a key that is not owned (host addresses, ports, NMOS identity, MXL domain, `STATE_DIR`, history, shutdown, `WIDGET_FRAME_ANCESTORS`, `SRT_PEER_URL_HOST`) is now a 400 with `fields: {KEY: why}` instead of a value kept in memory until the next restart. A key the environment sets is a 400 too (it used to be accepted and ignored). `GET /api/v1/config` adds `owned` and `settings_file`; `GET /api/v1/info` adds `settings_file`.
- **The audio matrices are the gateway's state.** A matrix set through `PUT /api/v1/channels/:id/matrix` (ingest `audio_outputs`, egress `egress.audio_tracks`) is stored by channel id in `STATE_DIR/channel-state.json` and comes back when a channel with that id is created (the stack's channels after a restart; they used to come back with the default matrix). A channel document that sets the audio itself replaces it, `DELETE` of the channel drops it. A state volume that cannot be written logs `channel_state_not_saved`; the matrix still applies.
- **`GET /api/v1/config/export`** holds only what the gateway owns: `{"format": "mxl-srt-gateway", "version": 2, "settings": {the stored owned settings}, "channel_state": {id: audio}}`. No channels, no secrets (`?secrets=1` is ignored), no host or environment values (addresses, ports, NMOS seed, MXL domain ids and directories, `WEB_PORT`, ...). `?format=env` lists the stored owned settings.
- **`POST /api/v1/config/import`** applies only those settings (a missing one is reset, one the environment sets here is skipped) and the audio of the channels it names, never the channel list, a passphrase or a host setting. Loading a production in the stack therefore no longer replaces the channels behind the orchestrator's back, nor applies another host's addresses and ids. Its own export imports as a no-op; `restart_required` only when `DECODER`, `ENCODER`, `GPU_FLOWS` or `GPU_FLOWS_HOST` changed. What it skips is listed in `warnings` (and logged as `config_import_warning`). Exports of 1.5.1-lm.1 to lm.4 (every setting, `origin`, `channels`) still import without error: the owned settings their gateway had stored (`origin: file`, and not the default value: lm.3 and lm.4 marked everything an import carried as `file`) are taken, the channels and the host and environment settings are skipped with a warning. `KEY=value` imports work the same way.
- The passphrase carry-over of lm.3's (and lm.4's) import (`ChannelOverlay`, the "had a passphrase and is not in the import" warning) is gone with the channels in the import. `POST`/`PUT` of a channel keep their passphrase rules: `"passphrase": null` or no passphrase keeps it, `""` clears it.
- **`SRTGW_CONFIG_FILE` (standalone)** works as before: the one file holds every setting that was set, the channels with their passphrases and now `channel_state`, written on every change; `PUT /api/v1/config` takes every setting that the environment does not set. It replaces `settings.json` and `channel-state.json` (nothing is written to `STATE_DIR` for the configuration). **Changed for standalone use:** the export no longer carries the channels or their passphrases, and an import no longer replaces the channels or the host settings: back up and move the config file itself. The UI's "Download with passphrases" is gone.
- **The environment wins and is not stored.** A key the environment sets is never written: a value stored before the environment set it is read but not used (`origin: env`), and it is dropped from `settings.json` the next time the file is written (the next `PUT /api/v1/config` or import). `PUT` refuses such a key, with a value or `null`.
- `PUT /api/v1/config` refuses an unknown key (e.g. `FOO`, or `decoder` in lower case) with a 400 and its reason in `fields`, like the other refused keys; nothing of a refused `PUT` applies.
- A stored value this version does not take (`{"DECODER": "vaapi"}` after a rollback from a newer version, `{"LOG_LEVEL": 3}` from a hand edit) is skipped at start with `settings_file_value_ignored` and the default applies; an unreadable `settings.json` logs `settings_file_unreadable` and the defaults apply. The gateway starts either way (it no longer exits 78 in a loop). `channel-state.json` likewise: an entry without audio or one that does not apply is skipped and dropped (`channel_state_entry_ignored`), an unreadable file logs `channel_state_unreadable`.
- At start, a channel in `SRTGW_CHANNELS_JSON` whose document sets the audio itself drops its stored matrix (`channel_state_replaced_by_document`), as a `PUT` of such a document does. Entries dropped at start are written to `channel-state.json` at once (`channel_state_rewritten`), so a later restart does not bring them back.
- An import of this version's export replaces the channel state as a whole: a channel whose matrix is not in the import goes back, live, to the audio of its own document (or the defaults), and entries of channels that are gone are dropped. Each entry applies on its own: one that does not apply is skipped with a warning (that channel's matrix is dropped and it goes back to its own audio) and the rest of the import applies. Only an import with a `channel_state` object replaces the state; a document with `settings` only leaves the matrices as they are, with a warning. A setting value the import cannot take is skipped with a warning and the current value stays (an import of an older export or `KEY=value` lines leaves the channel state as it is).
- Files are written before the change is committed (with `SRTGW_CONFIG_FILE`, a change that cannot be written is a 400 and not applied), and the directory is fsynced after the rename.
- Web UI: the owned settings are editable without a config file, and the Settings tab says where they are stored; the export and import texts describe the new content; a refused setting shows its reason.

## 1.5.1-lm.4

### Features

- **GPU copies of the ingest video (`GPU_FLOWS`, default `auto`).** With NVDEC an ingest is a GPU-only source: the decoded picture is converted to v210 on the GPU (the existing kernels, the same bytes) and written into its video flow's GPU copy ([mxl-gpu](https://github.com/livemotionch/mxl-gpu) 0.2, as the copy's native writer), without a download. The host (RAM) grains follow `GPU_FLOWS_HOST`: `on-demand` (default) downloads a grain only while a core MXL reader reads the flow or a GPU reader that fell back asks for it, and commits the others `MXL_GRAIN_FLAG_INVALID` (a reader that starts gets one invalid grain); `always` writes every grain. The copy has 16 slots from the start and grows when a reader asks for more. `GPU_FLOWS=off`, CPU decoding, or no libmxl-gpu/CUDA: as 1.5.1-lm.3. On lm-ob1-io1 one 1080p50 H.264 ingest takes 8.8 % of a core instead of 17.4 % and no longer downloads 276 MB/s (2160p50: 16.2 % instead of 36.4 %, 1.1 GB/s); with a GPU reader the agent's upload of the same amount goes away too (README, "GPU copies").
- Channel status `gpu_flow` (state, reason, slots, generation, grains, host grains written and skipped, convert/copy/host times), metrics `gpu_flow_active`, `gpu_flow_grains_total`, `gpu_flow_host_grains_total{written}`, `gpu_flow_slots`, `gpu_flow_grows_total`, `gpu_flow_ms{step}`, logs `gpu_flow_filling`, `gpu_flow_host`, `gpu_flow_grown`, `gpu_flow_failed`; the Channels tab shows the copy, the Settings tab the two settings.
- The image builds libmxl-gpu `v0.2.0` and carries `libmxl-gpu.so`; the gateway loads it at run time (builds without it keep `GPU_FLOWS` off). `mxl-srt-grain-hash` (in the image) prints a hash per grain, to compare two flows of the same source.

## 1.5.1-lm.3

### Fixes

- `POST /api/v1/config/import` with a JSON document that has `channels` crashed the gateway (segfault, no log line), also with its own `GET /api/v1/config/export` unchanged; the stack imports every function's export when it loads a production. `ConfigStore::importJson` looped over `json::field(root, "channels")->get<picojson::array>()`, an array inside a temporary `std::optional` that is destroyed before a range-for's first step (C++20), so it read freed memory while it matched passphrases to the channels. The channels are now held by value for the whole import (`json::fieldValue`).
- A key that is present but `null` was read through an empty `std::optional` (undefined behaviour, possibly a crash): `srt`, `backup`, `backup.endpoint`, `program`, `target` and `egress` in a channel document (import, `POST /api/v1/channels`, `PUT /api/v1/channels/:id`), `channels` in an import, `audio_outputs`, `egress` and `audio_tracks` in `PUT /api/v1/channels/:id/matrix`, and `video`/`audio` in the saved routes. Such a `null` now reads as an empty object (the channel's own values stay), and in the matrix `PUT` as no value. Other `null`s keep their meaning (e.g. `"audio_outputs": null` in a channel document still clears the outputs).
- `"passphrase": null` (SRT and backup endpoint) keeps the passphrase, like a missing one, on `POST`/`PUT` of a channel as on an import; `""` clears it.
- `PUT /api/v1/config`: a `null` value puts that setting back to its default (or the environment's value), with its other name (`NMOS_HOST_ADDRESS`/`SRTGW_PUBLIC_IP`, `MXL_HISTORY_DURATION_MS`/`SRTGW_HISTORY_DURATION_NS`). Until now it was saved as an empty string, which most settings rejected. In an import, a `null` setting is the default as well. The values derived from a reset setting are derived again (`NMOS_QUERY_ADDRESS`/`NMOS_QUERY_PORT` from the registry, `NMOS_SEED` and the output domain from `HOST_ID`, `MXL_OUTPUT_DOMAIN_DIR` from `MXL_DOMAIN_SCAN_PATH`), unless they are set themselves.
- The config file the gateway writes (`SRTGW_CONFIG_FILE`) holds only the settings that came from it or were saved or imported: no defaults, no derived values, no environment values. A setting reset with `null` stays reset after a restart. The export still lists every effective value. A file written by an earlier version holds every value, so its derived values stay set until they are reset themselves.
- `"srt": null` in a new egress channel is no `srt` (a caller, as without it; it became a listener on port 0), and `PUT /api/v1/channels/:id` with `"id": null` updates that channel (it made a new `chN`).
- An import replaces the settings and the channels: every channel is built from its document and the defaults, as a new one. Only the passphrases carry over, from the channel with the same id, when the document has none (an export without `?secrets=1` never has). They are now put back before the import is validated, so a channel with `exposure: "internet"` imports from the gateway's own export (it failed with "internet exposure requires a passphrase"). The answer has `warnings` when a channel that had a passphrase is not in the import (its id changed or it was left out): that passphrase is gone. Also logged as `config_import_warning`.
- `SRT_PEER_URL_HOST` was missing from `GET /api/v1/config/export` (JSON and `format=env`): an export → import dropped it, and so did the config file the gateway writes. It is exported now.
- An import flags `restart_required` only when a setting that needs a restart changed, not on every import: importing the same config again is a no-op, and channel changes apply live as before (only changed channels restart, new ones start, removed ones stop). `PUT /api/v1/config` uses the same rule (an environment-pinned setting no longer flags a restart). An imported `LOG_LEVEL` applies at once, as on `PUT /api/v1/config`, and both now apply the level the gateway took (the environment's when it sets one, lower case): `LOG_LEVEL=DEBUG` in an env import used to be stored as `DEBUG`. `SRT_PEER_URL_HOST` and `WIDGET_FRAME_ANCESTORS` are read on every use, so they apply at once and no longer flag a restart either (API and UI; without a config file the UI lets you change them, like `LOG_LEVEL`).

## 1.5.1-lm.2

### Features

- A/V sync contract v1 (Livemotion's stack). Ingest channels: `av: {"video_delay_ms", "audio_delay_ms"}` (0–1000 each) stamps that path later; the video moves in whole frames (rounded up), the excess goes to the audio. `GET /api/v1/av` and `PUT /api/v1/av/{id}` apply it live, and a change of `av` in the channel document no longer restarts the channel. Metric `mxl_srt_gateway_av_delay_ms{channel,essence}` (README, "A/V delays").
- `mxl-encoder`: `video.delay_ms` and `audio_tracks[i].delay_ms` read that stream later at the same output PTS; a `PUT` that changes only delays applies live; a delay deeper than the MXL history is a 422. Metric `mxl_encoder_av_delay_ms{stream}`.

## 1.5.1-lm.1

### Features

- MXL `main` at `ce5ac2b` (event flows) instead of `release/v1.1`. Nothing changes for the gateway's own flows.
- Encoded flows over MXL event flows (`src/coded/`): writer (header + fragments, sequence numbers, flags, `grain_rate` from bitrate and AU rate, stable flow ids, tags) and reader (reassembly, resync at the next sync point after a start, an overrun, a sequence gap, a broken fragment chain or a bad header).
- `mxl-encoder`, a second program and image (`docker build --target encoder-runtime`): encodes one video and up to 16 audio tracks once into encoded flows, with NMOS coded senders, an HTTP API and `mxl_encoder_*` metrics (README, "mxl-encoder"). `mxl-coded-probe` reads encoded flows. Tested with `tests/integration/encoder.sh`.
- Coded egress: `egress.source: "coded"` and `egress.streams` mux encoded flows into the TS without any encoder, with coded NMOS receivers, `POST /api/v1/channels/:id/coded-route`, per-stream status and `mxl_srt_gateway_egress_coded_input_up` (README, "Coded egress"). Tested with `tests/integration/coded_egress.sh`.
- The egress encoder setup moved to `src/media/encode.cpp`, shared with `mxl-encoder`; the gateway's egress encodes as before.

## 1.5.1

### Features

- `SRT_PEER_URL_HOST` (default empty): the host name or IP in the channels' `peer_url` (status, the UI's copyable line and `GET /api/v1/channels/:id/peer-url`) instead of `local_address` and the announced address. In a pod the announced address is the pod IP, which nobody outside the cluster can reach; set this to the node's or an edge's address. A caller channel's URL (`srt://0.0.0.0:…?mode=listener`) does not change. Nothing else uses it (NMOS, IS-05 and the request line keep `NMOS_HOST_ADDRESS`).

## 1.5.0

### Features

- A caller channel whose far end is not there is now visible at the default log level. Until 1.4.7 a caller's failed connect attempts (`srt_connect_failed`, e.g. `Connection timeout`) were logged only at `debug`, so a caller that never connected was silent at `info` and needed `LOG_LEVEL=debug` to see why. Now:
  - the first failed attempt after a start or a connect is logged at `warn`, and so is each attempt whose reason differs from the last one (`srt_connect_failed` with `error`, `srt_resolve_failed` with `host`, `srt_rejected` with `reason` `passphrase`); the same reason again stays at `debug`. `failed_attempts` is the number of failed attempts in a row;
  - the recovery is logged once: the `srt_connected` line after failed attempts has `failed_attempts`;
  - the channel status has `connect_failures` (failed attempts since the channel started), `last_failure` (`<event>: <detail>`, e.g. `srt_connect_failed: Connection timeout`) and `last_failure_at` (UTC, ISO 8601), for the main link, and the Channels tab shows them;
  - `/metrics` has `mxl_srt_gateway_srt_connect_failures_total{channel}`.
- Each channel has a copyable `srt://` URL for its far end: `peer_url` in the channel status and a line with a Copy button in the Channels tab. For a listener channel it is what a player (egress) or a sender (ingest) calls: `srt://<host>:<port>?mode=caller&latency=<ms>[&streamid=<first accepted id>]`. For a caller channel the far end must listen: `srt://0.0.0.0:<remote_port>?mode=listener&latency=<ms>`. For a rendezvous channel: `srt://<host>:<local_port>?mode=rendezvous&latency=<ms>`, and the far end binds the channel's `remote_port` (no URL key for that works in every player). A channel without its port has no URL. The host is the listener's `local_address` when it is a specific address, else the announced address (`NMOS_HOST_ADDRESS`, or the first non-loopback IPv4). The status never has the passphrase. A channel with a passphrase has a "With passphrase" button in the UI, which reads `GET /api/v1/channels/:id/peer-url?secrets=1` (the URL with `passphrase=`, and `pbkeylen=` when the key is not AES-128), the same opt-in as `GET /api/v1/config/export?secrets=1`. Tested with `tests/integration/caller_diag.sh`.

### Players and the peer URL

Which query parameters of the peer URL each player reads (checked in the players' sources, not all of it tested here):

- **VLC 3.0.0–3.0.16:** reads no query parameters; set `--latency`, `--passphrase` and `--key-length` as options instead. Caller only.
- **VLC 3.0.17–3.0.23:** reads `latency` (ms), `passphrase`, `streamid`, `mode`, `key-length` (not `pbkeylen`; a receiver takes the key length from the sender, so that does no harm). Caller only, so it opens a listener channel's URL but cannot be the far end of a caller channel.
- **VLC 3.0.24 and 4.0 (development):** as 3.0.17, plus listener mode with `?mode=listener`, so it can also be the far end of a caller channel.
- **VLC, every version:** query values are not percent-decoded. A stream id or passphrase with `&`, `#`, `%`, `+`, a space or `?` does not work in VLC.
- **FFmpeg / ffplay:** `mode`, `passphrase`, `pbkeylen` and `streamid` (since 4.1). `latency` is in **microseconds**, so `latency=120` asks for 0.12 ms; SRT uses the larger latency of the two sides, so the gateway's value still applies. Percent-decoded values since 7.0 (before that only `+` was a space). Since 8.1 an unknown parameter is an error; the peer URL has only parameters FFmpeg knows.
- **srt-live-transmit:** every SRT option by its name (`latency` in ms, `passphrase`, `pbkeylen`, `streamid`, `mode`); values are percent-decoded since libsrt 1.5.4.

Tested in `tests/integration/caller_diag.sh` with srt-live-transmit 1.5.3 (as the listener of a caller channel and as the player of a listener channel, both with the passphrase URL) and ffprobe 6.1 (the listener channel's URL).

## 1.4.7

### Fixes

- An ingest ran out of memory 26.5 h after its source started (platform: `test-all-srt` OOMKilled at its 4 GiB limit, flat at about 196 MiB until the last minute). The MPEG-TS PTS is 33 bits at 90 kHz and wraps to 0 after 2^33 / 90 000 s = 26.51 h. FFmpeg's demuxer undoes that only for a stream that started more than 60 s into the range; a source that starts at 0, such as the gateway's own egress, wrapped as is. The ingest's PTS mapping then stepped by 26.5 h (`av_resync` video `jump_ms` 95443718), and the audio writer put that step as silence before each audio queue: 4.6 × 10⁹ samples, about 18 GB per channel. Now:
  - the ingest undoes the wrap on every packet's PTS and DTS (a value more than half the range below the last one has wrapped), so the wrap is no step at all;
  - a video mapping step above 1 s clears the audio queues instead of shifting them (a source restart or a timestamp jump); up to 1 s they move with the video as before;
  - the audio aligner holds at most 1 s, however late the audio is stamped.
  Measured with `tests/integration/pts_wrap.sh` (720p25 x264 + AAC over SRT into one ingest): a source that starts 4 s before the wrap ran in 1.4.6 and runs now (peak RSS 152 MiB, no step); a source that starts at 0 and jumps to 4 s before the wrap in the same connection killed 1.4.6 at the wrap (`jump_ms` 95443671, killed at the 3 GiB test limit) and runs now (peak 162 MiB, grains and audio written after the wrap).
- The Compose and Kubernetes examples use the `1.4.7` image.

## 1.4.6

### Fixes

- An ingest played its audio up to half a grain early or late against its video, for good: −4.6…−5.1 ms on the platform's loop (x264 + AAC 15 Mbit/s, SRT latency 120, sync latency 120; audio index shift 475.0–475.4 ms, video 480; 72 of 200 analyzer events at the warn limit). It lined each audio queue up at its mapped time + `sync_latency_ms` + half a grain, "like the frame the synchroniser shows". But the synchroniser shows a frame on the first output grain at or after its mapped time + `sync_latency_ms`, so the frame waits a fixed part of a grain: the phase of the PTS mapping (which follows the earliest frames) against the grain grid, anywhere from 0 to a grain and the same for as long as the mapping holds. The audio now waits that phase, measured on each newly shown frame (`VideoPhase`, smoothed over about 20 frames, a change beyond 5 ms taken at once). It was not the AAC encoder delay (FFmpeg's encoder and decoder carry its 1024 samples of priming in the timestamps) nor the aligner's margin. Measured with `tests/integration/avsync.sh` (MXL writer → egress H.264 + AAC → SRT → ingest, AV offset of the ingest's MXL output): 720p25 loop 1.4.5 +6.1…+8.2 ms (phase 12.5–13 ms, so +20 − 13), now +0.4…+1.1 ms; 720p50 loop 1.4.5 +6.2…+6.7 ms, now +0.6…+0.8 ms; with only the egress or only the ingest at 50p 1.4.5 −3.5…−4.6 ms, now +0.5…+1.0 ms.

- An egress whose MXL source missed a grain (not written, written invalid, or committed after the egress's wait) sent its slate for that output frame, so a source under load put slate frames between real ones (platform: an AV-sync analyzer behind SRT lost about 3 of 4 events, slates inside its flash and QR windows). It waited up to 40 ms for the sync group and 40 ms per field grain, more than a 50p frame, so a source that committed late could also make it fall more than 4 grains behind and skip output grains. Now:
  - a missing, invalid or late source grain repeats the last good frame; the slate is sent only when no good grain came for longer than the channel's `hold_ms` (default 500 ms, as on ingest; 0 keeps the old behaviour). 500 ms rides out a source that misses one grain in five, shows a real loss within half a second, and is shorter than the 1 s grain history the repeated frame is copied from (it is copied once, when the first grain after it fails);
  - the waits end at the frame's send deadline, half a grain after its tick (the audio at the next tick), so a late source costs a repeat, never a skipped grain.
  - Audio was and stays silence for samples the open flow does not have in time (repeating audio would be heard); it is now counted.
  Measured with `tests/integration/egress_gaps.sh` (720p25 MXL writer, 20 % of its video grains skipped, invalid or 120 ms late; egress H.264 + AAC → SRT → ingest; 42 s, AV marks of 3 white frames and a tone every 5 s): 1.4.5 9 marks, 0 whole, 198 slate frames at the ingest; now 8 of 8 whole, 0 slate frames, 200 repeated frames, AV +7…+8 ms. With the egress at 1080p50 (veryfast): 1.4.5 1 of 10 whole, 192 slate frames; now 8 of 8, 0. With 60 % bad grains: 1.4.5 0 of 8 whole, 523 slate frames; now no slate frame (5 of 7 marks whole; the others the source itself lengthened). No output grain was skipped on the lab host in either version (25.2 and 50.5 frames/s), so the fall-behind itself was not reproduced here.

- A gateway with two or more egress channels did not stop on SIGTERM: it hung until Kubernetes killed it after the grace period (30 s in the examples; on the lab host still running after 90 s, also in 1.4.5). The channels were stopped one after another while holding the channel manager's lock, and an egress asks `route()`, which takes that lock, on every grain: the second egress blocked there while the first was being stopped, and was never told to stop. The channels are now taken out under the lock and stopped outside it, all asked at once so they end in parallel; a channel removed or changed at run time is stopped outside the lock too (the same deadlock could hit an egress there). Also in the stop path:
  - `interruptSrt()` releases the listeners' epolls; a listener waiting in `acceptOne` then polled the released epoll again and again (about 20 000 "EID INVALID" lines) until its channel was stopped. It now gives up on any epoll error but the timeout;
  - the reconnect backoff of egress and ingest links (up to 10 s) slept through a stop; it now wakes within 20 ms;
  - a caller's `srt_connect` blocked for the connect timeout (3 s) when its far end was not there; it now connects without blocking and gives up on a stop. A wrong passphrase on a caller is now logged as `srt_rejected` with `reason` `passphrase` (from SRT's reject reason; 1.4.5 logged only `srt_connect_failed`, "connection rejected");
  - after a complete shutdown the process ends without the exit-time destructors: with Ubuntu's libsrt 1.5.3 (gnutls, as in CI) SRT's own static teardown crashed, so a SIGTERM exited 139 instead of 143 once any SRT channel had run (the image's SRT 1.5.4 exited 143). `srt_cleanup()` now runs explicitly at the end of the shutdown.
  Measured with `tests/integration/stop.sh` (3 egress and 3 ingest channels: connected, an idle listener, callers backing off; SIGTERM after 3, 9 and 16 s): 1.4.5 still running 5 s after the SIGTERM in the first round; now exit 143 in 0.3–0.4 s each round, at most 2 "EID INVALID" lines (a wait in flight when its epoll went).

### Added

- `tests/integration/avsync.sh` also checks the loop's own AV offset (within 2 ms of 0) and a 720p50 loop; `mxl-srt-flow-writer` writes 720p50 with `SRTGW_WRITER_RATE=50`.
- Metrics `mxl_srt_gateway_egress_repeated_frames_total{channel}`, `mxl_srt_gateway_egress_slate_frames_total{channel}` (slate sent while routed) and `mxl_srt_gateway_egress_audio_silent_grains_total{channel}`; the channel status has `repeated_frames`, `slate_frames` and `audio_silent_grains`. The egress form in the UI has `hold_ms` ("Repeat the last frame for ms").
- `tests/integration/egress_gaps.sh` (in CI). `mxl-srt-flow-writer … marks [miss-percent] [late-ms]` skips, invalidates or delays that share of its video grains; its marks are now 3 white frames. `mxl-srt-avsync-check … [run-frames]` checks each mark's white run and counts the slate frames around it.
- `tests/integration/stop.sh` (in CI).

### Notes for the platform

- After the update the loop's AV offset should read about 0 ms (within about 1 ms) instead of −5 ms; a channel with an `audio_offset_ms` set to correct that should have it set back to 0.
- An egress with a source that misses grains now shows repeated frames instead of slate frames: watch `egress_repeated_frames_total`; `egress_slate_frames_total` rises only on a real loss (over `hold_ms`), or while a route waits for its flow.
- The Compose and Kubernetes examples use the `1.4.6` image.

## 1.4.5

### Fixes

- After the source of an egress → SRT → ingest loop restarted (an MXL generator whose flows were re-created, timestamps going on on TAI), the ingest played its audio about 1.8 s behind the video, and that error shrank by only about 60 ms a minute (platform: `audio_index_shift` 2362 ms against 476 ms before, video 560 against 480; back after about 35 minutes). Causes:
  - ingest: the audio aligner holds the audio as late as the latest audio of a 25-grain window arrived, so that a sender's bursts play late rather than with gaps, and releases that hold by at most 0.5 ms per window (0.1 % at 50p, the slew rate seen). One late batch was enough to raise the hold to 1.2–1.8 s, and the aligner then steered the audio to it (the video waits at most 80 ms of it: the 560 ms). Now a rise or a fall of the hold by more than `av_resync_ms` is made only when two windows in a row ask for it, then at once: one late batch is not held, and a hold no longer needed is dropped at once instead of over minutes;
  - ingest: an audio error up to 100 ms was slewed at 0.5 % (up to 20 s); the step threshold is now the channel's `av_resync_ms` (default 40 ms, 40–1000), so an error beyond it (a restart left the queue 93 ms short in the lab) is stepped at once and only drift is slewed;
  - egress: while its audio flow was not open (the source restarting, about 1.5 s), it sent no audio at all. FFmpeg's interleaver then held the video back (the SRT stream stopped), and the TS muxer kept the last audio packet until the audio came back, so that audio arrived that much late — the batch above. The egress now encodes silence while no audio flow is open, as the specification says, so its audio timestamps go on and the stream does not stall.
  Measured with `tests/integration/avsync.sh` (720p25, H.264 + AAC, CPU codecs, the MXL writer behind the egress stopped for 1.5 s and started again; AV offset of the ingest's MXL output): 1.4.4 +6 ms before, then +1165, +1190, +1215, +1240 ms at 6, 11, 16 and 21 s after the restart (still rising toward the hold; in a container run of the 1.4.4 image the audio queue went from 180 ms to 1530 ms and stayed there); now +6 ms before and +5.9, +5.3, +7.1, +5.9 ms from 2.5 s after. Each fix alone also passes: the ingest fix with the 1.4.4 egress one resync (`jump_ms` −102) and +9.0 ms at 5.9 s; the egress fix with the 1.4.4 ingest +6.3 ms at 4.8 s. An ffmpeg sender restarted with a new PTS base was and stays within the about ±40 ms its own offset varies by from one connection to the next.

### Added

- Ingest channel setting `av_resync_ms` (default 40, 40–1000), also in the UI ("Resync audio beyond ms").
- Log line `av_resync` (warn; `channel`, `essence` `video` or `audio`, `track`, `jump_ms`: + later, − earlier) for each re-anchor of the audio and each step of the video's PTS mapping. Metrics `mxl_srt_gateway_av_resyncs_total{channel,essence}` and `mxl_srt_gateway_av_resync_jump_ms{channel,essence}` (the last one's size); the channel status has `av_resyncs` (`video`, `audio`). Grafana panel "AV resyncs".
- `tests/integration/avsync.sh` (in CI), with the tool `mxl-srt-avsync-check` (AV marks on an MXL video and audio flow); `mxl-srt-flow-writer` takes `marks` as a sixth argument (a white frame and a 100 ms tone every 5 s of TAI).

### Notes for the platform

- An audio error beyond 40 ms is now stepped (a short gap or silence) instead of slewed. A source whose audio arrives in bursts that vary by more than that may see more `av_resync` lines; raise `av_resync_ms` for it.
- New dashboard inputs: `mxl_srt_gateway_av_resyncs_total{channel,essence}`, `mxl_srt_gateway_av_resync_jump_ms{channel,essence}`, log event `av_resync`.
- The Compose and Kubernetes examples use the `1.4.5` image.

## 1.4.4

### Fixes

- At start an ingest could fail with `video flow writer failed for <flow>` (state `error`; libmxl: `Failed to create flow: Could not open shared memory segment: No such file or directory`) when its output flow was left in the domain by the last run (platform, srt-remote's first 1.4.3 start: RX1 of 6 flows). The new writer finds the old, unlocked flow and opens it; the supervisor's garbage collection of the output domain, every 400 ms and also right after the channels are launched, deleted that flow between the writer finding it and locking it. This race was there since 1.0, not from 1.4.3's own MXL instances (egress readers never garbage-collect). Flow writers are now created under a lock that the garbage collection also takes, and a failed create is retried once after 100 ms (`mxl_flow_writer_retry`, warn). Measured with `tests/integration/startup.sh` (8 ingest and 2 egress channels, killed and started 50 times on the same domain): 1.4.3 32 of 50 starts failed; now 0 of 50, and no retry was needed.

### Added

- `tests/integration/startup.sh` (in CI).
- The Compose and Kubernetes examples use the `1.4.4` image.

## 1.4.3

### Fixes

- An egress kept reading a flow that its writer had deleted and created again under the same id (a multiviewer restart): it sent one frame and then only repeats (platform, 2026-10-22: `video_frames_out` 2543, `framesync_repeats` 2542; `/proc/<pid>/maps` had all 11 mappings of the flow `(deleted)`), and neither a new IS-05 activation of the same flow nor a channel restart helped. Causes: the egress opened a flow only when its id changed, and never closed its readers when it stopped; MXL shares one reader per flow id within an instance, and all egress channels shared one instance per domain, so every later open of that flow got the leaked reader on the deleted files back. Now:
  - the egress checks its video and audio flows on their own every 250 ms and opens a flow again when its `data` file is gone or has another device/inode than at open, or when MXL reports `MXL_ERR_FLOW_INVALID`. When the head of either has not moved for 1 s (a flow re-created under the same inode, or a paused writer), it opens both again, once per stall. A missing flow is retried every 200 ms (an audio flow too, which was opened only together with the video before);
  - each activation (also of the same flow id) and each channel start opens the flows in a new MXL instance of its own, and the readers are closed when the channel stops or its route is deactivated.
  Measured with `tests/integration/reopen.sh` (720p25, CPU encoder, writer restarted under the egress): 1.4.2 50 repeats in 50 frames after the restart; now 0 in 50, audio back at −20.0 dBFS, no `(deleted)` mapping left; the same after a re-activation, after an IS-05 deactivation and activation with the writer restarted in between (1.4.2 kept the deleted flow mapped after the deactivation), and after a channel restart.
- An ingest wrote no picture or sound any more after its SRT source dropped and came back (platform, RX1 as caller to a restreamer that a Tieline publishes to: `srt_connected` again, 2.2 Mbit/s arriving, but `decode_fps` 0, "audio pid 34 missing", only filler; a pod restart helped). Causes:
  - the demuxer reads the SRT bytes through a custom FFmpeg AVIO callback, which returned `AVERROR(EAGAIN)` when no byte came for 200 ms. FFmpeg's AVIOContext keeps that error and its EOF flag and never calls the callback again, so after any such gap (a reconnect, or a pause of the source) `av_read_frame` returned EAGAIN forever, in a busy loop. The callback now waits for bytes and never returns EAGAIN;
  - a new SRT connection went on in the old demuxer and decoders. Now every new connection drops the bytes left from the old one and starts the demuxer and decoders again (`srt_stream_restart`), so new PIDs, a new PTS/PCR base or another format are probed from scratch; a stream that cannot be opened is retried and logged (`ingest_probe_failed` with the reason, at most every 5 s);
  - a listener did not accept a caller that came while its last connection was still up (a sender killed without an SRT shutdown is noticed only after SRT's 5 s idle timeout), not even after that connection ended: SRT tells only the epolls that hold the listener at that moment, and the gateway made a new epoll each time. Every listener (ingest and egress) now keeps one epoll. On an ingest listener, when the connected peer has sent nothing for 1 s and another caller waits, that caller is accepted and checked (passphrase, `peer_allow`, `accepted_streamids`, rate limit); only if it passes does it replace the peer (`srt_peer_replaced`), otherwise it is rejected as `second_peer` and the peer stays. A caller that comes while the peer is silent for less than 1 s waits instead of being rejected, so a sender that restarts fast is not counted against its rate limit. An egress listener does not replace its peer.
  - after a failover or failback the demuxer went on with the other link's stream, starting with up to 2 MB that link had queued while it was not read. A switch now drops those bytes and starts the demuxer again (`srt_stream_restart` with `reason` `switch`; a reconnect has `reason` `reconnect`).
  - after a demuxer restart the pictures were numbered from 0 again while the writer still held higher numbers, which showed the slate for about 160–320 ms. The numbering now goes on across restarts.
  - A lost SRT link logs `srt_disconnected` (`channel`, `link`, `peer`), and the ingest's SRT statistics (`srt_bitrate_bps`, RTT, buffer) read 0 while it is down instead of the last values.
  Measured with `tests/integration/reconnect.sh` (sender killed and restarted): 1.4.2 after the first restart `no_signal`, `decode_fps` 0.8, audio missing; now every restart decodes again within 6 s with the tone on the meters: caller with a new PTS base, with HEVC 1080p25 on other PIDs; listener with a caller from another port and a new PTS base, and with 1080p50; a backup link after a failover (another format). A caller with the wrong `streamid` that arrives after 1 s of silence is rejected and the peer stays (the previous commit on this branch let it replace the peer).

### Added

- Log lines `mxl_flow_open` (`channel`, `reason` `activation`, `recreated` or `stalled`, `video`, `audio`) on each open of an egress's flows and `mxl_flow_reopen` (warn) when the egress drops a re-created or stalled flow.
- Metric `mxl_srt_gateway_mxl_flow_reopens_total{channel,reason}`, `reason` `recreated` or `stalled`: egress readers opened again because their flow was re-created or its head stalled.
- `tests/integration/reconnect.sh` (in CI). Log lines `srt_disconnected`, `srt_stream_restart`, `srt_peer_replaced`, `ingest_probe_failed`.
- `tests/integration/reopen.sh` (in CI). `mxl-srt-flow-writer` takes the audio flow id as a fifth argument, writes on the grain clock, stops on SIGTERM (deleting its flows) and pauses or resumes on SIGUSR1. The test also checks that a steady flow is not reopened in 10 s and that a paused writer costs exactly one stall reopen.
- A second peer turned away by an access check while it tried to take over a silent peer is logged as `srt_rejected` with `reason` `second_peer` and the failed check in `check` (`streamid`, `peer_allow`, `rate_limit`, `passphrase`).
- Grafana panel "MXL flow reopens" (`increase(mxl_srt_gateway_mxl_flow_reopens_total[5m])` by channel and reason).
- The Compose and Kubernetes examples use the `1.4.3` image.

### Notes for the platform

- A failback (and a failover) now always re-probes the stream and restarts the decoders: expect a short hold (the last picture, then the new link's first decoded frame, typically under a second) instead of the old link's stream continuing in the old demuxer.
- A caller that fails the access checks while trying to replace a silent peer is rejected as `second_peer` (see `check` for which check); the peer stays.
- New dashboard inputs: `mxl_srt_gateway_mxl_flow_reopens_total{channel,reason}` (`reason` `recreated` or `stalled`), and the log events `mxl_flow_open`, `mxl_flow_reopen`, `srt_disconnected`, `srt_stream_restart` (`reason` `reconnect` or `switch`), `srt_peer_replaced`, `ingest_probe_failed`. `srt_bitrate_bps`, `srt_rtt_ms` and `srt_buffer_ms` read 0 while an ingest link is down.

## 1.4.2

### Removed

- GPU gauges `mxl_srt_gateway_nvenc_sessions`, `mxl_srt_gateway_nvdec_sessions` and `mxl_srt_gateway_gpu_memory_bytes`, with their rows in the UI's Status tab and the Grafana panel "GPU sessions", because each read exec'd `nvidia-smi` (at most every 2 s, on a `/metrics` scrape), which starts NVML from scratch and adds GSP management load on a busy GPU. The platform's host-03 RTX A4000 hung twice with GSP RPC timeouts (Xid 119, then Xid 154), both times with an `nvidia-smi` among the first RPCs to time out. Use the node's DCGM exporter for GPU memory, NVENC/NVDEC utilisation, temperature and clocks. Nothing in the gateway runs `nvidia-smi` or NVML any more. Measured on the lab host (test player → egress with NVENC → SRT → ingest with NVDEC, both on one A16 GPU; both `/metrics` scraped every second for 30 s; every `execve` on the host traced with its cgroup): 1.4.1 ran `nvidia-smi` 30 times in the two containers (and `/bin/sh` 30 times); 1.4.2 started no process at all. The loop ran at 50 fps with 0 errors.

### Added

- Each open of a video decoder or encoder logs one info line, `codec_opened`, with `channel`, `direction`, `codec`, `hw` (`nvdec`, `nvenc` or `none`) and `fallback`: why the NVIDIA codec was wanted but the CPU codes the video (`no_nvdec_decoder`, `no_nvenc_encoder`, `cuda_unavailable`, `open_failed`), empty otherwise. It replaces the ingest's `nvdec_unavailable` and `nvdec_fallback` lines; the egress logged no codec before.
- The channel status has `video_codec_hw`: `nvdec`, `nvenc` or `none`, empty until the codec opens.
- The Compose and Kubernetes examples use the `1.4.2` image.

## 1.4.1

### Fixes

Measured on the lab host (1080p50, the egress with NVENC; the player's 1 kHz tone at −18 dBFS; benches in `~/mxl-lab/ss/`).

- An egress SMPTE 302M track was missing from the TS, so the far end got no audio. FFmpeg's `s302m` encoder is marked experimental and did not open, and nothing was logged; it also takes 32-bit integers, and the egress copied its float samples into every encoder as they were. The same copy into MP2's 16-bit samples overran the frame: an egress with an MP2 track crashed at start (exit 139, `malloc(): unsorted double linked list corrupted`). Opus tracks were missing too (the image's FFmpeg has no libopus, and its own Opus encoder is experimental). Each track is now converted to its encoder's sample format (float, or integers at full scale, clipped), FFmpeg's experimental encoders are allowed, and an encoder that does not open logs `audio_encoder_failed` with the codec and the reason. Measured (egress → FFmpeg SRT listener, 10 s, decoded by FFmpeg):
  - 302M: 1.4.0 no audio stream; now a 2 ch and an 8 ch `s302m` stream, 24 bit, 1000.00 Hz at −18.0 dBFS peak on every channel, −122.8 dB residual after a sine fit;
  - MP2: 1.4.0 crash; now 1000.00 Hz at −18.1 dBFS (−65 dB residual). Opus: 1.4.0 no stream; now 1000.00 Hz at −17.8 dBFS;
  - the same egress into an ingest (`audio_preset` `302m-16`): both 302M tracks decoded, 1000.01 Hz at −18.0 dBFS, no silences or clicks in 20 s.
- With `egress.mux` `cbr` the mux rate counted a 302M track as 0 bit/s. It now adds each encoder's own rate (302M: 48000 × channels × 28 bit/s, 2.69 Mbit/s for stereo, 10.75 Mbit/s for 8 channels).
- The A/V offset of the SRT loop (egress → SRT → ingest) moved under CPU load: −173…+33 ms with one −1033 ms outlier in the 1.3.2 release check. Three causes:
  - an egress loop that falls more than 4 grains behind jumps to the current grain, but its video was stamped with a frame counter, so the stream's clock ran slow by every skipped grain. Its timestamps now follow the output grain's TAI time: skipped grains leave a gap;
  - the ingest mapped source time to TAI with the mean arrival of the frames. It followed that clock and every burst of late frames, and the video moved at once while the audio could follow at 0.5 %. The mapping now follows the earliest frames (the minimum over 50 frames): late frames use up `sync_latency_ms` instead of moving it; it moves by at most 1 ms per window for a drifting source and steps only when it is off by more than max(40 ms, `sync_latency_ms` / 2) for two windows, and the queued audio steps with it at once;
  - while audio was missing from the source, the ingest took the short queue as late audio and held the audio back by up to the gap (up to 113 ms on the lab), released by 1 ms/s, while the video stayed on time. The hold now comes from how late the audio actually arrives for its due time; a rise is inserted at once and the video waits as long (up to 80 ms), so a source that sends its audio late costs latency, not lip sync. A gap in the source audio's timestamps is filled with silence where it is.
  - The egress also encoded a thumbnail on every grain of the first 40 ms of each second, several when its loop had fallen behind. It is once a second now.

  Measured on the lab host (`~/mxl-lab/ss/ss-loop`: test player → egress with NVENC → SRT → ingest with CPU decode; load = 2 busy loops on each of the egress's or the ingest's 4 CPUs; 5 pattern pauses per phase; + = audio late). The video is shown in 20 ms steps, so a run lands anywhere within ±10 ms:

  | Phase | 1.4.0, one AAC track | 1.4.1, one AAC track |
  | --- | --- | --- |
  | idle | +5…+6 ms | −10…+11 ms |
  | load on the egress | +6…+7 ms | −11…+11 ms |
  | idle again | +5…+6 ms | −11…+10 ms |
  | load on the ingest | +5…+6 ms | −10…+12 ms |

  With one track the 1.4.0 egress keeps up and the loop was already stable; the swing needs an egress that falls behind, as the bench's 8 AAC tracks did (next entry): that egress skipped 13 % of its grains idle and up to half under load, so some pattern pauses lost their flash or beep and are left out:

  | Phase | 1.4.0, 8 AAC tracks | 1.4.1, 8 AAC tracks |
  | --- | --- | --- |
  | idle | −114…+116 ms, sliding | +3…+11 ms |
  | load on the egress | no flash or beep found | 0…+25 ms, one beep −77 ms |
  | idle again | +852…+992 ms | −5…+13 ms |
  | load on the ingest | +773…+935 ms | −6…+4 ms, one −26 ms |
- An egress channel whose document has neither `egress.audio_tracks` nor `egress.audio_preset` keeps the channel default of 8 stereo AAC tracks (`8x-stereo-aac`). Their encoders take about 0.9 of a core on the lab host, and such an egress skipped grains there even idle (the loop bench used that config). Not changed; documented in the README.
- The Compose and Kubernetes examples use the `1.4.1` image.

### Added

- `codec_delay_ms` per channel (channel status, metric `mxl_srt_gateway_codec_delay_ms`): the video codec delay, averaged over about 20 frames. Ingest: from a packet's arrival to its decoded (and adapted) picture. Egress: from a frame into the encoder to its packet (lookahead, B-frames, NVENC's frames in flight). The timestamps carry these delays, so they add latency and do not move lip sync; nothing is compensated. Measured on the lab host, loop idle, one stereo track:
  | Path (egress → ingest) | egress `codec_delay_ms` | ingest `codec_delay_ms` | loop latency (video) | loop A/V |
  | --- | --- | --- | --- | --- |
  | NVENC p4/ull → CPU decode (default) | 41 ms | 3 ms | 460–480 ms | −11…+10 ms |
  | x264 `zerolatency` → CPU decode | 5.5 ms | 2.6 ms | 480 ms | −7…−4 ms |
  | NVENC → NVDEC | 41 ms | 81 ms | 540–560 ms | −10…+11 ms |
  | NVENC with 2 B-frames → CPU decode | 164 ms | 25 ms | 620 ms | −11…+9 ms |
  | NVENC → CPU decode, 302M instead of AAC | 41 ms | 3 ms | 440 ms | +7…+8 ms |
  The −40…−60 ms idle offset that 1.3.1 reported was the egress reading its audio two grains ahead, fixed in 1.3.2. The "+21 ms AAC priming" of 1.3.2 is how FFmpeg's command-line tool times decoded AAC (MP2 +10, AC-3 +5): GStreamer's decoders put AAC, MP2, AC-3 and 302M of the same channels at the same time, and the gateway's own ingest measures AAC within 10 ms of 302M.

## 1.4.0

Operator-screen widgets, as in mxl-webrtc-monitor 1.3.0, mxl-replay 1.4.0 and mxl-color-corrector 1.1.0 (`SPECIFICATION.md` §7.1):

- `GET /widgets` lists one widget, `channel-status` (`channel`: a configured channel id, required; `min_size` 360×200). GET only (405 otherwise). It answers CORS only for an `Origin` that `WIDGET_FRAME_ANCESTORS` lists, with `Vary: Origin`.
- `GET /widget/channel-status?channel=<id>[&theme=dark|light|transparent]` is one channel without the app around it, on the gateway's own API: name, direction, state, listening or calling until a peer is connected and then the peer, backup or second destination on air, source and target format, rate, RTT, lost and retransmitted packets, configured latency, SRT buffer, dropped packets, the MXL audio meters (ingest), errors and alarms, and Start/Stop (the channel's `enabled`; Stop asks once more). An unknown channel or theme answers 400, an unknown widget 404.
- New setting `WIDGET_FRAME_ANCESTORS` (default `'self'`): the widget pages' `Content-Security-Policy: frame-ancestors`. They send no `X-Frame-Options`. `;`, `,` or control characters are refused (exit 78, or 400 from `PUT /api/v1/config`).
- The page posts `{type: "widget-ready"}` and `{type: "widget-size", w, h}` to the page that frames it.
- A 405 answer now carries the reason `Method Not Allowed` (it said `OK`).
- The Compose and Kubernetes examples use the `1.4.0` image.

## 1.3.2

### Fixes

Measured on the lab host (1080p50; egress with NVENC on 4 CPUs, ingest with CPU decode on 4 others; load = 2 busy loops on each egress CPU; benches in `~/mxl-lab/avs3/`).

- Egress read its audio at the output grain while its video came `read_offset_grains` (default 2) grains earlier, so the audio left 40 ms early, and each read waited up to 20 ms for samples still being written. On a busy host the loop then fell behind and skipped grains, and a read that timed out sent silence. The audio is now read at the same offset as the video. Each AAC frame was also stamped with its grain's start rather than its first sample, up to 20 ms later and not continuous (FFmpeg reported non-monotonic timestamps). It now carries its first sample's time. Measured:
  - egress drops: 1.3.1 0.3–1.0/s idle and 2.3–3.0/s under load; now 0 in both;
  - the egress's own A/V timing in its MPEG-TS against the test player's pattern: 1.3.1 audio −59…−40 ms (early); now 0 ms in 7 of 8 runs (one at −20 ms, one grain). FFmpeg's own AAC encode → MPEG-TS → decode chain adds +21 ms (its 1024-sample priming; MP2 +10, AC-3 +5), the same with an ideal FFmpeg source; that is not included above.
- `MxlAudioReader::read` dropped the second part of a slice that wraps the ring and left up to a grain of zeros in the egress audio once per ring (every 2.005 s on the test player's flow). Both parts are copied now. Steady tone through egress → SRT → ingest, 60 s each: 1.3.1 79 silences (1.96 s) idle and 77 (4.28 s) under load; now none and no clicks.
- `audio_offset_ms` was accepted but not applied. As `SPECIFICATION.md` §5.4 says, it now corrects a source's lip sync on ingest: + plays the audio later, − earlier, −1000 to 1000 ms. Egress ignores it. The UI has the field under the frame sync settings.
- The ingest frame queue held 8 frames, about 150 ms at 50p, so a `sync_latency_ms` much above the 120 ms default never found a frame old enough: with 300 ms the channel stayed on the slate (`no_signal`). The queue now holds `sync_latency_ms` + 100 ms of frames, at least 8. `sync_latency_ms` must be 0–2000, which keeps the queue bounded (2000 ms at 1080p50: about 105 frames, up to about 580 MB). With 300 ms: 1.3.1 `no_signal`; now `running`, the loop's A/V offset −1…+19 ms (video quantised to 20 ms).
- `audio_drift_ppm` carried the correction after the start-up step for minutes. The first 10 s after an alignment are no longer counted. FFmpeg source with no real drift, every 15 s for 150 s: 1.3.1 249, 228, 188, 145, 129, 83, 68, 72, 19, 41 ppm; now 8, 7, −1, −2, 13, 12, −1, −4, 1, 12 ppm.
- The Compose and Kubernetes examples use the `1.3.2` image.

## 1.3.1

### Fixes

- Ingest audio was written to MXL up to about a second later than the matching video. The audio FIFO kept whatever piled up while the stream started (stream probing, slate time), often 0.6–1.1 s, and nothing brought it back to the 120 ms target: the soxr resampler ignores `swr_set_compensation`, and the hard trim only started 1 s above the target. The audio queue now keeps the source timestamps, and the writer lines it up with the video's PTS-to-TAI mapping, judged on the mean error over 25 grains:
  - at the start it drops the older samples or inserts silence until the error is within 20 ms;
  - after that the resampler plays the audio up to 0.5 % faster or slower (error / 2 s), so a drifting source or a decoder that falls behind is followed without a click;
  - an error beyond 100 ms (a timestamp jump, a long stall) is stepped again;
  - audio that arrives in bursts later than `sync_latency_ms` (FFmpeg's MPEG-TS muxer does that) is held as late as the queue needs to never run dry, and released by 0.5 ms per 25 grains.

  Without video, the queue is held at `sync_latency_ms`. Measured on the lab host (1080p50, CPU decode, the ingest on 4 CPUs; + = audio late):
  - FFmpeg SRT source, flash and beep with the same PTS: 1.2.1 and 1.3.0 +961…+972 ms, now +35…+48 ms (its audio arrives in bursts, see above);
  - egress → SRT → ingest loop with the mxl-test-player A/V sync pattern, the egress's audio read fixed in a lab build (the 1.3.x egress sends its audio 40 ms early and skips grains on a busy host; open points in `IMPLEMENTATION_PLAN.md`): 1.3.0 +857…+877 ms, now −69…+34 ms;
  - 1 kHz tone through the ingest, counted for silences and phase jumps: a steady FFmpeg source stays clean idle and with 1, 2 and 4 busy loops on each ingest CPU; on the bursty FFmpeg source, two 55 s runs of the first 1.3.1 draft (20 ms steps) had 17 silences (112 ms) and 1 click, and 46 silences (295 ms) and 7 clicks; this release 3 silences (12 ms) and none.
- The ingest resamples with libswresample's own engine and 64-tap filters instead of soxr, which has no drift compensation. It always runs, also 48 → 48 kHz: flat within 0.001 dB up to 21 kHz; a tone resampled at a non-rational ratio leaves −95 to −108 dB.
- A track whose queue held less than a grain was read past its end into the MXL audio (values up to 10³⁷ on the lab after an audio gap). The channel map now reads only the queued frames and fills the rest with silence.
- `audio_drift_ppm` was the FIFO level error × 10⁶ (8,000,000 at a 1 s FIFO). It is now the first track's resampling correction (samples dropped + or inserted − per sample written, in ppm), averaged over about a minute: the source audio clock against TAI. Steps are re-alignments and not counted; right after a start it still shows the start-up correction.
- The Compose and Kubernetes examples use the `1.3.1` image.

## 1.3.0

- New web UI in the look of the other LeeO86 media functions (mxl-webrtc-monitor, mxl-test-player, mxl-replay, mxl-multiviewer, mxl-st2110-gateway, mxl-browser-source): header with the node label, channel counts, running, waiting, failed, alarm, registration and connection pills and the versions; banners for a lost API, lost live updates, a needed restart and an action's result or error; tabs in the URL hash; light and dark theme. Every API function has a control:
  - **Dashboard**: every channel with its state, picture (about once a second), source and target format, SRT peer, RTT, rate, lost/retransmitted/dropped packets, buffer, decoder or encoder, frame sync repeats and drops, audio FIFO, MXL audio meters, alarms and errors, backup or second destination on air.
  - **Channels**: every channel setting as a draft with Apply and Revert; only that channel restarts. Label, enabled; SRT mode (caller, listener, rendezvous), remote host and port, local address and port, latency, connect timeout, stream ID or accepted stream IDs, exposure, key length, passphrase (write-only, *Remove the passphrase*), allowed peers, payload size, overhead, max bandwidth; the ingest backup input (failover, failback, which input is on air) or the egress second destination; decoder or encoder override, program and PID selection, codec, bitrate, GOP, B-frames, x264 preset, tune and threads, NVENC preset and tuning, MPEG-TS service, provider, program number, PIDs, PCR and mux, MXL read offset; output raster, scan, rate, field order, aspect, scaler, deinterlacer, source scan; frame sync latency, hold and loss picture. New ingest and egress channels, enable/disable, delete (asks once more). Checks before Apply (port range, caller target, passphrase length, internet rules, interlaced rasters, HEVC interlaced, taken IDs). Next to it the live status, the address line for the far end or the network team (copy), and the MXL side: the ingest's output flows, or the egress source with a picker over the flows on the host.
  - **Audio**: the ingest matrix (decoded track channels to MXL channels, presets, gain and mute per MXL channel, channel count, meters, decoded tracks with PID, codec, layout, language, missing) and the egress tracks (presets, MXL channel per slot, codec, layout, language, bitrate, gain, mute, PID). It was a dialog.
  - **NMOS & MXL**: node, device, address, registry and Query API, registration, DNS-SD, seed, links to the raw IS-04 and IS-05 resources; every sender, flow and receiver with its channel state and, for receivers, the routed flow, domain and `master_enable`; every MXL domain on the host with its flows.
  - **Status**: `/livez`, `/readyz` with its parts, restart required, versions (gateway, MXL, nmos-cpp, libsrt, FFmpeg), memory, NVDEC/NVENC sessions and GPU memory from `/metrics`, and per channel the SRT, codec, frame sync and audio numbers.
  - **Settings**: every setting with its value and origin (ENV, FILE, DEFAULT) and whether it needs a restart; a save sends only the changed keys. Export as JSON or `KEY=value` (copy, download), the JSON with passphrases as a download only; import a JSON document or `KEY=value` lines from a file or pasted text.
  - Edits are drafts in the page: tab switches, status pushes and WebSocket reconnects keep them. Passphrases are never shown; the API still only says `passphrase_set`.
- API additions (backwards compatible): `GET /api/v1/info` (version, MXL, nmos-cpp, libsrt and FFmpeg refs, node label, announced address, config file). `GET /api/v1/domains` (every MXL domain under `MXL_DOMAIN_SCAN_PATH` with label, path, mirror, whether it is this gateway's, and its flows with label, format, media type, size, rate or channel count). `egress.audio_preset` selects the egress audio preset.

### Fixes

- An egress channel's audio tracks were replaced by one stereo AAC track whenever its document carried `egress.preset` (the x264 preset), and every saved channel does: at each start from `SRTGW_CONFIG_FILE`, on every channel `PUT` with the whole document (the 1.2 UI sent that), and on import. `egress.preset` was read as the audio preset as well. It is the x264 preset only now; an audio preset name there still selects the tracks, and `egress.audio_preset` (or `egress_preset` on `PUT /channels/:id/matrix`) is the audio preset.
- `PUT /api/v1/config` and a `KEY=value` import dropped the environment: the saved values replaced environment ones in the running configuration and every origin became FILE. The environment keeps precedence now; a JSON import keeps it as well.
- `PUT /api/v1/config` set `restart_required` for keys whose value did not change (the 1.2 UI sent ten keys on every save) and for a change it then rejected. It is set only for a changed value that is accepted; LOG_LEVEL never needs it.
- A decoded track's `layout` stayed `0ch` when the stream did not tell the channel count before the first frame (AAC in MPEG-TS). The audio matrix then offered two rows per track, so channels 3–6 of a 5.1 track could not be routed. The layout now comes from the decoded frames.
- The Compose and Kubernetes examples use the `1.3.0` image.

## 1.2.1

- A new output `domain_def.json` carries `description` and `tags`, as BCP-007-03 requires (`id`, `label`, `description`, `tags`). The gateway wrote only `id` and `label`, and mxl-st2110-gateway 1.0.2 skipped such domains. An existing file is still not rewritten.

## 1.2.0

Measured on the lab host without a GPU ([docs/hardware.md](docs/hardware.md), 1080p50, H.264 15 Mbit/s `veryfast`, egress into ingest on the same host): one channel now keeps real time on the CPU (1.1.2: 46.6 fps encode, 36 fps decode), and 8 channels run with no frame-sync repeat or drop at 1.9 / 6.8 cores with `threads: 4`. 1.1.2 did not keep 4 channels (41.7 fps, 3.4 / 8.4 cores). On the GPU, 8 channels take 1.6 / 1.3 cores instead of 2.5 / 2.2. Interlaced MXL flows (one field per grain) work now.

- v210 rows are padded to 128 bytes (48 pixels), as MXL and FFmpeg lay them out. Before, widths that are not a multiple of 48 got the wrong row size: a 1280×720 egress only ever sent its loss slate, and the 720p ingest slate and black picture were sheared (GPU path included).
- CPU ingest: when nothing needs adapting, the writer packs the decoded 4:2:0 picture to v210 straight into the MXL grain (SSSE3). Before, swscale converted it to 10-bit 4:2:2, FFmpeg's v210 encoder packed it into a new buffer per frame, and the writer copied that into the grain.
- CPU egress: the grain is read in place and converted straight to the 4:2:0 frame x264 takes (SSSE3, one frame reused). Before, every frame copied the grain and the slate, then went through FFmpeg's v210 decoder and swscale.
- The new conversions use the GPU kernels' arithmetic (4:2:0 to 4:2:2: chroma 3:1 from the two nearest rows; 4:2:2 to 4:2:0: mean of two rows; within the field when interlaced), so the CPU and GPU paths give the same picture. Unit tests compare both directions byte for byte with a transcription of the kernels, with and without SSSE3.
- `egress.threads` sets libx264's thread count (default 0: x264's own choice, 16 slice threads at 1080p with `zerolatency`). With 4, 8 × 1080p50 `veryfast` took 22 % less egress CPU on the lab host and p95 encode latency stayed ≤ 10 ms.
- The ingest's packed pictures (GPU path and adapted CPU path) come from a pool instead of a new allocation per frame; egress reads grains in place on the GPU path too.
- Interlaced MXL flows: MXL doubles an interlaced flow's declared `grain_rate` and each grain holds one field. Ingest now writes frame k as grains 2k (first field: the top one when `tff`) and 2k + 1; egress weaves frame k from those two grains. Before, ingest wrote half a frame into each field grain and a 1080i egress only ever sent its slate. Checked on the lab with black top and white bottom fields through ingest → egress → ingest, CPU and GPU.
- Interlaced egress tells libx264 the field order on every frame; the stream said bottom field first before.
- Egress takes the source grain `read_offset_grains` before the output grain's time (MXL grains are indexed by time) instead of the newest grain minus the offset; it still follows a source that runs later than that. The newest grain moved between n−1 and n depending on whether the writer's commit came just before or after the egress tick: with 1.1.2, 4–10 repeat/drop pairs per channel in 45 s on the lab, now 0.

## 1.1.2

- A busy `NMOS_PORT` or `NMOS_PORT`+1 exits 75 again within a second. 1.1.1 noticed the failed listener only after nmos-cpp had started, and stopping that server hung: on the lab host the process neither exited nor served (killed after 9 minutes). The ports are now bound and released once before the node starts. The CI test passed with 1.1.1; the lab host showed the hang.

## 1.1.1

- A busy `NMOS_PORT` exits 75, like a busy web port. nmos-cpp swallows listener errors, so the gateway now checks that it really listens on the port after the node started (`/proc/net/tcp{,6}` and its own sockets), as the ST 2110 gateway does. Before, it ran on without IS-04/IS-05; a start error it did see was only logged (`nmos_start_failed`).

## 1.1.0

Measured on the lab A16 ([docs/hardware.md](docs/hardware.md)): 8 channels through egress and ingest now keep 50 fps with no frame-sync repeat or drop, at 2.2 / 2.5 cores instead of 7.4 / 7.8; 16 ingest channels take 6.7 cores instead of 21.9.

- NVDEC ingest: when every adaptation step runs on CUDA, or none is needed, the decoded frame stays on the GPU and is packed to v210 there; only the packed picture is downloaded. Before, each frame was downloaded as 4:2:0, converted to 10-bit 4:2:2 and packed to v210 on the CPU.
- NVENC egress: v210 becomes an NV12 CUDA frame on the GPU when the raster needs no adaptation; otherwise the CPU-adapted frame is uploaded as NV12. Before, NVENC got CPU frames in yuv420p.
- All channels share the GPU's primary CUDA context instead of one context per connection.
- The GPU copies go through a per-thread page-locked buffer; from or into pageable memory they ran at about half the link rate.
- The v210 encoder and decoder contexts are kept per thread instead of being opened for every frame, and the ingest writer shares each decoded picture instead of copying it per output grain.
- The kernels are compiled to PTX by Clang (like FFmpeg's `--enable-cuda-llvm` filters) and loaded through the driver at runtime. Without clang or the ffnvcodec headers at build time, or without a driver at runtime, the CPU path is used; a failed GPU conversion logs `gpu_v210_failed` or `gpu_nv12_failed` and the channel continues on the CPU.

## 1.0.1

- An ingest channel that fell more than the frame queue (8 frames) behind
  the decoder wrote the loss slate forever while it reported `running`, and
  counted a frame-sync drop on every grain. It now jumps to the newest frame.
- The device is re-registered only when its sender or receiver list changes,
  with a new version. Before, it was sent every 500 ms with the old version and
  the registry answered 400 each time.
- The process raises its open-file soft limit to the hard limit at start. Each
  MXL flow keeps a descriptor per grain, and with Docker's default of 1024 the
  CUDA device of about the 13th ingest channel failed to open (silent CPU
  fallback).
- The SIGTERM DELETE of the node used `/resource/node/<id>`; the Registration
  API path is `/resource/nodes/<id>` (nmos-cpp answered 404).

## 1.0.0

Stable settings and API contract for the MXL platform. A later breaking change
needs 2.0.0.

- `NMOS_HOST_ADDRESS` is the address announced to NMOS, IS-05 and the UI.
  `SRTGW_PUBLIC_IP` is the same setting.
- `NMOS_LABEL` and `NMOS_TAGS` set the node and device label and tags.
  `NMOS_SEED` still derives every id.
- `NMOS_QUERY_ADDRESS` defaults to the registry address.
  `NMOS_QUERY_PORT` defaults to the registration port plus one.
  `NMOS_DNS_SD=false` (the default) does not browse or advertise with mDNS.
- `/readyz` stays 503 until the Query API lists the node when a registry is set.
- SIGTERM deletes the node from the Registration API, and with
  `MXL_CLEANUP_ON_EXIT=true` removes only this function's output domain.
  The exit code is 143. `SHUTDOWN_TIMEOUT_S` defaults to 10.
- `MXL_HISTORY_DURATION_MS` sets the domain history. `SRTGW_HISTORY_DURATION_NS`
  still works.
- IS-05 activations are stored in `STATE_DIR/routes.json` (default `/config`).
- `GET /api/v1/config/export` omits passphrases unless `secrets=1`.
  An import that omits a passphrase keeps the one already stored.
  Passphrases live in the config file and are not logged.
- An existing `domain_def.json` with a different id is not overwritten.
- The image is published as `git-<sha7>` and `nightly-dev` from `main`, and as
  `X.Y.Z`, `X.Y` and `X` from a `vX.Y.Z` tag. Version tags are not moved.
