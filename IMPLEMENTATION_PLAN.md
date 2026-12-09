# mxl-srt-gateway — implementation plan

This is the map from `SPECIFICATION.md` draft v0.3 to the tree, including the
places the code does not follow a library's marketing name literally.

## Pins and the FFmpeg configure line

| Piece | Pin |
| --- | --- |
| MXL | `ce5ac2bffa5d4cc14e1202d5a1ccca3b68f67ca3` on `dmf-mxl/mxl`, `MXL_ENABLE_FABRICS_OFI=OFF` |
| nmos-cpp | `fe303849527394b03bdedc8f161f377fe458bb62` (same commit as mxl-decklink / mxl-multiviewer; it has the MXL transport) |
| libsrt | `v1.5.4`, `ENABLE_ENCRYPTION=ON`, `USE_ENCLIB=openssl` |
| FFmpeg | `n7.1.5` |
| nv-codec-headers | `n12.2.72.0` |
| mxl-gpu | `v0.2.0` on `livemotionch/mxl-gpu` (`libmxl-gpu.so`, loaded at run time; `third_party/mxl-gpu/gpu.h` is its header) |

FFmpeg configure line used by `docker/Dockerfile`:

```text
./configure \
  --prefix=/usr/local \
  --enable-gpl --enable-version3 \
  --enable-shared --disable-static \
  --disable-doc --disable-programs \
  --enable-libx264 --enable-libx265 --enable-libsoxr \
  --enable-openssl \
  --enable-ffnvcodec --enable-nvdec --enable-nvenc \
  --enable-cuda-llvm \
  --nvcc=clang \
  --nvccflags="--cuda-gpu-arch=sm_75 -O2" \
  --extra-cflags="-I/usr/local/cuda/include -I/usr/local/include" \
  --extra-ldflags="-L/usr/local/cuda/lib64 -L/usr/local/lib"
```

An image built that way is GPL-2.0-or-later because of libx264 and libx265.
CI on GitHub uses the distro FFmpeg 6.1 and libsrt 1.5.3 (GnuTLS) packages so
the job does not rebuild FFmpeg. The calls we make (`swr_alloc_set_opts2`,
the `AVChannelLayout` API, `AV_CODEC_ID_V210`, MPEG-TS `pcr_period`) exist on
both.

## Module map

- `src/config` — env over JSON file over defaults. Exit 78 on `ConfigError`.
- `src/media/adapt.cpp` — the §5.3 decision table and the FFmpeg filter string.
- `src/media/framesync.cpp` — repeat when the source is late, drop at most one
  source frame per output tick when it is early.
- `src/media/format.cpp` — 48 kHz grain cadence. 29.97 (30000/1001) alternates
  1601/1602. 59.94 (60000/1001) alternates 800/801. See the deviation below.
- `src/media/matrix.cpp` — gain, mute, and the named ingest/egress presets.
- `src/media/engine.cpp` — ingest and egress pipelines. libsrt is owned here;
  libavformat uses a custom AVIO.
- `src/mxl` — domain directory, `domain_def.json`, flow JSON, readers and writers.
  Compiled to no-ops when `find_package(mxl)` fails, so unit tests and a CPU
  SRT loop still run.
- `src/nmos` — UUIDv5 ids and, when `SRTGW_WITH_NMOS=ON`, one nmos-cpp node.
- `src/ops` — HTTP, WebSocket `/api/v1/events`, Prometheus text, the Vue UI.
  `widgets.cpp` (in the core library, so the unit tests reach it) answers
  `/widgets` and `/widget/<id>` (§7.1).
- `web/` — Vue 3, Vite, inlined to one HTML file.

## Deviations

1. **v210 packing.** When the raster needs no adaptation, the CPU path converts
   between 8-bit 4:2:0 and v210 itself (`src/media/v210.cpp`, SSSE3 with a
   portable fallback, the arithmetic of the CUDA kernels): ingest packs the
   decoded picture straight into the grain, egress reads the grain in place
   into the encoder's 4:2:0 frame. Adapted pictures go through the FFmpeg
   `v210` encoder (and decoder) from `yuv422p10le`; `AV_PIX_FMT_V210` is not a
   pixel format in the FFmpeg 6.1 headers this tree also builds against, the
   codec is. The bytes are SMPTE v210 with rows padded to 128 bytes (48
   pixels), as MXL lays them out, and the flow media type is `video/v210`.
