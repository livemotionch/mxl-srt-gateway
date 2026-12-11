#include "coded/au.hpp"
#include "coded/flv.hpp"
#include "coded/interleave.hpp"
#include "coded/tsfill.hpp"
#include "config/config.hpp"
#include "nmos/ids.hpp"
#include "coded/flow.hpp"
#include "encoder/document.hpp"
#include "util/uuid.hpp"

#include <doctest/doctest.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <thread>
#include <unistd.h>

using namespace srtgw;
using namespace srtgw::coded;

namespace
{
std::vector<std::uint8_t> pattern(std::size_t size, std::uint8_t seed)
{
    std::vector<std::uint8_t> data(size);
    for (std::size_t i = 0; i < size; ++i)
    {
        data[i] = static_cast<std::uint8_t>((i * 31 + seed) & 0xff);
    }
    return data;
}

// One AU as the MXL entries a writer makes (header ‖ data split at `capacity`).
std::vector<std::vector<std::uint8_t>> entries(AuHeader const& header, std::vector<std::uint8_t> const& data, std::size_t capacity)
{
    std::uint8_t head[kHeaderSize];
    packHeader(header, head);
    std::vector<std::vector<std::uint8_t>> out;
    for (auto const& [offset, count] : fragmentPlan(kHeaderSize + data.size(), capacity))
    {
        std::vector<std::uint8_t> bytes(count);
        copyEventBytes(head, data.data(), data.size(), offset, count, bytes.data());
        out.push_back(std::move(bytes));
    }
    return out;
}

// Feeds one AU's entries; returns the AUs the assembler completed.
int feed(Assembler& assembler, AuHeader const& header, std::vector<std::uint8_t> const& data, std::uint64_t ts, std::vector<AccessUnit>* out,
    int skipEntry = -1)
{
    auto const parts = entries(header, data, 4096);
    std::uint32_t offset = 0;
    int done = 0;
    for (std::size_t i = 0; i < parts.size(); ++i)
    {
        Fragment fragment;
        fragment.timestamp = ts;
        fragment.offset = offset;
        fragment.complete = i + 1 == parts.size();
        fragment.data = parts[i].data();
        fragment.size = parts[i].size();
        offset += static_cast<std::uint32_t>(parts[i].size());
        if (static_cast<int>(i) == skipEntry)
        {
            continue;
        }
        AccessUnit au;
        if (assembler.add(fragment, &au) == Assembler::Result::Complete)
        {
            out->push_back(std::move(au));
            ++done;
        }
    }
    return done;
}

AuHeader header(std::uint32_t sequence, bool sync, std::size_t size)
{
    AuHeader h;
    h.flags = sync ? kFlagSync : 0;
    h.ptsNs = 1000000LL * sequence;
    h.size = static_cast<std::uint32_t>(size);
    h.sequence = sequence;
    return h;
}

std::string tempDomain()
{
    auto base = std::filesystem::exists("/dev/shm") ? std::filesystem::path("/dev/shm") : std::filesystem::temp_directory_path();
    auto dir = base / ("srtgw-coded-test-" + std::to_string(::getpid()) + "-" + std::to_string(std::rand()));
    return dir.string();
}
} // namespace

TEST_CASE("coded: AU header round trip and rejects")
{
    AuHeader h;
    h.flags = kFlagSync | kFlagParameterSets | kFlagSubstitute;
    h.ptsNs = 1764500000123456789LL;
    h.size = 200000;
    h.sequence = 0xfffffffeu;
    std::uint8_t bytes[kHeaderSize];
    packHeader(h, bytes);
    CHECK(bytes[0] == 'L');
    CHECK(bytes[1] == 'M');
    CHECK(bytes[2] == 'A');
    CHECK(bytes[3] == 'U');
    CHECK(bytes[4] == 1);
    CHECK(bytes[5] == 0);
    CHECK(bytes[6] == 0x0b);
    CHECK(bytes[16] == static_cast<std::uint8_t>(200000 & 0xff));
    for (int i = 24; i < 32; ++i)
    {
        CHECK(bytes[i] == 0);
    }
    AuHeader back;
    REQUIRE(unpackHeader(bytes, sizeof(bytes), &back));
    CHECK(back.flags == h.flags);
    CHECK(back.ptsNs == h.ptsNs);
    CHECK(back.size == h.size);
    CHECK(back.sequence == h.sequence);
    CHECK(back.sync());
    CHECK(back.substitute());
    CHECK_FALSE(back.discontinuity());
    CHECK_FALSE(unpackHeader(bytes, 31, &back));
    bytes[4] = 2;
    CHECK_FALSE(unpackHeader(bytes, sizeof(bytes), &back));
    bytes[4] = 1;
    bytes[0] = 'X';
    CHECK_FALSE(unpackHeader(bytes, sizeof(bytes), &back));
}

