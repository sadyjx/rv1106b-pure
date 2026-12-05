#include "ac658_v2.hpp"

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

std::vector<uint8_t> XferBody(uint16_t tx_ack, uint16_t rx_off, uint16_t rx_avail, const std::string& data)
{
    std::vector<uint8_t> body(7 + data.size(), 0);
    body[0] = 0;
    body[1] = static_cast<uint8_t>(tx_ack >> 8);
    body[2] = static_cast<uint8_t>(tx_ack);
    body[3] = static_cast<uint8_t>(rx_off >> 8);
    body[4] = static_cast<uint8_t>(rx_off);
    body[5] = static_cast<uint8_t>(rx_avail >> 8);
    body[6] = static_cast<uint8_t>(rx_avail);
    if (!data.empty())
        std::memcpy(body.data() + 7, data.data(), data.size());
    return body;
}

void TestFrame()
{
    using namespace Rv1106::Ac658::V2;
    const uint8_t text[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    Expect(Rv1106::Ac658::Crc16CcittFalse(text, sizeof text) == 0x29B1, "crc 123456789");

    uint8_t raw[kFrameSize];
    Expect(Encode(kCmdPing, 0x1234, nullptr, 0, raw), "encode ping");
    Expect(raw[0] == 0xA5 && raw[1] == 0x5A && raw[2] == 2, "v2 magic and version");
    Expect(raw[3] == kCmdPing && raw[4] == 0x12 && raw[5] == 0x34, "ping header");
    Expect(raw[6] == 0 && raw[7] == 0, "empty len");
    Expect(Rv1106::Ac658::Crc16CcittFalse(raw, 62) == static_cast<uint16_t>((raw[62] << 8) | raw[63]),
           "crc covers 0..61");

    Frame frame;
    Expect(Decode(raw, &frame) && frame.cmd == kCmdPing && frame.seq == 0x1234 && frame.payload.empty(),
           "decode ping");
    raw[2] = 1;
    Expect(!Decode(raw, &frame), "version 1 rejected");
    raw[2] = 2;
    raw[10] ^= 0x01;
    Expect(!Decode(raw, &frame), "bad crc rejected");

    const uint8_t pay[] = {0x10, 0x20};
    Expect(Encode(kCmdXfer, 7, pay, 2, raw), "encode xfer");
    Expect(Decode(raw, &frame) && frame.payload.size() == 2 && frame.payload[0] == 0x10, "xfer payload");
    Expect(!Encode(kCmdXfer, 1, pay, 55, raw), "len 55 rejected");
}

void TestOffsets()
{
    using namespace Rv1106::Ac658::V2;
    Stream st;
    uint8_t body[kPayloadMax];
    st.SetTx("Hello");
    Expect(st.FillXfer(body) == 9, "xfer len is 4 plus 5");
    Expect(body[0] == 0 && body[1] == 0 && body[2] == 0 && body[3] == 0, "offsets start at 0");
    Expect(std::memcmp(body + 4, "Hello", 5) == 0, "tx bytes follow the header");

    auto ack = XferBody(3, 0, 0, "");
    Expect(st.ApplyXfer(ack.data(), ack.size()), "ack applies");
    Expect(st.tx_sent() == 3 && st.txq() == "lo", "tx_ack drops the confirmed prefix");
    Expect(st.FillXfer(body) == 6 && body[0] == 0 && body[1] == 3, "next tx_off is tx_sent");

    auto same = XferBody(3, 0, 0, "");
    Expect(st.ApplyXfer(same.data(), same.size()) && st.txq() == "lo" && st.tx_sent() == 3,
           "unchanged tx_ack keeps the queue");

    auto behind = XferBody(1, 0, 0, "");
    Expect(st.ApplyXfer(behind.data(), behind.size()) && st.tx_sent() == 3 && st.txq() == "lo",
           "backward tx_ack does not rewind");

    st.Clear();
    st.SetTx("abcdef");
    st.set_tx_sent(65534);
    auto wrapped = XferBody(2, 0, 0, "");
    Expect(st.ApplyXfer(wrapped.data(), wrapped.size()), "wrapped ack applies");
    Expect(st.tx_sent() == 2 && st.txq() == "ef", "ack across 65535 drops four bytes");

    st.Clear();
    auto all = XferBody(0, 0, 10, "ABCDEFGHIJ");
    Expect(st.ApplyXfer(all.data(), all.size()) && st.rxq() == "ABCDEFGHIJ" && st.rx_expect() == 10,
           "rx_off equal to expect takes the whole chunk");

    auto overlap = XferBody(0, 6, 0, "GHIJklmnop");
    Expect(st.ApplyXfer(overlap.data(), overlap.size()) && st.rxq() == "ABCDEFGHIJklmnop" && st.rx_expect() == 16,
           "overlap keeps only the new tail");

    auto dup = XferBody(0, 0, 0, "ABCDEFGHIJ");
    Expect(st.ApplyXfer(dup.data(), dup.size()) && st.rxq() == "ABCDEFGHIJklmnop" && st.rx_expect() == 16,
           "chunk entirely behind expect is ignored");

    auto gap = XferBody(0, 30, 0, "zzzzz");
    Expect(st.ApplyXfer(gap.data(), gap.size()) && st.rx_expect() == 16 && st.rxq().size() == 16,
           "gap drops the whole chunk");

    st.Clear();
    st.set_rx_expect(65534);
    auto wrap_rx = XferBody(0, 65532, 0, "wxyz01");
    Expect(st.ApplyXfer(wrap_rx.data(), wrap_rx.size()) && st.rxq() == "yz01" && st.rx_expect() == 2,
           "rx overlap wraps past 65535");

    Expect(!st.ApplyXfer(all.data(), 6), "short xfer reply is ignored");
}

void TestFlush()
{
    using namespace Rv1106::Ac658::V2;
    uint8_t req[6];
    FlushRequest(req, 0x25CDD8FBu);
    Expect(req[0] == kCtrlFlush && req[1] == 0x07, "flush clears both streams and zeroes offsets");
    Expect(req[2] == 0x25 && req[3] == 0xCD && req[4] == 0xD8 && req[5] == 0xFB, "flush session is big-endian");
    uint8_t again[6];
    FlushRequest(again, 0x25CDD8FBu);
    Expect(std::memcmp(req, again, 6) == 0, "same session id encodes the same request");
    uint8_t zero[6];
    FlushRequest(zero, 0);
    Expect(zero[0] == kCtrlFlush && zero[1] == 0x07 && zero[2] == 0 && zero[3] == 0 && zero[4] == 0 && zero[5] == 1,
           "session 0 is rewritten to 1");

    uint16_t tx = 9;
    uint16_t rx = 9;
    const uint8_t okb[] = {3, 0, 0, 0, 0, 0};
    Expect(ParseFlushReply(okb, sizeof okb, &tx, &rx) && tx == 0 && rx == 0, "flush reply zeroes");

    const uint8_t bad[] = {3, 0, 0, 1, 0, 2};
    Expect(ParseFlushReply(bad, sizeof bad, &tx, &rx) && tx == 1 && rx == 2, "nonzero flush offsets");
    Expect(!ParseFlushReply(bad, 5, &tx, &rx), "short flush reply rejected");

    uint8_t ext[26] = {};
    ext[0]          = kCtrlFlush;
    ext[8]          = 2;
    ext[10]         = 0x25;
    ext[11]         = 0xCD;
    ext[12]         = 0xD8;
    ext[13]         = 0xFB;
    ext[20]         = 0x44;
    ext[21]         = 0x4C;
    ext[22]         = 0x11;
    ext[23]         = 0x22;
    ext[24]         = 0x33;
    ext[25]         = 0x44;
    FlushReply fr;
    Expect(ParseFlushReply(ext, sizeof ext, &fr) && fr.has_ext && fr.status == 0 && fr.tx_expect == 0 &&
               fr.rx_base == 0 && fr.rx_next == 0 && fr.ver == 2 && fr.dirty == 0 && fr.fw_build == 0x25CDD8FBu &&
               fr.build_unix == 0 && fr.remain == 0x444Cu && fr.session == 0x11223344u,
           "26-byte flush reply carries version and session");
    Expect(ParseFlushReply(okb, sizeof okb, &fr) && !fr.has_ext && fr.tx_expect == 0 && fr.rx_base == 0,
           "short flush reply has cursors only");
    Expect(!ParseFlushReply(ext, 25, &fr) || !fr.has_ext, "25-byte flush reply is not the extended form");

    uint8_t info[16] = {};
    info[0]          = kCtrlInfo;
    info[2]          = 2;
    info[4]          = 0x25;
    info[5]          = 0xCD;
    info[6]          = 0xD8;
    info[7]          = 0xFB;
    info[14]         = 0x44;
    info[15]         = 0x4C;
    InfoReply ir;
    Expect(ParseInfoReply(info, sizeof info, &ir) && ir.status == 0 && ir.ver == 2 && ir.dirty == 0 &&
               ir.fw_build == 0x25CDD8FBu && ir.remain == 0x444Cu,
           "info reply is fw and remain");
    Expect(!ParseInfoReply(info, 15, &ir), "short info reply rejected");
    info[0] = kCtrlMcuReset;
    Expect(!ParseInfoReply(info, 16, &ir), "info sub must be 7");

    Stream st;
    st.SetTx("AT\r");
    auto chunk = XferBody(0, 0, 0, "OK\r\n");
    Expect(st.ApplyXfer(chunk.data(), chunk.size()) && !st.rxq().empty(), "stream has data before flush");
    st.Clear();
    Expect(st.tx_sent() == 0 && st.rx_expect() == 0 && st.txq().empty() && st.rxq().empty(),
           "flush reset clears offsets and both queues");

    uint8_t raw[kFrameSize];
    Expect(Encode(kCmdCtrl, 4, req, 6, raw), "encode flush request");
    Expect(raw[3] == 0x13 && raw[6] == 0 && raw[7] == 6 && raw[8] == kCtrlFlush && raw[9] == 0x07 && raw[10] == 0x25 &&
               raw[13] == 0xFB,
           "flush request frame is 6 bytes with session");
    Expect(Encode(static_cast<uint8_t>(kCmdCtrl | kCmdReply), 4, ext, 26, raw), "encode flush reply");
    Frame frame;
    Expect(Decode(raw, &frame) && frame.cmd == 0x93 && frame.payload.size() == 26, "flush reply frame");
    Expect(ParseFlushReply(frame.payload.data(), frame.payload.size(), &fr) && fr.fw_build == 0x25CDD8FBu &&
               fr.remain == 0x444Cu && fr.session == 0x11223344u,
           "flush frame payload");
    Expect(ParseFlushReply(frame.payload.data(), frame.payload.size(), &tx, &rx) && tx == 0 && rx == 0,
           "old cursor parser still reads the front of a 26-byte reply");
}

void TestCtrl()
{
    using namespace Rv1106::Ac658::V2;
    uint8_t req[8];
    Expect(CtrlRequest(kCtrlClear, nullptr, 0, req) == 1 && req[0] == kCtrlClear, "clear is sub only");
    const uint8_t way = 0;
    Expect(CtrlRequest(kCtrlModemReset, &way, 1, req) == 2 && req[0] == 1 && req[1] == 0,
           "modem reset carries the method byte");
    Expect(CtrlRequest(kCtrlMcuReset, nullptr, -1, req) == -1, "negative extra rejected");
    uint8_t big[kPayloadMax];
    Expect(CtrlRequest(1, big, static_cast<int>(kPayloadMax), req) == -1, "ctrl payload over 54 rejected");

    uint8_t magic[3];
    McuResetRequest(magic);
    Expect(magic[0] == kCtrlMcuReset && magic[1] == 0xA5 && magic[2] == 0x5A, "mcu reset magic is A5 5A");
    Expect(CtrlRequest(kCtrlMcuReset, magic + 1, 2, req) == 3 && std::memcmp(req, magic, 3) == 0,
           "ctrl request matches mcu reset bytes");
    Expect(kMcuResetSettleMs >= 1000 && kMcuResetSettleMs <= 2000, "settle wait is 1 to 2 seconds");

    uint8_t raw[kFrameSize];
    Expect(Encode(kCmdCtrl, 9, magic, 3, raw), "encode mcu reset");
    Expect(raw[3] == 0x13 && raw[6] == 0 && raw[7] == 3, "mcu reset header");
    Expect(raw[8] == 6 && raw[9] == 0xA5 && raw[10] == 0x5A, "mcu reset payload in the frame");
    Frame frame;
    Expect(Decode(raw, &frame) && frame.cmd == kCmdCtrl && frame.seq == 9 && frame.payload.size() == 3,
           "decode mcu reset request");

    const uint8_t okb[] = {6, 0};
    Expect(Encode(static_cast<uint8_t>(kCmdCtrl | kCmdReply), 9, okb, 2, raw), "encode 0x93");
    Expect(Decode(raw, &frame), "decode 0x93");
    CtrlReply cr;
    Expect(ParseCtrlReply(frame.cmd, frame.payload.data(), frame.payload.size(), &cr) && cr.accepted && cr.sub == 6 &&
               cr.status == 0 && cr.cmd == 0x93,
           "0x93 status 0 is accepted");

    const uint8_t busy[] = {2, 3};
    Expect(ParseCtrlReply(0x93, busy, sizeof busy, &cr) && !cr.accepted && cr.sub == 2 && cr.status == 3,
           "nonzero 0x93 result is not accepted");
    Expect(!ParseCtrlReply(0x93, okb, 1, &cr), "0x93 shorter than 2 rejected");

    const uint8_t ns[] = {kErrNotSupported};
    Expect(Encode(kCmdError, 9, ns, 1, raw) && Decode(raw, &frame), "encode error frame");
    Expect(ParseCtrlReply(frame.cmd, frame.payload.data(), frame.payload.size(), &cr) && !cr.accepted &&
               cr.cmd == 0xFF && cr.status == kErrNotSupported,
           "0xFF carries the error code");
    Expect(std::strcmp(CtrlErrName(kErrNotSupported), "NOT_SUPPORTED") == 0, "error 9 is NOT_SUPPORTED");
    Expect(std::strcmp(CtrlErrName(kErrParam), "PARAM") == 0, "error 6 is PARAM");
    Expect(std::strcmp(CtrlErrName(kErrBadLen), "BAD_LEN") == 0, "error 2 is BAD_LEN");
    Expect(std::strcmp(CtrlErrName(kErrBadCmd), "BAD_CMD") == 0, "error 1 is BAD_CMD");
    Expect(std::strcmp(CtrlErrName(kErrOffset), "OFFSET") == 0, "error 8 is OFFSET");
    Expect(std::strcmp(CtrlErrName(0), "UNKNOWN") == 0, "unknown error code");
    Expect(!ParseCtrlReply(0xFF, ns, 0, &cr), "empty error payload rejected");
    Expect(!ParseCtrlReply(0x81, okb, 2, &cr), "ping reply is not a ctrl reply");
}

uint8_t* EncodeRaw(uint8_t cmd, uint16_t seq, const uint8_t* data, int len, uint8_t raw[Rv1106::Ac658::V2::kFrameSize])
{
    using namespace Rv1106::Ac658::V2;
    Expect(Encode(cmd, seq, data, len, raw), "encode raw");
    return raw;
}

void TestRetry()
{
    using namespace Rv1106::Ac658::V2;
    const uint8_t body[] = {0x11, 0x22, 0x33, 0x44};
    uint8_t original[kFrameSize];
    uint8_t again[kFrameSize];
    EncodeRaw(kCmdXfer, 9, body, 4, original);
    EncodeRaw(kCmdXfer, 9, body, 4, again);
    Expect(std::memcmp(original, again, kFrameSize) == 0, "resend keeps seq and payload");

    Stream st;
    st.SetTx("ABCD");
    const uint16_t sent = st.tx_sent();

    auto expect_retry = [&](const uint8_t* raw, MisoFault fault, const char* what) {
        const MisoClass c = ClassifyMiso(raw);
        Expect(c.retry && c.fault == fault, what);
        const RetryDecision d = DecideRetry(raw, 0, 3);
        Expect(d.retry && !d.fatal && d.fault == fault, what);
        Expect(st.tx_sent() == sent && st.txq() == "ABCD", "bad miso does not advance offsets");
    };

    uint8_t bad[12] = {};
    bad[0] = kErrBadFrame;
    uint8_t raw[kFrameSize];
    bad[1] = 1;
    EncodeRaw(kCmdError, 9, bad, 12, raw);
    expect_retry(raw, MisoFault::kBadShort, "BAD_FRAME short");
    bad[1] = 2;
    EncodeRaw(kCmdError, 9, bad, 12, raw);
    expect_retry(raw, MisoFault::kBadCrc, "BAD_FRAME crc");
    bad[1] = 3;
    EncodeRaw(kCmdError, 9, bad, 12, raw);
    expect_retry(raw, MisoFault::kBadFmt, "BAD_FRAME fmt");
    bad[1] = 4;
    EncodeRaw(kCmdError, 9, bad, 12, raw);
    expect_retry(raw, MisoFault::kBadDrop, "BAD_FRAME drop");

    EncodeRaw(kCmdXfer, 9, body, 4, raw);
    raw[20] ^= 0x01;
    expect_retry(raw, MisoFault::kMisoCrc, "miso crc");

    EncodeRaw(kCmdXfer, 9, body, 4, raw);
    raw[0] = 0x00;
    expect_retry(raw, MisoFault::kMisoMagic, "miso magic");

    EncodeRaw(kCmdXfer, 9, body, 4, raw);
    raw[2] = 1;
    expect_retry(raw, MisoFault::kMisoVersion, "miso version");

    std::memset(raw, 0, sizeof raw);
    raw[0] = 0xA5;
    raw[1] = 0x5A;
    raw[2] = 2;
    raw[3] = kCmdPing;
    raw[7] = 55;
    const uint16_t crc = Crc16(raw, kFrameSize - 2);
    raw[62] = static_cast<uint8_t>(crc >> 8);
    raw[63] = static_cast<uint8_t>(crc);
    expect_retry(raw, MisoFault::kMisoLen, "illegal length");

    EncodeRaw(kCmdError, 9, bad, 12, raw);
    const RetryDecision limited = DecideRetry(raw, 3, 3);
    Expect(!limited.retry && limited.fatal && limited.fault == MisoFault::kBadDrop, "retry limit is fatal");
    const RetryDecision under = DecideRetry(raw, 2, 3);
    Expect(under.retry && !under.fatal, "one below the limit still resends");

    uint8_t ns[1] = {kErrNotSupported};
    EncodeRaw(kCmdError, 9, ns, 1, raw);
    const MisoClass kept = ClassifyMiso(raw);
    Expect(!kept.retry && kept.frame.cmd == kCmdError && kept.frame.payload[0] == kErrNotSupported,
           "NOT_SUPPORTED is a real reply");

    EncodeRaw(kCmdPing, 1, nullptr, 0, raw);
    raw[3] = 0;
    const uint16_t empty_crc = Crc16(raw, kFrameSize - 2);
    raw[62] = static_cast<uint8_t>(empty_crc >> 8);
    raw[63] = static_cast<uint8_t>(empty_crc);
    Expect(!ClassifyMiso(raw).retry, "empty frame is not a bad-frame retry");

    auto good = XferBody(4, 0, 0, "");
    uint8_t goodraw[kFrameSize];
    EncodeRaw(static_cast<uint8_t>(kCmdXfer | kCmdReply), 9, good.data(), static_cast<int>(good.size()), goodraw);
    Expect(!ClassifyMiso(goodraw).retry, "good xfer reply is not retried");
    Expect(st.ApplyXfer(good.data(), good.size()) && st.tx_sent() == 4 && st.txq().empty(),
           "a later good reply advances offsets once");

    Expect(Gpio1B1IsGpio(0x00005000), "0x5000 leaves GPIO1_B1 as GPIO");
    Expect(!Gpio1B1IsGpio(0x00005110), "SDMMC0_CLK is not GPIO");
    Expect(Gpio1B1ToGpioWrite() == 0x00F00000u, "only GPIO1_B1 [7:4] write-mask");
    Expect(Gpio1B1IsGpio(0x00005110u & ~0xF0u), "clearing [7:4] of 0x5110 is GPIO");
    Expect(Gpio1B2IsGpio(0x00005000), "0x5000 leaves GPIO1_B2 as GPIO");
    Expect(!Gpio1B2IsGpio(0x00005100), "SDMMC0_CMD is not GPIO");
    Expect(Gpio1B2ToGpioWrite() == 0x0F000000u, "only GPIO1_B2 [11:8] write-mask");
    Expect(Gpio1B2IsGpio(0x00005100u & ~0xF00u), "clearing [11:8] of 0x5100 is GPIO");
    Expect(kDefaultRetries == 3, "default retry limit is 3");
    Expect(std::strcmp(FaultName(MisoFault::kBadDrop), "drop") == 0, "drop reason name");
    Expect(std::strcmp(CtrlErrName(kErrBadFrame), "BAD_FRAME") == 0, "error 10 name");
}

void TestBlkUpArmGo()
{
    using namespace Rv1106::Ac658::V2;
    Expect(kBlkArm == 1 && kBlkGo == 2 && kBlkArmGo == 3, "blk sub commands are 1/2/3");

    // 组帧：ARMGO 与 ARM 布局相同，只有 sub 字节不同（协议 §6.1 / §6.2.1）。
    uint8_t req[8];
    BlkUpArmRequest(kBlkArmGo, 0x07, 0x1234, 2044, 0xBEEF, req);
    const uint8_t want[8] = {3, 0x07, 0x12, 0x34, 0x07, 0xFC, 0xBE, 0xEF};
    Expect(std::memcmp(req, want, 8) == 0, "armgo request layout");
    BlkUpArmRequest(kBlkArm, 0x07, 0x1234, 2044, 0xBEEF, req);
    Expect(req[0] == kBlkArm && std::memcmp(req + 1, want + 1, 7) == 0, "arm request keeps the legacy layout");

    uint8_t raw[kFrameSize];
    Frame   frame;
    Expect(Encode(kCmdBlkUp, 0x00E9, want, 8, raw), "encode armgo frame");
    Expect(raw[3] == kCmdBlkUp && raw[6] == 0 && raw[7] == 8 && raw[8] == kBlkArmGo, "armgo frame header");
    Expect(Decode(raw, &frame) && frame.cmd == kCmdBlkUp && frame.seq == 0x00E9 && frame.payload.size() == 8 &&
               frame.payload[0] == kBlkArmGo,
           "decode armgo frame");

    // ARM 应答（phase=1，9 字节），legacy 两帧路径靠它确认武装。
    const uint8_t arm_ok[9] = {1, 0, 0x07, 0x07, 0xFC, 0x12, 0x34, 0x06, 0xFF};
    BlkUpReply br;
    Expect(ParseBlkUpReply(static_cast<uint8_t>(kCmdBlkUp | kCmdReply), arm_ok, sizeof arm_ok, &br),
           "parse arm reply");
    Expect(br.phase == 1 && br.status == 0 && br.id == 0x07 && br.blen == 2044 && br.tx_ack == 0x1234,
           "arm reply fields");
    Expect(br.prev_id == 0x06 && br.prev_status == 0xFF, "arm reply prev fields");
    Expect(!ParseBlkUpReply(static_cast<uint8_t>(kCmdBlkUp | kCmdReply), arm_ok, 8, &br), "short arm reply rejected");

    // 块结果（phase=3，7 字节）：ARMGO 成功不装回复，结果随下一帧控制帧带回。
    const uint8_t res_ok[7] = {3, 0, 0x07, 0x07, 0xFC, 0x12, 0x34};
    Expect(ParseBlkUpReply(static_cast<uint8_t>(kCmdBlkUp | kCmdReply), res_ok, sizeof res_ok, &br) &&
               br.phase == 3 && br.status == 0 && br.blen == 2044 && br.tx_ack == 0x1234,
           "parse block result");
    const uint8_t res_crc[7] = {3, 2, 0x07, 0x07, 0xFC, 0x12, 0x34};
    Expect(ParseBlkUpReply(static_cast<uint8_t>(kCmdBlkUp | kCmdReply), res_crc, sizeof res_crc, &br) &&
               br.status == 2,
           "crc-fail result parses");
    Expect(!ParseBlkUpReply(static_cast<uint8_t>(kCmdBlkUp | kCmdReply), res_ok, 6, &br), "short result rejected");
    const uint8_t go_phase[7] = {2, 0, 0x07, 0x07, 0xFC, 0x12, 0x34};
    Expect(!ParseBlkUpReply(static_cast<uint8_t>(kCmdBlkUp | kCmdReply), go_phase, sizeof go_phase, &br),
           "phase 2 is not a reply");
    Expect(!ParseBlkUpReply(static_cast<uint8_t>(kCmdXfer | kCmdReply), res_ok, sizeof res_ok, &br),
           "xfer reply is not a blk reply");
    Expect(!ParseBlkUpReply(kCmdError, res_ok, sizeof res_ok, &br), "error frame is not a blk reply");

    // 重发规则在 ARMGO 路径下不变：同 seq 同载荷重发逐字节一致（658 用 go_up_seq 挡重复武装）。
    uint8_t again[kFrameSize];
    EncodeRaw(kCmdBlkUp, 0x00E9, want, 8, raw);
    EncodeRaw(kCmdBlkUp, 0x00E9, want, 8, again);
    Expect(std::memcmp(raw, again, kFrameSize) == 0, "armgo resend keeps seq and payload");

    // 结果帧和 ARMGO 拒绝（OFFSET/BUSY/TOO_BIG）是正常回复，不触发重发。
    EncodeRaw(static_cast<uint8_t>(kCmdBlkUp | kCmdReply), 0x00E9, res_ok, sizeof res_ok, raw);
    Expect(!ClassifyMiso(raw).retry, "block result is not retried");
    const uint8_t off[3] = {kErrOffset, 0x12, 0x34};
    EncodeRaw(kCmdError, 0x00E9, off, sizeof off, raw);
    const MisoClass rej = ClassifyMiso(raw);
    Expect(!rej.retry && rej.frame.cmd == kCmdError && rej.frame.payload[0] == kErrOffset,
           "armgo offset reject is a real reply");
    const uint8_t busy[3] = {kErrBusy, 0x03, 0x00};
    EncodeRaw(kCmdError, 0x00E9, busy, sizeof busy, raw);
    Expect(!ClassifyMiso(raw).retry, "armgo busy reject is not retried");
    const uint8_t big[1] = {kErrTooBig};
    EncodeRaw(kCmdError, 0x00E9, big, sizeof big, raw);
    Expect(!ClassifyMiso(raw).retry, "too_big reject is not retried");

    // 坏 MISO / BAD_FRAME 仍按原 seq 原载荷重发，超限仍 fatal。
    EncodeRaw(static_cast<uint8_t>(kCmdBlkUp | kCmdReply), 0x00E9, res_ok, sizeof res_ok, raw);
    raw[20] ^= 0x01;
    RetryDecision d = DecideRetry(raw, 0, kDefaultRetries);
    Expect(d.retry && !d.fatal && d.fault == MisoFault::kMisoCrc, "corrupt result frame resends the armgo");
    uint8_t bad[2] = {kErrBadFrame, 4};
    EncodeRaw(kCmdError, 0x00E9, bad, sizeof bad, raw);
    d = DecideRetry(raw, 0, kDefaultRetries);
    Expect(d.retry && !d.fatal && d.fault == MisoFault::kBadDrop, "bad_frame on the armgo beat resends");
    d = DecideRetry(raw, kDefaultRetries, kDefaultRetries);
    Expect(!d.retry && d.fatal, "armgo retry limit is fatal");
}

void TestTimingStat()
{
    using namespace Rv1106::Ac658::V2;
    UsStat s;
    Expect(s.n == 0 && s.MeanUs() == 0, "empty timing stat");
    s.Add(1000);
    s.Add(3000);
    s.Add(2000);
    Expect(s.n == 3 && s.sum_us == 6000 && s.min_us == 1000 && s.max_us == 3000, "timing stat tracks min max sum");
    Expect(s.MeanUs() == 2000, "timing stat mean");
    Expect(WireUs(64, 100000) == 5120, "64-byte control frame at 100 kHz is 5.12 ms");
    Expect(WireUs(2044, 1000000) == 16352, "2044-byte burst at 1 MHz is 16.352 ms");
    Expect(WireUs(0, 100000) == 0 && WireUs(64, 0) == 0, "wire time is zero without bytes or clock");
    Expect(TimingResidual(48000, 2000, 2000, 0, 7000, 5300, 0, 16500, 3000) == 12200,
           "residual is wall minus labeled parts");
    Expect(TimingResidual(1000, 100, 100, 100, 100, 100, 100, 100, 100) == 200, "residual keeps every labeled part");
    Expect(TimingResidual(50, 10, 10, 0, 10, 10, 0, 10, 0) == 0, "fully labeled wall has zero residual");
    Expect(ClassifyDmaArm(false, false, 0) == DmaArmSeen::kWait, "idle low is not armed");
    Expect(ClassifyDmaArm(true, true, 1500) == DmaArmSeen::kWait, "pulse still high is not yet armed");
    Expect(ClassifyDmaArm(true, false, 1500) == DmaArmSeen::kArmed, "pulse fell inside the arm window");
    Expect(ClassifyDmaArm(true, true, 50000) == DmaArmSeen::kReply, "sticky high is a control reply");
    Expect(ClassifyDmaArm(true, true, 35000) == DmaArmSeen::kWait, "a 35ms high can still be the arm pulse");
    Expect(ClassifyDmaArm(true, false, 12000) == DmaArmSeen::kArmed, "a 12ms pulse is the arm edge");
    Expect(ClassifyDmaArm(true, false, 100) == DmaArmSeen::kWait, "a short glitch is not the arm pulse");
    ArmTrackState tr;
    tr = StepArmTrack(tr, 1, 0);
    tr = StepArmTrack(tr, 1, 20000);
    Expect(tr.phase == ArmTrack::kNeedLow, "sticky high before the frame is not a pulse");
    tr = StepArmTrack(tr, 0, 21000);
    Expect(tr.phase == ArmTrack::kNeedRise, "frame low arms the rise detector");
    tr = StepArmTrack(tr, 1, 22000);
    tr = StepArmTrack(tr, 1, 23500);
    Expect(tr.phase == ArmTrack::kTiming, "pulse still high is timing");
    tr = StepArmTrack(tr, 0, 24000);
    Expect(tr.phase == ArmTrack::kArmed && tr.hold_us == 2000, "fall after the frame low is the arm pulse");
    ArmTrackState sticky = StepArmTrack(ArmTrackState{}, 0, 0);
    sticky = StepArmTrack(sticky, 1, 1000);
    sticky = StepArmTrack(sticky, 1, 1000 + 50000);
    Expect(sticky.phase == ArmTrack::kReply, "high held 50ms after the low is a reply");
    ArmTrackState glitch = StepArmTrack(ArmTrackState{}, 0, 0);
    glitch = StepArmTrack(glitch, 1, 100);
    glitch = StepArmTrack(glitch, 0, 150);
    Expect(glitch.phase == ArmTrack::kNeedRise, "a short high after the low is ignored");
    Expect(XferPaceMs(true, -1) == 0, "wait-int drops the fixed pace");
    Expect(XferPaceMs(false, -1) == 1, "without wait-int the pace stays 1 ms");
    Expect(XferPaceMs(true, 2) == 2 && XferPaceMs(false, 0) == 0, "xfer-delay-ms overrides the automatic pace");
    Expect(DecideIntEdge(1, 1, false) == IntEdgeAct::kHit, "edge poll wakes on a high line");
    Expect(DecideIntEdge(0, 1, false) == IntEdgeAct::kHit, "already high at the timeout still counts");
    Expect(DecideIntEdge(0, 0, false) == IntEdgeAct::kTimeout, "timeout while low is a miss");
    Expect(DecideIntEdge(1, 0, false) == IntEdgeAct::kKeep, "wake while still low keeps waiting");
    Expect(DecideIntEdge(-1, 0, true) == IntEdgeAct::kRetry, "eintr retries the edge wait");
    Expect(DecideIntEdge(-1, 1, false) == IntEdgeAct::kTimeout, "a hard poll error stops the wait");
    Expect(DecideResultInt(1, false) == IntResultPhase::kNeedLow, "high after a burst still needs the fall");
    Expect(DecideResultInt(0, false) == IntResultPhase::kNeedHigh, "low after a burst waits for the result rise");
    Expect(DecideResultInt(1, true) == IntResultPhase::kLowTimeout, "staying high is a low timeout");
    Expect(DecideResultInt(0, true) == IntResultPhase::kNeedHigh, "a late low still waits for the rise");
    Expect(IntSettleUs(true, 100) == 100, "a seen INT settles before the next SPI");
    Expect(IntSettleUs(true, 0) == 0 && IntSettleUs(false, 200) == 0, "no settle without a hit or a delay");
    Expect(TimingResidual(1000, 100, 0, 0, 100, 100, 0, 400, 100, 200) == 0,
           "settle is subtracted from the block wall");
}

void TestStatus()
{
    using namespace Rv1106::Ac658::V2;
    uint8_t raw[44];
    std::memset(raw, 0, sizeof raw);
    raw[0] = 2;
    raw[1] = 0x01;
    raw[2] = 3;
    raw[3] = 0x00;
    raw[4] = 0x0E;
    raw[5] = 0x10;
    raw[6] = 0x00;
    raw[7] = 0x01;
    raw[8] = 0x02;
    raw[41] = 0x00;
    raw[42] = 0x00;
    raw[43] = 0x0A;
    Status st;
    Expect(ParseStatus(raw, sizeof raw, &st), "parse 44-byte status");
    Expect(st.proto_ver == 2 && st.flags == 0x01 && st.modem_state == 3, "status head");
    Expect(st.uart_baud == 921600 && st.rx_used == 0x0102 && st.uptime_s == 10, "status baud and counters");
    Expect(kUartBaudDefault == 460800 && kUartBaudAlt == 921600, "default uart target is 460800");
    Expect(!ParseStatus(raw, 43, &st), "status shorter than 44 rejected");
    Expect(ModemReady(st.flags), "status flags bit0 is MODEM_READY");
    Expect(!ModemReady(0x00) && !ModemReady(0xFE) && ModemReady(0x03), "ready is only bit0");
    Expect(ReadyWaitState(0, 10000, true, 0x01) == ReadyWait::kReady, "ready sample succeeds");
    Expect(ReadyWaitState(9999, 10000, true, 0x00) == ReadyWait::kPoll, "not ready yet keeps polling");
    Expect(ReadyWaitState(10000, 10000, true, 0x00) == ReadyWait::kTimeout, "10s without ready times out");
    Expect(ReadyWaitState(10000, 10000, true, 0x01) == ReadyWait::kReady, "ready on the last sample still succeeds");
    Expect(ReadyWaitState(10000, 10000, false, 0) == ReadyWait::kTimeout, "no status by the deadline times out");
    Expect(kDefaultReadyMs == 10000, "default ready wait is 10s");
    Expect(std::strcmp(UndecodedRxNote(true), "pre-flush stale frame ignored") == 0,
           "pre-flush undecodable is a debug note");
    Expect(std::strcmp(UndecodedRxNote(false), "frame rx undecodable") == 0,
           "undecodable after flush stays an error line");
    uint8_t bad[4] = {0xA5, 1, 2, 3};
    const uint16_t bad_crc = Crc16(bad, 4) ^ 0x00FF;
    Expect(BlkDnFirstByteSuspect(bad, 4, bad_crc), "pad-like first byte is suspect when crc fails");
    uint8_t good[4] = {1, 2, 3, 4};
    Expect(!BlkDnFirstByteSuspect(good, 4, Crc16(good, 4)), "matching crc is not a first-byte fault");
}

}  // namespace

int main()
{
    TestFrame();
    TestOffsets();
    TestFlush();
    TestCtrl();
    TestRetry();
    TestBlkUpArmGo();
    TestTimingStat();
    TestStatus();
    if (g_fails) {
        std::fprintf(stderr, "%d failed\n", g_fails);
        return 1;
    }
    std::printf("ac658 v2 tests ok\n");
    return 0;
}