2. **59.94 audio cadence.** The specification's "1601/1602 at 59.94" matches
   29.97 fps (`30000/1001`): 48000 × 1001 / 30000 ≈ 1601.6. At 59.94 fps
   (`60000/1001`) the same rounding is 800/801. Writing 1602 samples into a
   59.94 grain would play audio at double speed. Both cadences are unit-tested.
3. **Listener bind address.** An empty local address binds `0.0.0.0`. Binding
   only the node IP rejects clients that arrive on another address of the same
   host (including 127.0.0.1 in tests and hairpin NAT). The UI still prints the
   public or node address a remote caller must use.
4. **Frame-rate conversion** is repeat/drop in the synchroniser. There is no
   motion interpolator (out of scope, §13).
5. **CUDA filters** (`bwdif_cuda`, `yadif_cuda`, `scale_cuda`) are compiled with
   Clang's NVPTX backend (`--enable-cuda-llvm`, `--cuda-gpu-arch=sm_75`).
   FFmpeg 7.1 marks `--enable-cuda-nvcc` nonfree, so that switch is not used:
   the image stays GPL-2.0-or-later from libx264 and libx265. sm_75 covers
   Turing and later, including the A4000 and L4. The filters dlopen `libcuda`;
   `libcudart` is not linked, so the process starts with no GPU. `libcuda`,
   `libnvidia-encode` and `libnvcuvid` come from the NVIDIA Container Toolkit
   when the container is started with a GPU and
   `NVIDIA_DRIVER_CAPABILITIES=compute,utility,video`. On ingest, an NVDEC
   frame stays on the device when the plan is a CUDA deinterlace or scale and
   those filters exist. A failed graph or a failed device open downloads that
   channel to the CPU graph. Egress adapts v210 on the CPU (that packing is
   not a `scale_cuda` input) and then tries NVENC.
6. **Rendezvous** is implemented (`SRTO_RENDEZVOUS`) but not required by the tests.
7. **Web UI (1.3.0).** Split into components like the sibling UIs (shared
   `style.css` tokens, `Pill`, `Segmented`, `OriginBadge`, `IdCode`). The audio
   matrix is a tab, not a dialog. Channel, matrix, route and settings edits are
   drafts in `web/src/store.js`. `egress.profile` / `egress.level` are
   accepted by the API but not applied by the engine, so the UI has no
   control for them (`audio_offset_ms` is applied since 1.3.2 and has one).
   The egress source picker uses
   `GET /api/v1/domains` and `POST /channels/:id/route`; that route does not
   change the receivers' IS-05 active parameters, and the next activation
   replaces it. Without `SRTGW_CONFIG_FILE` the Settings tab edits the owned
   settings (`DECODER`, `ENCODER`, `GPU_FLOWS`, `GPU_FLOWS_HOST`, `LOG_LEVEL`, stored in
   `STATE_DIR/settings.json` since 1.5.1-lm.5); the others come from the
   environment. The export has no channels and no passphrases (1.5.1-lm.5).
8. **Audio alignment (1.3.1).** The specification asks for an asynchronous
   resampler with drift compensation; soxr in libswresample has no
   compensation (`swr_set_compensation` fails with it), so up to 1.3.0 the
   audio FIFO kept its start-up fill (0.6–1.1 s) and the audio was that much
   late against the video. The decoder now records each audio queue's source
   PTS and the video's PTS-to-TAI offset. Before each grain the writer takes
   the error of the queue's first sample against its mapped time +
   `sync_latency_ms` + the video's phase on the output grid (`VideoPhase`;
   half a grain up to 1.4.5) and hands it to `AudioAligner`
   (`src/media/framesync.cpp`), which acts on the mean of 25 grains:
   - until a mean is within 20 ms (start-up: the video offset settles over
     2–3 s), it drops or inserts that many samples at once;
   - once aligned, it sets a speed of mean / 2 s, at most ±0.5 %; the IO
     thread passes it to `swr_set_compensation` with every decoded frame
     (over 2^20 output samples, so it never runs out between frames);
   - a mean beyond `av_resync_ms` (40 ms by default; 100 ms fixed before
     the unreleased fix of item 17) is stepped again and the alignment starts
     over;
   - the error is taken against a hold (`holdNs`): per grain, error minus
     headroom (queued audio beyond the grain) is how much later the audio
     would have to be for the queue to just last; the hold rises at once to
     the window's worst of that + 10 ms and falls by at most 0.5 ms per
     window (2 ms let the speed swing between −0.5 and +0.4 % on bursts).
     FFmpeg's MPEG-TS muxer sends the audio in bursts later than the 120 ms
     sync latency: without the hold the queue ran dry before bursts (1–18 ms
     silences, several per second on the lab) and the aligner took the delay
     of each underrun back. Three first tries failed on the lab: capping the
     error at the window's lowest headroom made the speed swing between
     ±0.5 % every 0.5 s; adding the shortfall to the hold counted it twice
     when a source stall both drained the queue and moved the mapping (hold
     104 ms); taking the window's mean error against its lowest headroom
     kept the start-up backlog as a hold (270 ms, audio that much late).

   The resampler is libswresample's own engine, always on
   (`SWR_FLAG_RESAMPLE`, also 48 → 48 kHz, so the context is never
   re-initialised when the compensation starts), `filter_size` 64. Checked
   with FFmpeg 7.1's `aresample`: 48 → 48 kHz flat within 0.001 dB up to
   21 kHz (the default 32 taps lose 0.03 dB at 20 kHz and 0.36 dB at 21 kHz);
   a 1, 10 and 15 kHz tone resampled at a non-rational ratio leaves −95 to
   −108 dB. libsoxr stays in the FFmpeg build but is unused. An underrun does
   not restart the alignment: a first version did, and on the lab its
   re-alignment step 0.5 s later only added a second silence. `audio_drift_ppm`
   is the first track's speed, averaged over a minute (exponential); steps
   are re-alignments and not counted, nor (since 1.3.2) the first 10 s after
   each, which remove the error the step left.

   Measured on the lab (1080p50, CPU decode, ingest on 4 CPUs) in
   `~/mxl-lab/avs2/`: see the 1.3.1 entry of `CHANGELOG.md`. The open points
   found there are item 9.