TEST_CASE("coded: grain rate, DITs, tags and flow ids")
{
    CHECK(grainRateFor(15000000, 50) == 1524);
    CHECK(grainRateFor(192000, audioAusPerSecond("aac", 50)) == 159);
    CHECK(audioAusPerSecond("mp2", 50) == doctest::Approx(41.6667).epsilon(0.001));
    CHECK(audioAusPerSecond("s302m", 25) == 25);
    CHECK(ditFor("h264") == "x-lm:h264-au/v1");
    CHECK(ditFor("hevc") == "x-lm:h265-au/v1");
    CHECK(ditFor("aac") == "x-lm:aac-adts/v1");
    CHECK(ditFor("mp2") == "x-lm:mp2/v1");
    CHECK(ditFor("s302m") == "x-lm:s302m/v1");

    VideoTag video;
    video.bitrate = 15000000;
    auto const tag = videoTagJson(video);
    CHECK(tag == "{\"kind\":\"video\",\"dit\":\"x-lm:h264-au/v1\",\"codec\":\"h264\",\"profile\":\"high\",\"level\":\"4.2\",\"width\":1920,\"height\":1080,"
                 "\"rate\":\"50\",\"scan\":\"progressive\",\"bitrate\":15000000,\"gop_seconds\":1,\"bframes\":0}");
    FlowSpec spec;
    spec.id = videoFlowId("enc-pgm-hd");
    spec.label = "PGM HD video";
    spec.group = "enc-pgm-hd:PGM HD video";
    spec.grainRate = 1524;
    spec.codedTag = tag;
    auto const def = flowDefinition(spec);
    CHECK(codedTagOf(def) == tag);
    CHECK(labelOf(def) == "PGM HD video");
    auto const info = parseCodedTag(codedTagOf(def));
    CHECK(info.kind == "video");
    CHECK(info.video.width == 1920);
    CHECK(info.video.bitrate == 15000000);
    CHECK(info.video.rate == "50");
    CHECK(info.video.bframes == 0);
    video.bframes = 2;
    CHECK(parseCodedTag(videoTagJson(video)).video.bframes == 2);

    AudioTag audio;
    audio.bitrate = 192000;
    audio.language = "deu";
    audio.label = "Deutsch \"DE\"";
    audio.trackId = "de";
    auto const parsed = parseCodedTag(audioTagJson(audio));
    CHECK(parsed.kind == "audio");
    CHECK(parsed.dit == "x-lm:aac-adts/v1");
    CHECK(parsed.audio.label == "Deutsch \"DE\"");
    CHECK(parsed.audio.channels == 2);
    CHECK(parsed.audio.trackId == "de");

    CHECK(seedUuid("enc-pgm-hd") == uuidV5(kUuidNamespaceUrl, "enc-pgm-hd"));
    CHECK(videoFlowId("enc-pgm-hd") == uuidV5(seedUuid("enc-pgm-hd"), "/coded/video"));
    CHECK(videoFlowId("enc-pgm-hd") == videoFlowId("enc-pgm-hd"));
    CHECK(audioFlowId("enc-pgm-hd", "de") != audioFlowId("enc-pgm-hd", "en"));
    CHECK(isUuid(audioFlowId("enc-pgm-hd", "de")));
}

TEST_CASE("coded: Annex B parameter sets and IDR")
{
    std::vector<std::uint8_t> const idr = {0, 0, 0, 1, 0x67, 1, 2, 0, 0, 0, 1, 0x68, 3, 0, 0, 1, 0x65, 9, 9};
    std::vector<std::uint8_t> const p = {0, 0, 0, 1, 0x09, 0xf0, 0, 0, 1, 0x41, 9, 9};
    CHECK(hasParameterSets(idr.data(), idr.size(), false));
    CHECK(hasIdr(idr.data(), idr.size(), false));
    CHECK_FALSE(hasParameterSets(p.data(), p.size(), false));
    CHECK_FALSE(hasIdr(p.data(), p.size(), false));
    std::vector<std::uint8_t> const hevc = {0, 0, 0, 1, 0x40, 1, 0, 0, 1, 0x42, 1, 0, 0, 1, 0x44, 1, 0, 0, 1, 0x26, 1, 7};
    CHECK(hasParameterSets(hevc.data(), hevc.size(), true));
    CHECK(hasIdr(hevc.data(), hevc.size(), true));
}

TEST_CASE("coded: fragment plan")
{
    auto const plan = fragmentPlan(kHeaderSize + 200000, 4096);
    CHECK(plan.size() == (200032 + 4095) / 4096);
    CHECK(plan.front().first == 0);
    CHECK(plan.front().second == 4096);
    CHECK(plan.back().first + plan.back().second == 200032);
    auto const small = fragmentPlan(kHeaderSize + 10, 4096);
    REQUIRE(small.size() == 1);
    CHECK(small[0].second == 42);
    auto const empty = fragmentPlan(kHeaderSize, 4096);
    REQUIRE(empty.size() == 1);
    CHECK(empty[0].second == kHeaderSize);
}

TEST_CASE("coded: assembler waits for a sync point and reassembles")
{
    Assembler assembler;
    std::vector<AccessUnit> out;
    auto const big = pattern(200000, 1);
    auto const small = pattern(300, 2);
    // Starts at the next sync point.
    CHECK(feed(assembler, header(0, false, small.size()), small, 10, &out) == 0);
    CHECK(assembler.counters().dropped == 1);
    CHECK(feed(assembler, header(1, true, big.size()), big, 20, &out) == 1);
    CHECK(feed(assembler, header(2, false, small.size()), small, 30, &out) == 1);
    REQUIRE(out.size() == 2);
    CHECK(out[0].data == big);
    CHECK(out[0].dtsNs == 20);
    CHECK(out[0].header.sync());
    CHECK(out[1].data == small);
    CHECK(out[1].header.sequence == 2);

    SUBCASE("a sequence gap drops until the next sync point")
    {
        out.clear();
        CHECK(feed(assembler, header(4, false, small.size()), small, 40, &out) == 0);
        CHECK(assembler.counters().sequenceGaps == 1);
        CHECK(feed(assembler, header(5, false, small.size()), small, 50, &out) == 0);
        CHECK(feed(assembler, header(6, true, small.size()), small, 60, &out) == 1);
        CHECK(out.back().header.sequence == 6);
    }
    SUBCASE("a gap on a sync point is taken at once")
    {
        out.clear();
        CHECK(feed(assembler, header(9, true, small.size()), small, 40, &out) == 1);
        CHECK(assembler.counters().sequenceGaps == 1);
    }
    SUBCASE("a missing middle fragment breaks the chain")
    {
        out.clear();
        CHECK(feed(assembler, header(3, true, big.size()), big, 40, &out, 5) == 0);
        CHECK(assembler.counters().brokenChains >= 1);
        CHECK(feed(assembler, header(4, false, small.size()), small, 50, &out) == 0);
        CHECK(feed(assembler, header(5, true, big.size()), big, 60, &out) == 1);
        CHECK(out.back().data == big);
    }
    SUBCASE("a missing last fragment breaks the chain at the next AU")
    {
        out.clear();
        auto const parts = big.size();
        (void)parts;
        int const last = static_cast<int>(fragmentPlan(kHeaderSize + big.size(), 4096).size()) - 1;
        CHECK(feed(assembler, header(3, true, big.size()), big, 40, &out, last) == 0);
        CHECK(feed(assembler, header(4, true, small.size()), small, 50, &out) == 1);
        CHECK(assembler.counters().brokenChains == 1);
    }
    SUBCASE("an overrun resyncs at the next sync point")
    {
        out.clear();
        assembler.lost();
        CHECK(feed(assembler, header(10, false, small.size()), small, 40, &out) == 0);
        CHECK(feed(assembler, header(11, true, small.size()), small, 50, &out) == 1);
        CHECK(assembler.counters().overruns == 1);
    }
    SUBCASE("a bad header drops until the next sync point")
    {
        out.clear();
        std::vector<std::uint8_t> junk(100, 0x55);
        Fragment fragment;
        fragment.data = junk.data();
        fragment.size = junk.size();
        AccessUnit au;
        CHECK(assembler.add(fragment, &au) == Assembler::Result::None);
        CHECK(assembler.counters().badHeaders == 1);
        CHECK(feed(assembler, header(3, false, small.size()), small, 50, &out) == 0);
        CHECK(feed(assembler, header(4, true, small.size()), small, 60, &out) == 1);
    }
}

