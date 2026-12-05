#include "ac658_frame.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_fails = 0;

void Expect(bool ok, const char* what)
{
    if (ok)
        return;
    std::fprintf(stderr, "FAIL %s\n", what);
    ++g_fails;
}

void TestCrc()
{
    const uint8_t text[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    const uint16_t crc   = Rv1106::Ac658::Crc16CcittFalse(text, sizeof(text));
    Expect(crc == 0x29B1, "crc16 ccitt-false of 123456789 is 0x29B1");

    using namespace Rv1106::Ac658;
    Frame frame;
    frame.cmd     = kCmdPing;
    frame.seq     = 1;
    frame.payload = {0x11};
    uint8_t     raw[kFrameSize];
    std::string err;
    Expect(Encode(frame, raw, &err), "encode frame for crc placement");
    const uint16_t over = Crc16CcittFalse(raw, kFrameSize - kCrcSize);
    Expect(raw[kHeaderSize + 1] == 0, "unused data bytes stay zero");
    Expect(raw[62] == static_cast<uint8_t>(over >> 8) && raw[63] == static_cast<uint8_t>(over & 0xFF),
           "crc of header+data stored big endian");
}

void TestRoundTrip()
{
    using namespace Rv1106::Ac658;
    Frame in;
    in.cmd     = kCmdPing;
    in.seq     = 0x1234;
    in.payload = {0x10, 0x20, 0x30};
    uint8_t   raw[kFrameSize];
    std::string err;
    Expect(Encode(in, raw, &err), "encode ping");
    Expect(raw[0] == kMagic0 && raw[1] == kMagic1, "magic");
    Expect(raw[4] == 0x12 && raw[5] == 0x34, "seq big endian");
    Expect(raw[6] == 0x00 && raw[7] == 0x03, "len big endian");
    Frame out;
    Expect(Decode(raw, &out, &err), "decode ping");
    Expect(out.cmd == kCmdPing && out.seq == 0x1234, "decoded header");
    Expect(out.payload == in.payload, "decoded payload");

    raw[8] ^= 0x01;
    Expect(!Decode(raw, &out, &err), "flipped payload byte rejected");
    Expect(err == "bad crc", "crc error text");

    raw[8] ^= 0x01;
    raw[0] = 0x00;
    Expect(!Decode(raw, &out, &err) && err == "bad magic", "bad magic");

    in.payload.assign(55, 0xAB);
    Expect(!Encode(in, raw, &err) && err == "payload longer than 54", "len 55 rejected");

    in.version = 2;
    in.payload.clear();
    Expect(!Encode(in, raw, &err), "version 2 rejected");
}

void TestBulk()
{
    using namespace Rv1106::Ac658;
    std::vector<uint8_t> data(100);
    for (std::size_t i = 0; i < data.size(); ++i)
        data[i] = static_cast<uint8_t>(i + 1);

    std::string err;
    const auto chunks = SplitBulk(7, data.data(), data.size(), &err);
    Expect(chunks.size() == 3, "100 bytes -> 3 chunks");
    Expect(chunks[0].data.size() == kBulkDataMax && chunks[2].data.size() == 100 - 2 * kBulkDataMax,
           "chunk sizes");
    Expect((chunks[0].flags & kBulkFlagLast) == 0, "first not last");
    Expect((chunks[2].flags & kBulkFlagLast) != 0, "third is last");
    Expect(chunks[1].index == 1 && chunks[1].count == 3 && chunks[1].msg_id == 7, "bulk header");

    std::vector<uint8_t> back;
    Expect(ReassembleBulk(chunks, &back, &err), "reassemble");
    Expect(back == data, "reassembled bytes");

    auto broken = chunks;
    broken.pop_back();
    Expect(!ReassembleBulk(broken, &back, &err), "missing chunk rejected");

    std::vector<uint8_t> payload;
    Expect(EncodeBulkPayload(chunks[0], &payload, &err), "encode bulk payload");
    Expect(payload.size() == kBulkHdrSize + kBulkDataMax, "bulk payload fits in 54");
    Frame frame;
    frame.cmd     = kCmdBulk;
    frame.seq     = 9;
    frame.payload = payload;
    uint8_t raw[kFrameSize];
    Expect(Encode(frame, raw, &err), "bulk frame encode");
    Frame decoded;
    Expect(Decode(raw, &decoded, &err), "bulk frame decode");
    BulkChunk chunk;
    Expect(DecodeBulkPayload(decoded.payload.data(), decoded.payload.size(), &chunk, &err), "bulk decode");
    Expect(chunk.index == 0 && chunk.data == chunks[0].data, "bulk chunk restored");

    const auto empty = SplitBulk(1, nullptr, 0, &err);
    Expect(empty.size() == 1 && (empty[0].flags & kBulkFlagLast) && empty[0].data.empty(), "empty bulk");
    Expect(ReassembleBulk(empty, &back, &err) && back.empty(), "empty reassemble");
}

void TestReply()
{
    using namespace Rv1106::Ac658;
    static_assert(kDefaultSpeedHz == 100000, "default spi clock is 100 kHz");
    static_assert(kMinCsGapMs == 1, "min gap between CS transactions is 1 ms");
    static_assert((kCmdPing | kCmdReplyBit) == 0x81, "PING reply cmd is 0x81");

    auto encode = [](uint8_t cmd, uint16_t seq, std::vector<uint8_t> payload) {
        Frame frame;
        frame.cmd     = cmd;
        frame.seq     = seq;
        frame.payload = std::move(payload);
        uint8_t raw[kFrameSize];
        std::string err;
        Expect(Encode(frame, raw, &err), "encode reply fixture");
        return std::vector<uint8_t>(raw, raw + kFrameSize);
    };

    std::string err;
    const auto ok = encode(static_cast<uint8_t>(kCmdPing | kCmdReplyBit), 7, {});
    const RxResult matched = InterpretRx(ok.data(), 7, kCmdPing, true, &err);
    Expect(matched.action == RxAction::kAccept, "ping reply 0x81 same seq");

    const RxResult bad_seq = InterpretRx(ok.data(), 8, kCmdPing, true, &err);
    Expect(bad_seq.action == RxAction::kMismatch, "seq mismatch");

    const auto wrong_cmd = encode(kCmdPing, 7, {});
    Expect(InterpretRx(wrong_cmd.data(), 7, kCmdPing, true, &err).action == RxAction::kMismatch,
           "cmd without reply bit");

    const auto empty = encode(kCmdEmpty, 7, {});
    Expect(InterpretRx(empty.data(), 7, kCmdPing, true, &err).action == RxAction::kIgnoreEmpty, "empty cmd 0");

    const auto errf = encode(kCmdError, 7, {0x2A});
    const RxResult logged = InterpretRx(errf.data(), 7, kCmdPing, true, &err);
    Expect(logged.action == RxAction::kLogError && logged.has_error_code && logged.error_code == 0x2A,
           "error frame code 0x2A");

    const RxResult err_seq = InterpretRx(errf.data(), 9, kCmdPing, true, &err);
    Expect(err_seq.action == RxAction::kMismatch && err_seq.has_error_code && err_seq.error_code == 0x2A,
           "error frame seq mismatch still keeps code");

    auto broken = ok;
    broken[8] ^= 0x01;
    const RxResult crc = InterpretRx(broken.data(), 7, kCmdPing, true, &err);
    Expect(crc.action == RxAction::kDiscardCrc && err == "bad crc", "crc error is discard, not link down");

    broken[0] = 0x00;
    Expect(InterpretRx(broken.data(), 7, kCmdPing, true, &err).action == RxAction::kDiscardOther, "bad magic");

    const RxResult first = InterpretRx(ok.data(), 0, 0, false, &err);
    Expect(first.action == RxAction::kNoRequest, "first slot is not matched");
}

void TestPubAndStatus()
{
    using namespace Rv1106::Ac658;
    static_assert(kPubMax == 2048, "reassembled pub cap is 2048");
    static_assert(kTopicMax == 63, "topic cap is 63");
    static_assert(kStatusSize == 16, "status is 16 bytes");
    Expect(std::strcmp(kDefaultTopic, "watch/ab5682c/data") == 0, "default topic");

    std::string err;
    std::vector<uint8_t> body;
    Expect(BuildPubBody("", "in=1 out=2", &body, &err), "default topic body");
    Expect(body.size() == 11 && body[0] == 0 && std::memcmp(body.data() + 1, "in=1 out=2", 10) == 0,
           "data[0]=0 then payload");

    Expect(BuildPubBody("ab", "hi", &body, &err), "explicit topic");
    const uint8_t explicit_body[] = {2, 'a', 'b', 'h', 'i'};
    Expect(body.size() == sizeof(explicit_body) && std::memcmp(body.data(), explicit_body, sizeof(explicit_body)) == 0,
           "topic length, topic, payload");

    Expect(BuildPubBody("ab", "", &body, &err) && body.size() == 3 && body[0] == 2, "topic and empty payload");
    Expect(BuildPubBody("", "", &body, &err) && body.empty(), "empty pub is len 0");

    Expect(!BuildPubBody("", "say \"hi\"", &body, &err) && body.empty(), "quote rejected");
    Expect(!BuildPubBody("a\\b", "x", &body, &err), "backslash rejected");
    Expect(!BuildPubBody("", std::string(1, '\n'), &body, &err), "newline rejected");
    Expect(!BuildPubBody("", std::string(1, 0x7F), &body, &err), "del rejected");
    Expect(BuildPubBody("", " ~", &body, &err), "space and tilde allowed");

    const std::string topic63(63, 'a');
    Expect(BuildPubBody(topic63, "x", &body, &err) && body.size() == 65 && body[0] == 63, "topic 63 ok");
    Expect(!BuildPubBody(std::string(64, 'b'), "x", &body, &err) && err == "topic longer than 63", "topic 64 rejected");

    std::vector<Frame> frames;
    Expect(PlanPublish("", "in=1 out=2", 3, &frames, &err) && frames.size() == 1 && frames[0].cmd == kCmdPub,
           "short text is one PUB");
    Expect(frames[0].payload.size() == 11 && frames[0].payload[0] == 0, "short pub uses default topic");

    const std::string long_payload(80, 'p');
    Expect(PlanPublish("", long_payload, 4, &frames, &err) && frames.size() > 1, "body over 54 becomes BULK");
    Expect(frames[0].cmd == kCmdBulk && frames.back().cmd == kCmdBulk, "bulk commands");
    std::vector<BulkChunk> chunks;
    for (const auto& frame : frames) {
        BulkChunk chunk;
        Expect(DecodeBulkPayload(frame.payload.data(), frame.payload.size(), &chunk, &err), "decode planned chunk");
        chunks.push_back(std::move(chunk));
    }
    std::vector<uint8_t> joined;
    Expect(ReassembleBulk(chunks, &joined, &err), "planned bulk reassembles");
    Expect(BuildPubBody("", long_payload, &body, &err) && joined == body, "bulk bytes are the pub body");

    auto dup = chunks;
    dup.push_back(chunks.front());
    Expect(ReassembleBulk(dup, &joined, &err) && joined == body, "identical duplicate chunk ignored");
    dup.back().data[0] ^= 0x01;
    Expect(!ReassembleBulk(dup, &joined, &err) && err == "duplicate bulk index differs" && joined.empty(),
           "conflicting duplicate voids the message");

    std::vector<uint8_t> cap(kPubMax, 0x21);
    const auto capped = SplitBulk(1, cap.data(), cap.size(), &err);
    Expect(!capped.empty(), "2048 splits");
    Expect(ReassembleBulk(capped, &joined, &err) && joined == cap, "2048 reassembles");
    Expect(SplitBulk(1, cap.data(), kPubMax + 1, &err).empty() && err == "bulk longer than 2048", "2049 split rejected");

    std::vector<BulkChunk> too_big;
    const uint16_t too_count = 43;
    for (uint16_t i = 0; i < too_count; ++i) {
        BulkChunk chunk;
        chunk.msg_id = 1;
        chunk.index  = i;
        chunk.count  = too_count;
        chunk.data.assign(kBulkDataMax, 0x21);
        if (i + 1 == too_count)
            chunk.flags = kBulkFlagLast;
        too_big.push_back(std::move(chunk));
    }
    Expect(!ReassembleBulk(too_big, &joined, &err) && err == "bulk reassembled longer than 2048",
           "2064 byte reassembly rejected");

    const uint8_t raw_status[kStatusSize] = {
        5, 1, 18, 99,
        0x01, 0x02,
        0x00, 0x03,
        0x00, 0x04,
        0x00, 0x05,
        0xFF, 0xFF,
        2, 0x01,
    };
    Status st;
    Expect(ParseStatus(raw_status, sizeof(raw_status), &st, &err), "parse status");
    Expect(st.link == 5 && std::strcmp(LinkName(st.link), "mqtt-up") == 0, "status link");
    Expect(st.mqtt_up == 1 && st.csq_rssi == 18 && st.csq_ber == 99, "status mqtt and csq");
    Expect(st.frames_ok == 0x0102 && st.frames_size == 3 && st.crc_errors == 4 && st.header_errors == 5,
           "status counters big endian");
    Expect(st.drops == 0xFFFF && st.down_queued == 2 && st.flags == 0x01, "status drops down flags");
    Expect(!ParseStatus(raw_status, 15, &st, &err) && err == "status length not 16", "status 15 rejected");
    Expect(!ParseStatus(raw_status, 0, &st, &err), "status empty rejected");

    Expect(std::strcmp(ErrorName(kErrBadCmd), "BAD_CMD") == 0, "err 1");
    Expect(std::strcmp(ErrorName(kErrBadLen), "BAD_LEN") == 0, "err 2");
    Expect(std::strcmp(ErrorName(kErrBusy), "BUSY") == 0, "err 3");
    Expect(std::strcmp(ErrorName(kErrBulk), "BULK") == 0, "err 4");
    Expect(std::strcmp(ErrorName(kErrTooBig), "TOO_BIG") == 0, "err 5");
    Expect(std::strcmp(ErrorName(kErrParam), "PARAM") == 0, "err 6");
    Expect(std::strcmp(ErrorName(0), "UNKNOWN") == 0, "err 0");

    static_assert(kDefaultPubGapMs == 350, "default pub gap is 350ms");
    static_assert(kPubBusyBackoffMs == 100, "busy retry backoff is 100ms");
    Expect(PubRestartWaitMs(350, 0, false, false, 0) == 0, "first pub waits 0");
    Expect(PubRestartWaitMs(350, 0, true, false, 0) == 350, "just accepted waits full gap");
    Expect(PubRestartWaitMs(350, 349, true, false, 0) == 1, "349ms since accept");
    Expect(PubRestartWaitMs(350, 350, true, false, 0) == 0, "350ms since accept");
    Expect(PubRestartWaitMs(350, 1000, true, false, 0) == 0, "gap already elapsed");
    Expect(PubRestartWaitMs(500, 100, true, false, 0) == 400, "configured gap 500");
    Expect(PubRestartWaitMs(0, 0, true, false, 0) == 0, "gap 0 disables spacing");
    Expect(PubRestartWaitMs(350, 0, true, true, 0) == 100, "busy retry ignores the 350 gap");
    Expect(PubRestartWaitMs(350, 0, true, true, 40) == 60, "busy backoff remaining");
    Expect(PubRestartWaitMs(350, 0, false, true, 100) == 0, "busy backoff elapsed");
    Expect(PubRestartWaitMs(350, 0, false, true, 150) == 0, "busy backoff already past");
}

void TestEcho()
{
    using namespace Rv1106::Ac658;
    const uint8_t rot0[] = {0xA1, 0xB2, 0xC3, 0xD4};
    const uint8_t rot1[] = {0xB2, 0xC3, 0xD4, 0xA1};
    const uint8_t rot2[] = {0xC3, 0xD4, 0xA1, 0xB2};
    const uint8_t rot3[] = {0xD4, 0xA1, 0xB2, 0xC3};
    const uint8_t longp[] = {0xA1, 0xB2, 0xC3, 0xD4, 0xA1, 0xB2};
    const uint8_t bad[]  = {0xA1, 0xB2, 0xC3, 0xD5};
    const uint8_t z[]    = {0x00, 0x00, 0x00, 0x00};
    const uint8_t f[]    = {0xFF, 0xFF, 0xFF, 0xFF};
    Expect(IsDemoEcho(rot0, 4), "phase 0");
    Expect(IsDemoEcho(rot1, 4), "phase 1");
    Expect(IsDemoEcho(rot2, 4), "phase 2");
    Expect(IsDemoEcho(rot3, 4), "phase 3");
    Expect(IsDemoEcho(longp, 6), "longer rotation");
    Expect(!IsDemoEcho(bad, 4), "broken pattern");
    Expect(!IsDemoEcho(z, 4), "all zero");
    Expect(!IsDemoEcho(f, 4), "all ff");
    Expect(!IsDemoEcho(nullptr, 0), "empty");
    Expect(std::memcmp(kDemoTx, "\x9F\x00\x01\x00", 4) == 0, "demo tx bytes");
}

}  // namespace

int main()
{
    TestCrc();
    TestRoundTrip();
    TestBulk();
    TestReply();
    TestPubAndStatus();
    TestEcho();
    if (g_fails) {
        std::fprintf(stderr, "%d failed\n", g_fails);
        return 1;
    }
    std::printf("ac658 frame tests ok\n");
    return 0;
}