9. **Egress audio and lip-sync settings (1.3.2).** Found with the 1.3.1 loop
   bench (test player → egress → SRT → ingest):
   - Egress reads its audio `read_offset_grains` source frames back, like its
     video (in samples: `sampleIndexAtGrain(offset, source rate)`, mirror
     domains included). It read the output grain, 40 ms ahead of the video,
     and waited up to 20 ms per grain for samples still being written; on a
     busy host the loop fell behind and skipped grains. Each encoded audio
     frame now carries the time of its first sample (this grain's first
     sample minus what the FIFO still holds), not the grain's start. That
     was up to 20 ms late and overlapped the next frame (AAC frames are 1024
     samples, grains 960).
   - `MxlAudioReader::read` copies both fragments of a slice that wraps the
     ring (`interleaveSlice` in `src/mxl/domain_files.cpp`, MXL-free so the
     unit tests cover it).
   - `audio_offset_ms` is applied where §5.4 puts it: on ingest, to correct
     a source's lip sync. It moves the aligner's target (+: audio later).
     Egress ignores it. The range ±1000 ms keeps the inserted silence
     bounded.
   - The ingest frame queue holds `sync_latency_ms` + 100 ms of frames, at
     least 8 (the old size), counted at the higher of the source's field
     rate and the target's frame rate. That rate is at least the adapter's
     output rate, whatever the deinterlacer. `sync_latency_ms` is checked to
     0–2000 (the UI's range), which bounds the queue. A time-based queue was
     not used: it would need a second, count-based bound for streams whose
     timestamps do not move.
   - `audio_drift_ppm` skips the first 10 s after each alignment. After a
     step, the residual (≤ 20 ms) is gone at 0.5 % and then by error / 2 s.
     At 10 s that is about 0.2 ms, about 3 ppm of the minute's average.

   Measured on the lab in `~/mxl-lab/avs3/` (see `CHANGELOG.md` 1.3.2; the
   egress on 4 CPUs with NVENC, the ingest on 4 others, load = 2 busy loops
   per egress CPU). The egress's own A/V timing is measured on its MPEG-TS
   (`avs3-ts`, `avs3-ts3`: flash and beep PTS against the test player's
   flows), because the loop adds the ingest's ±10 ms per-run phase (the
   shown frame lies anywhere within a grain of the audio's target).
   FFmpeg's own AAC → MPEG-TS → decode chain adds +21 ms (MP2 +10, AC-3
   +5: each codec's priming), measured with an ideal FFmpeg source
   (`avs3-offline`). The figures in the changelog leave it out. Open:
   - one of 8 egress instances measured −20 ms (video one grain behind its
     audio) for the whole run, without drops or repeats; not explained;
   - with load on the egress CPUs, the loop's A/V offset swings −150…+54 ms
     (idle +18…−2, one −65). The egress stays exact (0 drops, its TS on
     time), but its packets leave in bursts of up to 4 grains. The ingest's
     video follows the PTS mapping at once (repeat/drop), and its audio
     follows at ≤ 0.5 %. Fixed in 1.4.1 (item 12);
   - the FFmpeg chain's priming offset (+21 ms for AAC) is not compensated
     on either side. Measured again in 1.4.1 (item 13): an artefact of the
     FFmpeg CLI's decoding, not of the gateway pair;
   - an egress `s302m` track has no audio stream in the TS: FFmpeg's
     `s302m` encoder is experimental and does not open, and its samples are
     `s32`, not the float the FIFO copies. Fixed in 1.4.1 (item 11).
10. **Widgets (1.4.0).** One widget, `channel-status`, as the platform's
    widget contract asks (§7.1). Channels have string ids that can change at
    runtime, so `channel` is a string whose schema `enum` lists the channels
    configured when `/widgets` is asked; the page route checks the id against
    the current configuration (400 otherwise). Start/Stop is the channel's
    `enabled` (the Channels tab's Enable/Disable) and restarts only that
    channel; Stop needs a second click within 3 s. No picture: at 360×200 the
    SRT numbers and meters take the space, and the thumbnail is on the
    dashboard. `/widget/<id>` serves the same single-file page as `/`;
    `main.js` mounts `WidgetPage` for those paths, and it uses the same store
    (REST and the WebSocket) as the app. The gateway's API sends no CORS
    headers, so nothing has to be left out on these routes.
    `WIDGET_FRAME_ANCESTORS` is a global setting like the others (restart
    flag); the API reads it on every request, so a saved value is used at once.
11. **Egress audio sample formats (1.4.1).** The egress FIFO is interleaved
    float. Each encoder is opened with the first of FLTP, FLT, S32, S32P, S16,
    S16P that it lists (AAC and AC-3: FLTP; FFmpeg's own Opus: FLTP; 302M:
    S32, of which it keeps the upper 24 bits; MP2: S16), and `packSamples`
    (`src/media/matrix.cpp`, FFmpeg-free so the unit tests cover it) converts
    the FIFO into it: integers at full scale (× 2³¹ or × 2¹⁵), clipped. Before,
    the FIFO was copied as floats into whatever the encoder took: 302M got the
    float bits as integers, and MP2's 16-bit frame was overrun by twice its
    size (a heap corruption at start). `s302m` and `opus` are marked
    experimental in FFmpeg 7.1; the egress sets `FF_COMPLIANCE_EXPERIMENTAL`
    for encoders with that capability only. The image's FFmpeg is configured
    without libopus, so "opus" is FFmpeg's own encoder. FFmpeg's MPEG-TS muxer
    writes 302M as a private stream with the `BSSD` registration descriptor
    and warns that it "may not be recognized upon reading"; FFmpeg's demuxer
    recognises it. Each 302M frame (a grain: 960 samples at 50p, 6724 bytes
    for stereo) is larger than the muxer's 2930-byte audio PES limit, so every
    frame is its own PES, which the 302M header needs (FFmpeg's own CLI with
    small frames merges them and its decoder then reports invalid headers).
12. **Loop lip sync under load (1.4.1).** Item 9's swing (−173…+33 ms and one
    −1033 ms under load on the egress CPUs) had three causes, found with a lab
    build that logged the mapping, the aligner and the egress loop once a
    second (`~/mxl-lab/ss/dbgpatch.py`):
    - The egress stamped its video with a frame counter. A loop that falls
      more than 4 grains behind jumps to the current grain, so the stream's
      clock ran slow by every skipped grain (45 of 50 grains a second on the
      lab with the bench's 8 AAC tracks, idle). `videoPts` is now the output
      grain index since the start, and the audio follows it, so skipped grains
      leave a gap and the clock stays TAI's.
    - The ingest's PTS-to-TAI offset was the mean (EMA, 1 s) of TAI − PTS when
      each frame is ready. It followed that clock and every burst; the video
      moved at once and the audio at ≤ 0.5 %, or stepped beyond 100 ms. It is
      now `PtsMapper` (`src/media/framesync.cpp`): the minimum of 50 frames;
      within max(40 ms, `sync_latency_ms` / 2) it moves by at most 1 ms per
      window, beyond that for two windows it steps, and `mapStepNs` moves every
      audio queue by the same amount at the writer's next grain (silence in
      front, or its head dropped). Late frames are what the sync latency is for.
    - The hold (item 8) took a short queue as late audio. During a gap in the
      source it rose to the gap's length and then came down at 1 ms/s, so the
      audio played up to 113 ms late for a minute after load. The hold is now
      taken from each decoded audio frame's arrival against its first sample's
      due time (TAI of its PTS + `sync_latency_ms` + the video phase − a grain; − half a grain up to 1.4.5), and a gap
      in the source PTS is filled with silence in the queue (`gapSamples`,
      2 ms to 1 s), so the audio after a gap is on time and not held. For a
      contiguous burst both measures are the same. The video now waits as long
      as the first track's audio is held (the synchroniser is asked for the
      grain's time minus the hold, at most 80 ms: the frame queue keeps 100 ms
      beyond `sync_latency_ms`), and a rise of the hold is inserted into the
      audio at once instead of being slewed at 0.5 %. Before, the audio played
      the hold later than its video. With FFmpeg's bursty TS audio (item 8) the
      video is now that much later too.
    The egress also made a thumbnail on every grain of the first 40 ms of each
    second: a loop that had fallen behind runs its grains back to back and
    encoded several. It is once a second now. Open: an egress channel whose
    document has no `egress.audio_tracks` or `audio_preset` keeps the channel
    default (`8x-stereo-aac`, from `defaultIngest`); its 8 FFmpeg AAC
    encoders (twoloop coder) take about 0.9 of a core in the egress loop on the
    lab host, so that egress skips grains even idle there. The bench (avs3,
    ss) used that config. A smaller default is the platform's decision.