TEST_CASE("encoder document: defaults, validation, round trip")
{
    auto const doc = encoder::parseDocument(R"({
      "name": "PGM HD",
      "video": {"codec": "h264", "width": 1920, "height": 1080, "rate": "50", "bitrate": 15000000, "loss": {"hold_ms": 500, "then": "slate"}},
      "audio_tracks": [
        {"id": "de", "codec": "aac", "layout": "stereo", "bitrate": 192000, "language": "deu", "label": "Deutsch",
         "routes": [{"receiver": 1, "channel": 1}, {"receiver": 1, "channel": 2}]},
        {"id": "mics", "codec": "s302m", "layout": "302m-4",
         "routes": [{"receiver": 1, "channel": 3}, {"receiver": 2, "channel": 1}, {"receiver": 3, "channel": 1}, {"receiver": 4, "channel": 2}]}
      ]})");
    REQUIRE(doc.video);
    CHECK(doc.video->gopSeconds == 1.0);
    CHECK(doc.video->preset == "veryfast");
    CHECK(doc.video->nvencPreset == "p4");
    CHECK(doc.audioTracks.size() == 2);
    CHECK(encoder::trackBitrate(doc.audioTracks[1]) == 48000 * 4 * 28);
    CHECK(encoder::audioReceiversUsed(doc) == 4);
    auto const again = encoder::parseDocument(encoder::documentJson(doc));
    CHECK(encoder::documentJson(again) == encoder::documentJson(doc));

    auto const audioOnly = encoder::parseDocument(R"({"name":"INTL","video":null,"audio_tracks":[]})");
    CHECK_FALSE(audioOnly.video);

    auto rejects = [](std::string const& json, std::string const& part) {
        try
        {
            encoder::parseDocument(json);
            FAIL("accepted: " << json);
        }
        catch (encoder::DocumentError const& ex)
        {
            CHECK_MESSAGE(std::string(ex.what()).find(part) != std::string::npos, ex.what());
        }
    };
    rejects("{", "invalid JSON");
    rejects(R"({"video":{"codec":"vp9"}})", "video.codec");
    rejects(R"({"video":{"width":1000,"height":500}})", "raster");
    rejects(R"({"video":{"rate":"51"}})", "video.rate");
    rejects(R"({"video":{"loss":{"then":"freeze"}}})", "video.loss.then");
    rejects(R"({"video":{"bitrate":"fast"}})", "video.bitrate must be a number");
    rejects(R"({"audio_tracks":[{"id":"DE","routes":[]}]})", "[a-z0-9-]");
    rejects(R"({"audio_tracks":[{"id":"de","routes":[{"receiver":1,"channel":1}]}]})", "routes must have 2 entries");
    rejects(R"({"audio_tracks":[{"id":"de","routes":[{"receiver":17,"channel":1},{"receiver":1,"channel":2}]}]})", "receiver must be between 1 and 16");
    rejects(R"({"audio_tracks":[{"id":"de","codec":"mp2","layout":"5.1","routes":[]}]})", "layout must be mono or stereo for mp2");
    rejects(R"({"audio_tracks":[{"id":"a","layout":"mono","routes":[{"receiver":1,"channel":1}]},{"id":"a","layout":"mono","routes":[{"receiver":1,"channel":1}]}]})",
        "used twice");
    rejects(R"({"audio_tracks":[{"id":"a","layout":"mono","language":"de","routes":[{"receiver":1,"channel":1}]}]})", "ISO 639-2");
}

TEST_CASE("coded egress: channel document, PIDs, muxrate, receiver names")
{
    auto const channel = channelFromJson(R"({"id":"cdn2","label":"CDN 2","direction":"egress",
      "srt":{"mode":"caller","remote_host":"127.0.0.1","remote_port":9000},
      "egress":{"source":"coded","video_pid":256,"pmt_pid":4096,
        "streams":[{"receiver":"video"},{"receiver":"audio-1","pid":257},{"receiver":"audio-2","language":"fra","label":"Commentaire"},{"receiver":"audio-16"}]}})",
        nullptr);
    CHECK(channel.egress.source == "coded");
    REQUIRE(channel.egress.streams.size() == 4);
    CHECK(channel.egress.streams[2].label == "Commentaire");
    CHECK(codedStreamPid(channel.egress, 0) == 256);
    CHECK(codedStreamPid(channel.egress, 1) == 257);
    CHECK(codedStreamPid(channel.egress, 2) == 258);
    CHECK(codedStreamPid(channel.egress, 3) == 259);
    // Saved and read back the same; a patch without "streams" keeps them.
    auto const again = channelFromJson(channelToJson(channel, true), nullptr);
    CHECK(channelToJson(again, true) == channelToJson(channel, true));
    auto const patched = channelFromJson(R"({"id":"cdn2","egress":{"pcr_ms":30}})", &channel);
    CHECK(patched.egress.streams.size() == 4);
    CHECK(patched.egress.source == "coded");
    auto const raw = channelFromJson(R"({"id":"tx","direction":"egress"})", nullptr);
    CHECK(raw.egress.source == "raw");
    CHECK(raw.egress.streams.empty());

    Config config;
    config.channels = {channel};
    CHECK_NOTHROW(validateConfig(config));
    auto rejects = [&](std::string const& egress, std::string const& part) {
        Config bad;
        bad.channels = {channelFromJson(R"({"id":"x","direction":"egress","srt":{"mode":"caller","remote_host":"h","remote_port":9000},"egress":)" + egress + "}",
            nullptr)};
        try
        {
            validateConfig(bad);
            FAIL("accepted: " << egress);
        }
        catch (ConfigError const& ex)
        {
            CHECK_MESSAGE(std::string(ex.what()).find(part) != std::string::npos, ex.what());
        }
    };
    rejects(R"({"source":"mixed"})", "egress.source");
    rejects(R"({"source":"coded","streams":[]})", "streams is empty");
    rejects(R"({"source":"coded","streams":[{"receiver":"audio-17"}]})", "receiver must be");
    rejects(R"({"source":"coded","streams":[{"receiver":"audio-1"},{"receiver":"audio-1"}]})", "twice");
    rejects(R"({"source":"coded","streams":[{"receiver":"video"},{"receiver":"audio-1","pid":256}]})", "collide");
    rejects(R"({"source":"coded","streams":[{"receiver":"audio-1","pid":4096}]})", "PMT");
    // Default PIDs are checked too: video_pid + 1 + i reaches the PMT PID.
    rejects(R"({"source":"coded","video_pid":4094,"streams":[{"receiver":"video"},{"receiver":"audio-1"},{"receiver":"audio-2"}]})", "PMT");
    rejects(R"({"source":"coded","video_pid":8190,"streams":[{"receiver":"video"},{"receiver":"audio-1"}]})", "16-8190");

    // 15 Mbit/s at 50 fps: AUs of 37500 bytes in 214 packets; AAC 192k: 512 bytes in 3 packets.
    std::int64_t const big = codedMuxrate({{15000000, 50, true}, {192000, 46.875, false}, {192000, 46.875, false}}, 40);
    double const expected = (50.0 * 215 * 188 * 8 + 2 * 46.875 * 3 * 188 * 8 + 22 * 188 * 8 + 25 * 188 * 8) * 1.02;
    CHECK(big == static_cast<std::int64_t>(std::ceil(expected)));
    CHECK(big > 15384000);
    // 16 AAC tracks at 64 kbit/s: AUs of about 171 bytes need 2 packets each (×1.08 + 300k did not cover it).
    std::vector<CodedRate> small(16, CodedRate{64000, 46.875, false});
    std::int64_t const many = codedMuxrate(small, 40);
    CHECK(many >= static_cast<std::int64_t>(16 * 46.875 * 2 * 188 * 8));
    CHECK(many > static_cast<std::int64_t>(16 * 64000 * 1.08) + 300000);
    CHECK(codedReceiverIndex("video") == 0);
    CHECK(codedReceiverIndex("audio-1") == 1);
    CHECK(codedReceiverIndex("audio-16") == 16);
    CHECK(codedReceiverIndex("audio-0") == -1);
    CHECK(codedReceiverIndex("audio-01") == -1);
    CHECK(codedReceiverIndex("audio-17") == -1);
    CHECK(codedReceiverIndex("audio") == -1);

    auto const ids = makeNmosIds("lab");
    CHECK(ids.codedReceiver(channel, "video") == makeNmosIds("lab").codedReceiver(channel, "video"));
    CHECK(ids.codedReceiver(channel, "video") != ids.codedReceiver(channel, "audio-1"));
    CHECK(ids.codedReceiver(channel, "video") != ids.videoReceiver(channel));
}

TEST_CASE("coded egress: interleaver writes T once every active stream passed it, or after 200 ms")
{
    Interleaver mux(3, 200);
    mux.setActive(0, true);
    mux.setActive(1, true);
    auto au = [](int stream, std::int64_t dtsMs, std::int64_t arrival) {
        QueuedAu q;
        q.stream = stream;
        q.dtsNs = dtsMs * 1000000;
        q.ptsNs = q.dtsNs;
        q.arrivalMs = arrival;
        return q;
    };
    mux.push(au(0, 0, 1000));
    mux.push(au(0, 40, 1000));
    // Stream 1 has not reached 0 yet.
    CHECK_FALSE(mux.pop(1010));
    mux.push(au(1, 21, 1010));
    auto first = mux.pop(1010);
    REQUIRE(first);
    CHECK(first->stream == 0);
    CHECK(first->dtsNs == 0);
    auto second = mux.pop(1010);
    REQUIRE(second);
    CHECK(second->stream == 1);
    // 40 waits for stream 1 to pass 40 …
    CHECK_FALSE(mux.pop(1050));
    // … or for 200 ms.
    auto late = mux.pop(1200);
    REQUIRE(late);
    CHECK(late->dtsNs == 40000000);
    // An inactive stream (2: lost, never seen) holds nobody back.
    mux.push(au(0, 80, 1300));
    mux.push(au(1, 85, 1300));
    auto next = mux.pop(1300);
    REQUIRE(next);
    CHECK(next->stream == 0);
    // An active stream that has sent nothing holds back up to 200 ms.
    mux.setActive(2, true);
    CHECK_FALSE(mux.pop(1301));
    CHECK(mux.pop(1500));
    mux.push(au(1, 90, 1500));
    mux.clear(1);
    CHECK(mux.queued(1) == 0);
}