13. **Codec delay (1.4.1).** The loop's idle offset of −40…−60 ms that 1.3.1
    reported came from the egress reading its audio two grains ahead (item 9,
    fixed in 1.3.2). With one stereo track the loop now measures 302M −1 ms
    and AAC +5…+11 ms idle; the video is shown in 20 ms steps, so a run lands
    anywhere within ±10 ms. Codec delays sit in the timestamps and add latency,
    not an offset: the egress stamps frames before they enter the encoder, and
    the ingest maps a frame when its picture is ready, so the decoder's delay is
    part of the mapping for the video and, through it, for the audio.
    `codec_delay_ms` reports them: on ingest the time from a video packet's
    demux to its picture being published (decoder reordering, frame threads,
    NVDEC's queue, adaptation; packets are matched by PTS, so a deinterlacer's
    second field is not counted), on egress from `avcodec_send_frame` to the
    packet with that PTS (lookahead, B-frames, NVENC's frames in flight);
    each an exponential average over about 20 frames. Per path on the lab:
    NVENC p4/ull 41 ms (two frames in flight), x264 `zerolatency` 5.5 ms,
    NVENC with 2 B-frames 164 ms; CPU h264 decode 3 ms (25 ms with B-frames),
    NVDEC 81 ms. The loop's latency grows with them (video 440–620 ms), its
    A/V offset stays within −11…+11 ms on every path.
    FFmpeg's own CLI decodes the AAC track of one egress TS 21 ms after its
    302M track of the same channels (MP2 +10, AC-3 +5): the "+21 ms priming"
    of item 9. GStreamer (tsdemux with avdec_aac, avdec_s302m, mpg123,
    a52dec) puts all four at the same time, faad 22 ms earlier, and the
    gateway's ingest (libavcodec frames by their packet PTS) +6 ms. The CLI's
    figure is its own; no codec compensation is added.
14. **No GPU gauges (1.4.2).** `/metrics` had `nvenc_sessions`,
    `nvdec_sessions` and `gpu_memory_bytes`, read with
    `popen("nvidia-smi --query-gpu=…")` at most every 2 s on a scrape. Each
    run starts NVML from scratch and sends GSP RPCs. The platform's host-03
    RTX A4000 hung twice (Xid 119 GSP RPC timeouts, then Xid 154, GPU reset
    required), both times with an `nvidia-smi` among the first RPCs to time
    out. The gauges are removed (the platform decided; its DCGM exporter has
    GPU memory, NVENC/NVDEC utilisation, temperature and clocks per node), and
    nothing else in the repository runs `nvidia-smi` or NVML. Instead each
    open of a video decoder or encoder logs `codec_opened` (`channel`,
    `direction`, `codec`, `hw`, `fallback`), replacing the ingest's
    `nvdec_unavailable` and `nvdec_fallback`, and the channel status has
    `video_codec_hw`, from the decoder or encoder name (`_cuvid` → `nvdec`,
    `_nvenc` → `nvenc`, else `none`; empty before the codec opens).
    Lab check (NVENC egress → SRT → NVDEC ingest, both `/metrics` scraped
    every second for 30 s, `execve` traced with bpftrace by cgroup): 1.4.1
    30 `nvidia-smi` execs in the two containers, 1.4.2 none and no other
    exec either. Sampling `ps` once a second did not catch 1.4.1's
    short-lived `nvidia-smi`; the trace did.
15. **Re-created flows and SRT reconnects (1.4.3).** Egress: MXL shares one
    reader per flow id within an instance, so the egress opens its flows in an
    instance of its own per activation and channel start, closes its readers on
    stop and deactivation, and every 250 ms compares each flow's `data` file
    (device/inode) with the one it opened; a head standing still for 1 s
    reopens both flows once (`mxl_flow_reopens_total{reason}`). Ingest: the
    AVIO read callback never returns `AVERROR(EAGAIN)` (FFmpeg keeps that error
    and never reads again); each new SRT connection, failover and failback
    restarts the demuxer and decoders on fresh bytes; listeners keep one epoll
    for the socket's life; an ingest listener lets a waiting caller replace a
    peer silent for 1 s only after the access checks. Tests:
    `tests/integration/reopen.sh` and `tests/integration/reconnect.sh`.
16. **Flow writers and garbage collection (1.4.4).** The supervisor's
    `mxlGarbageCollectFlows` on the output domain could delete a flow left by
    a killed run while its new writer was reopening it (libmxl publishes by
    rename, then opens the existing flow and locks it). Writers are created
    under a mutex that the collection takes too; a failed create is retried
    once. Test: `tests/integration/startup.sh`.
17. **Lip sync after a source restart (1.4.5).** A source behind an
    egress restarted; the egress sent no audio while the audio flow was not
    open, FFmpeg's interleaver held the video and the TS muxer the last audio,
    which then reached the ingest about 1.2–1.8 s late in one batch. The
    ingest's hold rose to it at once and fell by 0.5 ms per window (half an
    hour at 50p). Now the egress encodes silence while no audio flow is open,
    and the aligner changes the hold by more than `av_resync_ms` only when two
    windows in a row ask for it, then at once; errors beyond `av_resync_ms`
    are stepped. Re-anchors log `av_resync` and count in
    `av_resyncs_total{essence}`. Tests: unit cases in `tests/unit/test_logic.cpp`
    and `tests/integration/avsync.sh` (with `mxl-srt-avsync-check`).