TEST_CASE("coded: tags normalise h265, AU size is capped")
{
    auto const info = parseCodedTag(R"({"kind":"video","codec":"h265","width":1920,"height":1080})");
    CHECK(info.codec == "hevc");
    Assembler assembler;
    AuHeader h = header(0, true, 0);
    h.size = kMaxAuSize + 1;
    std::uint8_t bytes[kHeaderSize];
    packHeader(h, bytes);
    Fragment fragment;
    fragment.data = bytes;
    fragment.size = sizeof(bytes);
    fragment.complete = false;
    AccessUnit au;
    CHECK(assembler.add(fragment, &au) == Assembler::Result::None);
    CHECK(assembler.counters().badHeaders == 1);
    CHECK(assembler.waitingForSync());
}

TEST_CASE("coded egress: TS filler replays PSI and PCR and pads to the muxrate")
{
    // A PAT, a PMT (PID 4096) and a PCR-carrying packet as the muxer wrote them.
    auto psi = [](int pid, int cc) {
        std::vector<std::uint8_t> p(188, 0xff);
        p[0] = 0x47;
        p[1] = static_cast<std::uint8_t>(0x40 | (pid >> 8));
        p[2] = static_cast<std::uint8_t>(pid & 0xff);
        p[3] = static_cast<std::uint8_t>(0x10 | cc);
        p[4] = 0;                          // pointer
        p[5] = pid == 0 ? 0x00 : 0x02;     // table id
        p[6] = 0xb0;
        p[7] = 13;                         // section length
        return p;
    };
    std::vector<std::uint8_t> out = psi(0, 5);
    auto pmt = psi(4096, 9);
    out.insert(out.end(), pmt.begin(), pmt.end());
    std::vector<std::uint8_t> pcr(188, 0xff);
    pcr[0] = 0x47;
    pcr[1] = 0x01;
    pcr[2] = 0x00; // PID 256
    pcr[3] = 0x30 | 3;
    pcr[4] = 7;
    pcr[5] = 0x10;
    std::int64_t const base = 900000; // 10 s
    pcr[6] = static_cast<std::uint8_t>(base >> 25);
    pcr[7] = static_cast<std::uint8_t>(base >> 17);
    pcr[8] = static_cast<std::uint8_t>(base >> 9);
    pcr[9] = static_cast<std::uint8_t>(base >> 1);
    pcr[10] = static_cast<std::uint8_t>(((base & 1) << 7) | 0x7e);
    pcr[11] = 0;
    out.insert(out.end(), pcr.begin(), pcr.end());
    TsFiller filler(4096, 40);
    // In two pieces that split a packet.
    filler.observe(out.data(), 300, 0);
    filler.observe(out.data() + 300, out.size() - 300, 0);
    CHECK(filler.havePsi());
    CHECK(filler.pcrPid() == 256);
    CHECK(filler.lastPcr() == base * 300);

    std::int64_t const second = 1000000000;
    filler.begin(second);
    std::int64_t const muxrate = 2000000;
    std::size_t bytes = 0;
    int pats = 0;
    int pcrs = 0;
    int nulls = 0;
    int lastPatCc = 5;
    std::int64_t lastPcrValue = 0;
    for (int ms = 0; ms <= 2000; ms += 5)
    {
        auto const chunk = filler.due(second + static_cast<std::int64_t>(ms) * 1000000, muxrate);
        REQUIRE(chunk.size() % 188 == 0);
        bytes += chunk.size();
        // Never more than the muxrate allows by then (no burst).
        CHECK(static_cast<double>(bytes) <= muxrate / 8.0 * ms / 1000.0 + 188 * 6);
        for (std::size_t at = 0; at < chunk.size(); at += 188)
        {
            auto const* p = chunk.data() + at;
            int const pid = ((p[1] & 0x1f) << 8) | p[2];
            if (pid == 0)
            {
                CHECK((p[3] & 0x0f) == (lastPatCc + 1) % 16);
                lastPatCc = p[3] & 0x0f;
                ++pats;
            }
            else if (pid == 256)
            {
                CHECK((p[3] & 0x0f) == 3); // adaptation only: the counter stays
                std::int64_t const b = (static_cast<std::int64_t>(p[6]) << 25) | (p[7] << 17) | (p[8] << 9) | (p[9] << 1) | (p[10] >> 7);
                CHECK(b * 300 > lastPcrValue);
                lastPcrValue = b * 300;
                ++pcrs;
            }
            else if (pid == 0x1fff)
            {
                ++nulls;
            }
        }
    }
    // 2 s at 2 Mbit/s, PAT every 100 ms, PCR every 40 ms; the PCR runs on from 10 s at t = 0 to 13 s at t = 3 s.
    CHECK(std::abs(static_cast<double>(bytes) - 500000.0) < 188 * 2);
    CHECK(pats == 21);
    CHECK(pcrs == 51);
    CHECK(nulls > 2000);
    CHECK(std::abs(static_cast<double>(lastPcrValue) / 27e6 - 13.0) < 0.01);
}

TEST_CASE("encoder document: combinations the encoder cannot open, and the coded tags")
{
    auto rejects = [](std::string const& json, std::string const& part) {
        try
        {
            encoder::parseDocument(json);
            FAIL("accepted: " << json);
        }
        catch (encoder::DocumentError const& ex)
        {
            CHECK_MESSAGE(std::string(ex.what()).find(part) != std::string::npos, ex.what());
        }
    };
    rejects(R"({"video":{"codec":"hevc","profile":"main10"}})", "main10");
    rejects(R"({"video":{"codec":"h264","profile":"baseline","bframes":2}})", "baseline");
    rejects(R"({"video":{"codec":"h264","profile":"baseline","scan":"interlaced","rate":"25"}})", "baseline");
    rejects(R"({"video":{"level":"high"}})", "video.level");
    rejects(R"({"video":{"scan":"interlaced","rate":"50"}})", "\"25\" for 1080i50");
    CHECK_NOTHROW(encoder::parseDocument(R"({"video":{"scan":"interlaced","rate":"25","profile":"main"}})"));
    auto const doc = encoder::parseDocument(R"({"video":{"bframes":2},"audio_tracks":[{"id":"de","routes":[{"receiver":1,"channel":1},{"receiver":1,"channel":2}]}]})");
    auto const video = parseCodedTag(encoder::videoCodedTag(*doc.video));
    CHECK(video.video.bframes == 2);
    CHECK(video.dit == "x-lm:h264-au/v1");
    auto const audio = parseCodedTag(encoder::audioCodedTag(doc.audioTracks[0]));
    CHECK(audio.audio.bitrate == 192000);
    CHECK(audio.audio.trackId == "de");
}