18. **Missing source grains on egress (unreleased).** A source grain that was
    missing, invalid or not committed within the wait was replaced by the
    slate, which broke an analyzer's flash windows behind SRT; the waits
    (40 ms each) could exceed a frame. Now `EgressHold`
    (`src/media/framesync.cpp`) repeats the last good frame up to `hold_ms`,
    then sends the slate; the waits end at the frame's send deadline (half a
    grain after its tick). Counters `egress_repeated_frames_total`,
    `egress_slate_frames_total`, `egress_audio_silent_grains_total`. Tests: a
    unit case and `tests/integration/egress_gaps.sh`.
19. **GPU copies (1.5.1-lm.4, Livemotion).** The goal was the kernel writing
    straight into the GPU copy's slot. The ingest converts in the decode thread
    and the clock thread picks, per grain, a frame from the queue (repeat, drop,
    the A/V delay's older frame, the slate), so the kernel writes into a pooled
    device buffer (`cudaconvert::toV210Device`, zeroed once so the row padding is
    zero, the decoder's stream synchronised before the frame is queued) and the
    clock thread copies it into the slot (`cuMemcpyDtoDAsync`, a 2D copy of one
    parity for a field grain) on its own stream, synchronises and commits
    (`GpuFlowWriter`, `src/media/gpu_flow.cpp`). The copy costs 0.14 ms (1080p)
    and 0.25 ms (2160p) of the GPU's memory bandwidth, no PCIe. Everything runs
    in the device's primary context, which the decoder (`primary_ctx`) and
    `mxlGpuCudaAllocate` share. libmxl-gpu is `dlopen`ed (`libmxl-gpu.so.0`), not
    linked: images and builds without it start with `gpu_flow.reason`
    `no_libmxl_gpu`. The writer is made with the first picture on the GPU, so the
    device is the decoder's; before that the host flow is written as before and an
    agent may fill the copy. `mxlGpuCreateWriter` waits at most 200 ms for an agent
    to let go (it runs on the clock thread) and is tried again a second later
    (`filler_busy`). The host window of `mxlGpuHostWanted` is 200 ms (a reader at
    25 Hz of a 50 Hz flow still counts). The ring starts at 16 slots and is checked
    every 500 ms against what readers ask for (`mxlGpuWriterWantedSlots`). A
    failure (CUDA, commit) releases the copy for the rest of the pipeline's life
    and the decode thread downloads again (`gpuFlowsFailed_`). The preview JPEG
    downloads the picture once a second.
    Tests on lm-ob1-io1 (RTX 4000 Ada, driver 620.70) with H.264, HEVC and HEVC
    Main10 1080p50, H.264 2160p50 and 1080i50 over SRT: `mxl-gpu-test gpu-reader
    --verify host` with `GPU_FLOWS_HOST=always` saw every grain of the copy equal
    to the host grain (`host_same` 50/s, `host_diff` 0, also field grains); two
    and three gateways fed the same packets (`tee`, `sync_latency_ms` 400) gave
    the same 1000 distinct pictures, byte for byte, with `GPU_FLOWS=auto` and
    `off` (H.264, HEVC, HEVC Main10, 1080i), and for 8-bit also with
    `DECODER=cpu` (`mxl-srt-grain-hash`); HEVC Main10 and 1080i decoded on the
    CPU differ from NVDEC as before (FFmpeg's 10-bit graph, not the kernel). With
    `on-demand` and no RAM reader every host grain was skipped; a core reader
    that starts got 1 invalid grain, then valid ones (5 of 5 runs), and writing
    stopped 200 ms after it left. A reader asking for 15 slots read the first
    generation (16 slots); one asking for 24 made the copy grow (160 ms, 1 grain
    missed, generation 2). After a restart of the gateway a GPU reader read the
    host grains (fallback) and imported the new generation with the first picture.

## MXL calls that matter

Writers use `mxlCreateFlowWriter`, `mxlFlowWriterOpenGrain` / `CommitGrain`
(`validSlices = totalSlices`, `MXL_GRAIN_FLAG_INVALID` is available for gaps)
and `mxlFlowWriterOpenSamples` / `CommitSamples`. Samples are addressed as
`count` samples ending at `index`. Readers use `mxlFlowReaderGetGrain` and
`GetSamples`. Egress waits with `mxlFlowSynchronizationGroupWaitForDataAt` on
the grain's TAI timestamp. Indexes use `mxlTimestampToIndex` / `mxlIndexToTimestamp`
when the library is linked, so the gateway and other readers share one clock.

Egress reads a grain in place (`MxlVideoReader::view`): it is done with it
long before the writer comes round to that slot again (history 1 s by
default, read offset 2 grains). It takes the grain at the output grain's
time minus the offset (`grainIndexAt`), not the newest one minus the offset,
which aliased with the writer's commit. The ingest's direct path fills the
grain in place (`MxlVideoWriter::writeWith`).

Interlaced flows: MXL doubles the declared `grain_rate` (25 for 1080i50) and
each grain is one field (height/2 rows). Ingest writes frame k as grains 2k
(first field: top when `tff`) and 2k + 1, egress weaves frame k from them
(`copyV210Field`, `interleaveV210Fields`, `yuv420ToV210(…, parity)`).

`domain_def.json` carries the domain id. `options.json` sets
`urn:x-mxl:option:history_duration/v1.0` only when this process creates the
directory (default 1 s). An existing file is left alone.

## NMOS

Ids are UUIDv5 under the URL namespace, from `NMOS_SEED` (default
`HOST_ID-srtgw`). An ingest target-format change changes the flow id and
therefore the IS-04 flow and the sender's active `mxl_flow_id`. A source-format
change does not. Egress receivers accept activation when the flow is not on
disk yet; the channel stays `waiting` and retries. The SRT side is not an
NMOS transport in v1.

## Tests

`./build/unit-tests` covers the decision table, synchroniser, cadence, matrix,
config precedence, access control, v210 stride, audio slices that wrap the
ring, the egress audio sample formats, the PTS mapping (window minimum,
drift, steps), the audio gap fill, metrics text (no GPU gauges), `video_codec_hw`, the widget routes (list, CORS, CSP, 400/404/405),
`WIDGET_FRAME_ANCESTORS`, `GPU_FLOWS` / `GPU_FLOWS_HOST` and the `gpu_flow_*` metrics.
The GPU copies need a GPU and are tested by hand (deviation 19).

`tests/integration/ci.sh` pushes FFmpeg SRT into an ingest listener, checks
format, frame count and `video_codec_hw`, pulls the egress listener and checks
H.264 720p and both `codec_opened` lines, checks
caller mode, checks that an `internet` listener logs a stream-id reject
without returning the passphrase, and fetches the widget routes through the
HTTP server. Set `SRTGW_TEST_SECONDS=60` for the long TAI
run. `tests/nmos/amwa.sh` is the AMWA suite runner, not part of default CI.

Hardware numbers for A4000 and L4 are recorded by the procedure in
`docs/hardware.md` rather than invented here. A lab run on an NVIDIA A16 is
recorded there; A4000 and L4 are still open.

## Platform guideline G1–G14

| Item | Status | Evidence |
| --- | --- | --- |
| G1 Configuration | met | Env, then file, then defaults in `src/config/config.cpp`. Unknown env names are not read (`environmentValues`). Invalid values throw `ConfigError` and `src/main.cpp` exits 78. Settings table in `README.md`. State is `STATE_DIR` (default `/config`). Passphrases are redacted in `src/util/logging.cpp` and omitted from export unless `secrets=1`. |
| G2 MXL domains | met | Scan path and output dir/id in `src/config/config.cpp`. `ensureOutputDomain` (`src/mxl/domain_files.cpp`) creates a missing domain and refuses to overwrite a different `domain_def.json`. `options.json` is written only when absent. `MXL_HISTORY_DURATION_MS` sets history. |
| G3 NMOS identity | met | `makeNmosIds` (`src/nmos/ids.cpp`) is UUIDv5 from `NMOS_SEED`, including the domain id. `NMOS_LABEL` and `NMOS_TAGS` are applied in `src/nmos/node.cpp`. Group hints stay. |
| G4 Registry, no DNS-SD | met | `NMOS_QUERY_ADDRESS` defaults to the registry address and `NMOS_QUERY_PORT` to registration port + 1. `NMOS_DNS_SD` defaults false and sets `pri`, `highest_pri` and `authorization_highest_pri` to max int (`src/nmos/node.cpp`). The Avahi client library stays linked; no daemon is required while DNS-SD is off. |
| G5 Announce IP addresses | met | `NMOS_HOST_ADDRESS` (alias `SRTGW_PUBLIC_IP`) must be a non-loopback IPv4 when set. It is the NMOS `host_address` / `host_addresses` and the UI request line (`announceAddress`). `HOST_ID` is only the default seed. |
| G6 Ports | met | `WEB_PORT`, `NMOS_PORT` (WebSocket + 1) and per-channel SRT ports. A listener UDP bind failure throws and `main` exits 75. Web bind failure returns 75. |
| G7 Health and metrics | met | `/livez` is process liveness. `/readyz` (`src/ops/api.cpp`) is 200 only when channels are up and, with a registry, `NmosNode::registered` sees the node on the Query API. `/metrics` uses the `mxl_srt_gateway_` prefix. |
| G8 Clean shutdown | met | SIGTERM stops channels, `httpDelete`s the node, optionally `removeOwnDomain`, and exits 143 (`src/main.cpp`). `SHUTDOWN_TIMEOUT_S` defaults to 10. `MXL_CLEANUP_ON_EXIT` defaults false. |
| G9 IS-05 | met | Senders publish active `mxl_domain_id` and `mxl_flow_id`. Activation with `master_enable` false clears the route. Active routes are stored in `STATE_DIR/routes.json`. |
| G10 Config export and import | met | `GET /api/v1/config/export` and `POST /api/v1/config/import`. Since 1.5.1-lm.5 only what the gateway owns: the stored `DECODER`/`ENCODER`/`GPU_FLOWS`/`GPU_FLOWS_HOST`/`LOG_LEVEL` and the audio matrices (SPECIFICATION.md §8.1); no channels, secrets or host settings. |
| G11 Image and CI | met | `.github/workflows/container.yaml` pushes `git-<sha7>` and `nightly-dev` on `main`, and `X.Y.Z`, `X.Y`, `X` on a `vX.Y.Z` tag. `latest` is not published. OCI labels include source, revision, licenses and `io.dmf.mxl.revision`. The runtime user is uid 1000. |
| G12 Kubernetes example | met | `deploy/mxl-srt-gateway.yaml`: pod network, standard env, `/livez` and `/readyz`, grace period 30, MXL hostPath, writable `/config`, `supplementalGroups: [1000]`, no `hostIPC`. |
| G13 Documentation | met | `README.md`, `CHANGELOG.md` 1.0.0, `SPECIFICATION.md` settings table. |
| G14 Tests | met | `tests/unit/test_logic.cpp` covers the new settings and domain files. `tests/integration/shutdown.sh` covers ready, SIGTERM, exit 143, node DELETE and domain removal. |