#if SRTGW_WITH_MXL
namespace
{
struct TempDomain
{
    std::string path = tempDomain();
    std::string id = uuidV5(kUuidNamespaceUrl, path);
    ~TempDomain()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

FlowSpec videoSpec(std::string const& seed, std::int64_t grainRate)
{
    FlowSpec spec;
    spec.id = videoFlowId(seed);
    spec.label = "Test video";
    spec.group = seed + ":Test video";
    spec.grainRate = grainRate;
    VideoTag tag;
    tag.bitrate = 15000000;
    spec.codedTag = videoTagJson(tag);
    return spec;
}

// Reads AUs until `count` arrived or nothing came for 200 ms; reopens a replaced flow once.
std::vector<AccessUnit> readAll(Reader& reader, std::string const& domain, std::string const& flow, std::size_t count)
{
    std::vector<AccessUnit> out;
    for (int i = 0; i < 1000 && out.size() < count; ++i)
    {
        AccessUnit au;
        auto const status = reader.read(200000000, au);
        if (status == Reader::Status::Au)
        {
            out.push_back(std::move(au));
        }
        else if (status == Reader::Status::Gone)
        {
            REQUIRE(reader.open(domain, flow));
        }
        else
        {
            break;
        }
    }
    return out;
}
} // namespace

TEST_CASE("coded: MXL round trip (fragmentation, small AU, tags, two readers)")
{
    TempDomain dir;
    MxlDomain domain(dir.path, dir.id, 200000000, true);
    auto const spec = videoSpec("unit-a", 1524);
    Writer writer(domain, spec, kDitH264);
    CHECK(writer.capacity() == 4096);
    CHECK(writer.eventCount() == 304);
    Reader first;
    Reader second;
    REQUIRE(first.open(dir.path, spec.id));
    REQUIRE(second.open(dir.path, spec.id));
    CHECK(first.info().kind == "video");
    CHECK(first.info().video.bitrate == 15000000);
    CHECK(first.label() == "Test video");
    CHECK(first.definition() == writer.definition());

    auto const big = pattern(200 * 1024, 7);
    auto const small = pattern(17, 9);
    std::uint64_t const t0 = 1764500000000000000ULL;
    REQUIRE(writer.write(static_cast<std::int64_t>(t0), t0, kFlagSync | kFlagParameterSets, big.data(), big.size()));
    REQUIRE(writer.write(static_cast<std::int64_t>(t0 + 20000000), t0 + 20000000, 0, small.data(), small.size()));
    REQUIRE(writer.write(static_cast<std::int64_t>(t0 + 40000000), t0 + 40000000, kFlagSubstitute, nullptr, 0));
    CHECK(writer.stats().entries == (200 * 1024 + 32 + 4095) / 4096 + 2);

    for (Reader* reader : {&first, &second})
    {
        auto const aus = readAll(*reader, dir.path, spec.id, 3);
        REQUIRE(aus.size() == 3);
        CHECK(aus[0].data == big);
        CHECK(aus[0].header.sync());
        CHECK(aus[0].header.parameterSets());
        CHECK(aus[0].header.discontinuity());
        CHECK(aus[0].header.sequence == 0);
        CHECK(aus[0].dtsNs == t0);
        CHECK(aus[0].header.ptsNs == static_cast<std::int64_t>(t0));
        CHECK(aus[1].data == small);
        CHECK_FALSE(aus[1].header.discontinuity());
        CHECK(aus[1].header.sequence == 1);
        CHECK(aus[2].data.empty());
        CHECK(aus[2].header.substitute());
        CHECK(reader->counters().aus == 3);
        AccessUnit none;
        CHECK(reader->read(10000000, none) == Reader::Status::Timeout);
    }
}

TEST_CASE("coded: MXL overrun resyncs at the next sync point")
{
    TempDomain dir;
    MxlDomain domain(dir.path, dir.id, 200000000, true);
    // 100/s at 200 ms: 20 entries.
    auto const spec = videoSpec("unit-b", 100);
    Writer writer(domain, spec, kDitH264);
    REQUIRE(writer.eventCount() == 20);
    Reader reader;
    REQUIRE(reader.open(dir.path, spec.id));
    auto const data = pattern(5000, 3); // 2 entries each
    std::uint64_t t = 1764500000000000000ULL;
    for (int i = 0; i < 40; ++i)
    {
        REQUIRE(writer.write(static_cast<std::int64_t>(t), t, i % 8 == 0 ? kFlagSync : 0, data.data(), data.size()));
        t += 20000000;
    }
    auto const aus = readAll(reader, dir.path, spec.id, 40);
    CHECK(reader.counters().overruns >= 1);
    REQUIRE_FALSE(aus.empty());
    CHECK(aus.front().header.sync());
    CHECK(aus.front().header.sequence % 8 == 0);
    for (std::size_t i = 1; i < aus.size(); ++i)
    {
        CHECK(aus[i].header.sequence == aus[i - 1].header.sequence + 1);
        CHECK(aus[i].data == data);
    }
    CHECK(aus.back().header.sequence == 39);
}

TEST_CASE("coded: MXL sequence gap and writer restart")
{
    TempDomain dir;
    MxlDomain domain(dir.path, dir.id, 200000000, true);
    auto const spec = videoSpec("unit-c", 1524);
    auto const data = pattern(1000, 5);
    std::uint64_t t = 1764500000000000000ULL;
    Reader reader;
    {
        Writer writer(domain, spec, kDitH264);
        REQUIRE(reader.open(dir.path, spec.id));
        for (int i = 0; i < 4; ++i)
        {
            REQUIRE(writer.write(static_cast<std::int64_t>(t), t, i == 0 ? kFlagSync : 0, data.data(), data.size()));
            t += 20000000;
        }
        writer.skipSequence(2);
        // AUs 6 and 7 follow the gap: dropped until the sync point at 8.
        for (int i = 0; i < 4; ++i)
        {
            REQUIRE(writer.write(static_cast<std::int64_t>(t), t, i == 2 ? kFlagSync : 0, data.data(), data.size()));
            t += 20000000;
        }
        auto const aus = readAll(reader, dir.path, spec.id, 6);
        REQUIRE(aus.size() == 6);
        CHECK(aus[3].header.sequence == 3);
        CHECK(aus[4].header.sequence == 8);
        CHECK(aus[5].header.sequence == 9);
        CHECK(reader.counters().sequenceGaps == 1);
        CHECK(reader.counters().dropped == 2);
    }
    // A writer that starts again (the reader kept the flow) begins at sequence 0 with the
    // discontinuity flag.
    {
        Writer again(domain, spec, kDitH264);
        for (int i = 0; i < 3; ++i)
        {
            REQUIRE(again.write(static_cast<std::int64_t>(t), t, i == 0 ? kFlagSync : 0, data.data(), data.size()));
            t += 20000000;
        }
        auto const aus = readAll(reader, dir.path, spec.id, 3);
        REQUIRE(aus.size() == 3);
        CHECK(aus[0].header.sequence == 0);
        CHECK(aus[0].header.discontinuity());
        CHECK(aus[2].header.sequence == 2);
    }
    // Other settings (another grain rate and tag) replace the flow: the reader sees it gone.
    auto changed = spec;
    changed.grainRate = 3000;
    {
        auto doomed = std::make_unique<Writer>(domain, changed, kDitH264);
        AccessUnit au;
        CHECK(reader.read(50000000, au) == Reader::Status::Gone);
        REQUIRE(reader.open(dir.path, spec.id));
        REQUIRE(doomed->write(static_cast<std::int64_t>(t), t, kFlagSync, data.data(), data.size()));
        auto const after = readAll(reader, dir.path, spec.id, 1);
        REQUIRE(after.size() == 1);
        CHECK(after[0].header.discontinuity());
    }
}

TEST_CASE("coded: handover, a second writer follows the first one's last AU")
{
    TempDomain dir;
    MxlDomain old(dir.path, dir.id, 200000000, true);
    // The new process: its own MXL instance (one instance reuses its writer handle).
    MxlDomain next(dir.path, dir.id, 200000000, false);
    auto const spec = videoSpec("unit-h", 1524);
    auto const data = pattern(5000, 7);
    std::uint64_t t = 1764500000000000000ULL;
    Writer a(old, spec, kDitH264);
    Reader reader;
    REQUIRE(reader.open(dir.path, spec.id));
    for (int i = 0; i < 3; ++i)
    {
        REQUIRE(a.write(static_cast<std::int64_t>(t), t, i == 0 ? kFlagSync : 0, data.data(), data.size()));
        t += 20000000;
    }
    // A standby never replaces a flow of another definition: it refuses it.
    auto other = spec;
    other.grainRate = 3000;
    CHECK_THROWS(Writer(next, other, kDitH264, true));
    Writer b(next, spec, kDitH264, true);
    // B's first AU (the IDR at the switch) waits for A's last one (the AU at t).
    std::uint64_t const last = t;
    b.follow(last, 5000);
    REQUIRE(b.write(static_cast<std::int64_t>(t + 20000000), t + 20000000, kFlagSync | kFlagParameterSets, data.data(), data.size()));
    CHECK(b.waiting());
    REQUIRE(a.write(static_cast<std::int64_t>(t), t, 0, data.data(), data.size()));
    REQUIRE(b.write(static_cast<std::int64_t>(t + 40000000), t + 40000000, 0, data.data(), data.size()));
    CHECK_FALSE(b.waiting());
    CHECK(b.followResult() == "followed");
    auto const aus = readAll(reader, dir.path, spec.id, 6);
    REQUIRE(aus.size() == 6);
    for (std::size_t i = 0; i < aus.size(); ++i)
    {
        CHECK(aus[i].header.sequence == i);
        CHECK(aus[i].header.ptsNs == static_cast<std::int64_t>(1764500000000000000ULL + i * 20000000));
    }
    CHECK(aus[4].header.sync());
    CHECK_FALSE(aus[4].header.discontinuity());
    CHECK(reader.counters().sequenceGaps == 0);
    CHECK(reader.counters().dropped == 0);
    // Nobody commits the AU it waits for: it writes after the timeout.
    MxlDomain third(dir.path, dir.id, 200000000, false);
    Writer c(third, spec, kDitH264, true);
    c.follow(t + 1000000000, 0);
    REQUIRE(c.write(static_cast<std::int64_t>(t + 60000000), t + 60000000, kFlagSync, data.data(), data.size()));
    CHECK(c.followResult() == "timeout");
}
#endif

TEST_CASE("encoder document: A/V delays, live signature, history check")
{
    auto const doc = encoder::parseDocument(R"({
      "video": {"rate": "50", "delay_ms": 30},
      "audio_tracks": [
        {"id": "de", "routes": [{"receiver": 1, "channel": 1}, {"receiver": 1, "channel": 2}], "delay_ms": 80},
        {"id": "en", "routes": [{"receiver": 2, "channel": 1}, {"receiver": 2, "channel": 2}]}
      ]})");
    REQUIRE(doc.video);
    CHECK(doc.video->delayMs == 30);
    CHECK(doc.audioTracks[0].delayMs == 80);
    CHECK(doc.audioTracks[1].delayMs == 0);
    CHECK(encoder::videoDelayFrames(doc) == 2);
    // 80 ms + the video's 10 ms excess; the other track gets the excess only.
    CHECK(encoder::trackDelaySamples(doc, doc.audioTracks[0]) == 90 * 48);
    CHECK(encoder::trackDelaySamples(doc, doc.audioTracks[1]) == 10 * 48);
    auto const again = encoder::parseDocument(encoder::documentJson(doc));
    CHECK(again.video->delayMs == 30);
    CHECK(again.audioTracks[0].delayMs == 80);

    auto other = doc;
    other.video->delayMs = 0;
    other.audioTracks[0].delayMs = 0;
    CHECK(encoder::videoJson(*other.video, false) == encoder::videoJson(*doc.video, false));
    CHECK(encoder::trackJson(other.audioTracks[0], false) == encoder::trackJson(doc.audioTracks[0], false));
    CHECK(encoder::videoJson(*other.video) != encoder::videoJson(*doc.video));

    CHECK(encoder::delayProblem(doc, 1000000000).empty());
    auto deep = doc;
    deep.audioTracks[0].delayMs = 950;
    CHECK_FALSE(encoder::delayProblem(deep, 1000000000).empty());
    CHECK(encoder::delayProblem(deep, 2000000000).empty());

    CHECK_THROWS_AS(encoder::parseDocument(R"({"video":{"delay_ms":-1}})"), encoder::DocumentError);
    CHECK_THROWS_AS(encoder::parseDocument(R"({"video":{"delay_ms":1001}})"), encoder::DocumentError);
    CHECK_THROWS_AS(encoder::parseDocument(R"({"audio_tracks":[{"id":"a","layout":"mono","routes":[{"receiver":1,"channel":1}],"delay_ms":"x"}]})"),
        encoder::DocumentError);
}

TEST_CASE("FLV: an ADTS header becomes the AudioSpecificConfig, its length is stripped")
{
    // AAC-LC, 48 kHz, stereo, no CRC, frame of 300 bytes.
    std::vector<std::uint8_t> frame(300, 0x11);
    unsigned const length = 300;
    frame[0] = 0xFF;
    frame[1] = 0xF1;
    frame[2] = static_cast<std::uint8_t>((1u << 6) | (3u << 2) | (2u >> 2));
    frame[3] = static_cast<std::uint8_t>(((2u & 3u) << 6) | ((length >> 11) & 3u));
    frame[4] = static_cast<std::uint8_t>((length >> 3) & 0xFFu);
    frame[5] = static_cast<std::uint8_t>(((length & 7u) << 5) | 0x1Fu);
    frame[6] = 0xFC;
    AdtsHeader adts;
    REQUIRE(parseAdts(frame.data(), frame.size(), &adts));
    CHECK(adts.headerBytes == 7);
    CHECK(adts.objectType == 2);
    CHECK(adts.channelConfig == 2);
    CHECK(adts.frameBytes == 300);
    CHECK(adtsSampleRate(adts.frequencyIndex) == 48000);
    // 00010 0011 0010 000 = 0x11 0x90 (AAC-LC, 48 kHz, stereo)
    CHECK(audioSpecificConfig(adts) == std::vector<std::uint8_t>{0x11, 0x90});
    CHECK_FALSE(parseAdts(frame.data(), 200, &adts)); // shorter than the frame
    frame[0] = 0x00;
    CHECK_FALSE(parseAdts(frame.data(), frame.size(), &adts));
}

TEST_CASE("FLV: the parameter sets of an IDR, Annex B")
{
    // H.264: AUD, SPS, PPS (3-byte start code), IDR slice.
    std::vector<std::uint8_t> const au = {0, 0, 0, 1, 0x09, 0xF0, 0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0xAC, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80,
        0, 0, 0, 1, 0x65, 0x88, 0x84, 0x00};
    std::vector<std::uint8_t> const sets = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0xAC, 0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80};
    CHECK(annexBParameterSets("h264", au.data(), au.size()) == sets);
    // A P frame has none.
    std::vector<std::uint8_t> const p = {0, 0, 0, 1, 0x41, 0x9A, 0x20};
    CHECK(annexBParameterSets("h264", p.data(), p.size()).empty());
    // HEVC: VPS (32), SPS (33), PPS (34), IDR_W_RADL (19).
    std::vector<std::uint8_t> const hevc = {0, 0, 0, 1, 0x40, 0x01, 0x0C, 0, 0, 0, 1, 0x42, 0x01, 0x01, 0, 0, 0, 1, 0x44, 0x01, 0xC1, 0, 0, 0, 1, 0x26, 0x01, 0xAF};
    std::vector<std::uint8_t> const hevcSets = {0, 0, 0, 1, 0x40, 0x01, 0x0C, 0, 0, 0, 1, 0x42, 0x01, 0x01, 0, 0, 0, 1, 0x44, 0x01, 0xC1};
    CHECK(annexBParameterSets("hevc", hevc.data(), hevc.size()) == hevcSets);
}
