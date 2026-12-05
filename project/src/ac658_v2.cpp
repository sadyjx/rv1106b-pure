#include "ac658_v2.hpp"

#include "ac658_frame.hpp"

#include <cstring>

namespace Rv1106 {
namespace Ac658 {
namespace V2 {

static_assert(kFrameSize == Rv1106::Ac658::kFrameSize, "v2 frame is 64 bytes");
static_assert(kVersion == 2, "passthrough frames are version 2");

namespace {

void PutBe16(uint8_t* p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}

void PutBe32(uint8_t* p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}

uint16_t Be16(const uint8_t* p)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t Be32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

uint32_t Be24(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 16) | (static_cast<uint32_t>(p[1]) << 8) | p[2];
}

}  // namespace

uint16_t Crc16(const uint8_t* data, std::size_t len)
{
    return Rv1106::Ac658::Crc16CcittFalse(data, len);
}

bool Encode(uint8_t cmd, uint16_t seq, const uint8_t* data, int len, uint8_t out[kFrameSize])
{
    if (len < 0 || len > static_cast<int>(kPayloadMax))
        return false;
    std::memset(out, 0, kFrameSize);
    out[0] = Rv1106::Ac658::kMagic0;
    out[1] = Rv1106::Ac658::kMagic1;
    out[2] = kVersion;
    out[3] = cmd;
    PutBe16(out + 4, seq);
    PutBe16(out + 6, static_cast<uint16_t>(len));
    if (len > 0 && data)
        std::memcpy(out + 8, data, static_cast<std::size_t>(len));
    const uint16_t crc = Rv1106::Ac658::Crc16CcittFalse(out, kFrameSize - 2);
    PutBe16(out + 62, crc);
    return true;
}

bool Decode(const uint8_t in[kFrameSize], Frame* out)
{
    if (!out)
        return false;
    if (in[0] != Rv1106::Ac658::kMagic0 || in[1] != Rv1106::Ac658::kMagic1 || in[2] != kVersion)
        return false;
    const int len = Be16(in + 6);
    if (len > static_cast<int>(kPayloadMax))
        return false;
    if (Rv1106::Ac658::Crc16CcittFalse(in, kFrameSize - 2) != Be16(in + 62))
        return false;
    out->cmd = in[3];
    out->seq = Be16(in + 4);
    out->payload.assign(in + 8, in + 8 + len);
    return true;
}

bool ParseXferReply(const uint8_t* payload, std::size_t len, XferReply* out)
{
    if (!out || !payload || len < 7)
        return false;
    out->flags    = payload[0];
    out->tx_ack   = Be16(payload + 1);
    out->rx_off   = Be16(payload + 3);
    out->rx_avail = Be16(payload + 5);
    out->len      = static_cast<int>(len) - 7;
    out->data     = out->len > 0 ? payload + 7 : nullptr;
    return true;
}

bool ParseStatus(const uint8_t* payload, std::size_t len, Status* out)
{
    if (!out || !payload || len < 44)
        return false;
    out->proto_ver      = payload[0];
    out->flags          = payload[1];
    out->modem_state    = payload[2];
    out->uart_baud      = Be32(payload + 3);
    out->rx_used        = Be16(payload + 7);
    out->rx_unsent      = Be16(payload + 9);
    out->rx_cap         = Be16(payload + 11);
    out->tx_used        = Be16(payload + 13);
    out->tx_cap         = Be16(payload + 15);
    out->frames_ok      = Be16(payload + 17);
    out->err_size       = Be16(payload + 19);
    out->err_crc        = Be16(payload + 21);
    out->err_fmt        = Be16(payload + 23);
    out->rx_drop        = Be16(payload + 25);
    out->uart_err       = Be16(payload + 27);
    out->uart_cap       = (len >= 50) ? Be16(payload + 48) : 0;
    if (len >= 53) {
        out->uart_slice      = payload[50];
        out->uart_slice_max  = payload[51];
        out->uart_slice_peak = payload[52];
    }
    out->blk_ok         = Be16(payload + 29);
    out->blk_fail       = Be16(payload + 31);
    out->rx_rewind      = Be16(payload + 33);
    out->handshake_fail = Be16(payload + 35);
    out->fw_build       = Be32(payload + 37);
    out->uptime_s       = Be24(payload + 41);
    return true;
}

bool ParseFlushReply(const uint8_t* payload, std::size_t len, uint16_t* tx_expect, uint16_t* rx_base)
{
    if (!payload || !tx_expect || !rx_base || len < 6)
        return false;
    *tx_expect = Be16(payload + 2);
    *rx_base   = Be16(payload + 4);
    return true;
}

bool ParseFlushReply(const uint8_t* payload, std::size_t len, FlushReply* out)
{
    if (!out || !payload || len < 6 || payload[0] != kCtrlFlush)
        return false;
    *out            = FlushReply{};
    out->status     = payload[1];
    out->tx_expect  = Be16(payload + 2);
    out->rx_base    = Be16(payload + 4);
    if (len < 26)
        return true;
    out->rx_next    = Be16(payload + 6);
    out->ver        = payload[8];
    out->dirty      = payload[9];
    out->fw_build   = Be32(payload + 10);
    out->build_unix = Be32(payload + 14);
    out->remain     = Be32(payload + 18);
    out->session    = Be32(payload + 22);
    out->has_ext    = true;
    return true;
}

void FlushRequest(uint8_t out[6], uint32_t session)
{
    if (!out)
        return;
    if (session == 0)
        session = 1;
    out[0] = kCtrlFlush;
    out[1] = kFlushMask;
    PutBe32(out + 2, session);
}

bool ParseInfoReply(const uint8_t* payload, std::size_t len, InfoReply* out)
{
    if (!out || !payload || len < 16 || payload[0] != kCtrlInfo)
        return false;
    *out            = InfoReply{};
    out->status     = payload[1];
    out->ver        = payload[2];
    out->dirty      = payload[3];
    out->fw_build   = Be32(payload + 4);
    out->build_unix = Be32(payload + 8);
    out->remain     = Be32(payload + 12);
    return true;
}

bool ParseDnDiagReply(const uint8_t* payload, std::size_t len, DnDiagArm* out)
{
    if (!out || !payload || len < 4 || payload[0] != kCtrlDnDiag || payload[1] != 0)
        return false;
    *out = DnDiagArm{};
    if (len == 10) {
        out->is_summary = true;
        out->count      = Be16(payload + 2);
        out->head       = payload[4];
        out->emit_start = Be16(payload + 6);
        out->emit_len   = Be16(payload + 8);
        return true;
    }
    if (len < 34)
        return false;
    const uint8_t* p = payload + 2;
    out->rx_r           = Be16(p + 0);
    out->rx_w           = Be16(p + 2);
    out->rx_base        = Be16(p + 4);
    out->rx_next        = Be16(p + 6);
    out->rx_ack         = Be16(p + 8);
    out->rx_unsent      = Be16(p + 10);
    out->ring_used      = Be16(p + 12);
    out->arm_idx        = Be16(p + 14);
    out->rx_dn_phys     = Be16(p + 16);
    out->rx_idx_u16     = Be16(p + 18);
    out->idx_use_dn     = p[20];
    out->idx_match      = p[21];
    out->rel_slot       = p[22];
    out->ring_slot      = p[23];
    out->blen           = Be16(p + 24);
    out->arm_crc        = Be16(p + 26);
    out->emit_start     = Be16(p + 28);
    out->emit_len       = Be16(p + 30);
    return true;
}

int CtrlRequest(uint8_t sub, const uint8_t* extra, int extra_len, uint8_t* out)
{
    if (!out || extra_len < 0 || extra_len > static_cast<int>(kPayloadMax) - 1)
        return -1;
    if (extra_len > 0 && !extra)
        return -1;
    out[0] = sub;
    if (extra_len > 0)
        std::memcpy(out + 1, extra, static_cast<std::size_t>(extra_len));
    return extra_len + 1;
}

void McuResetRequest(uint8_t out[3])
{
    out[0] = kCtrlMcuReset;
    out[1] = 0xA5;
    out[2] = 0x5A;
}

bool ParseCtrlReply(uint8_t cmd, const uint8_t* payload, std::size_t len, CtrlReply* out)
{
    if (!out || !payload)
        return false;
    if (cmd == static_cast<uint8_t>(kCmdCtrl | kCmdReply)) {
        if (len < 2)
            return false;
        out->cmd      = cmd;
        out->sub      = payload[0];
        out->status   = payload[1];
        out->accepted = payload[1] == 0;
        return true;
    }
    if (cmd == kCmdError) {
        if (len < 1)
            return false;
        out->cmd      = cmd;
        out->sub      = 0;
        out->status   = payload[0];
        out->accepted = false;
        return true;
    }
    return false;
}

const char* CtrlErrName(uint8_t code)
{
    switch (code) {
    case kErrBadCmd:       return "BAD_CMD";
    case kErrBadLen:       return "BAD_LEN";
    case kErrBusy:         return "BUSY";
    case kErrTooBig:       return "TOO_BIG";
    case kErrParam:        return "PARAM";
    case kErrBlk:          return "BLK";
    case kErrOffset:       return "OFFSET";
    case kErrNotSupported: return "NOT_SUPPORTED";
    case kErrBadFrame:     return "BAD_FRAME";
    default:               return "UNKNOWN";
    }
}

void BlkUpArmRequest(uint8_t sub, uint8_t id, uint16_t tx_off, uint16_t blen, uint16_t crc, uint8_t out[8])
{
    if (!out)
        return;
    out[0] = sub;
    out[1] = id;
    PutBe16(out + 2, tx_off);
    PutBe16(out + 4, blen);
    PutBe16(out + 6, crc);
}

bool ParseBlkUpReply(uint8_t cmd, const uint8_t* payload, std::size_t len, BlkUpReply* out)
{
    if (!out || !payload || cmd != static_cast<uint8_t>(kCmdBlkUp | kCmdReply) || len < 2)
        return false;
    const uint8_t phase = payload[0];
    if (phase == kBlkArm) {
        if (len < 9)
            return false;
        out->phase       = phase;
        out->status      = payload[1];
        out->id          = payload[2];
        out->blen        = Be16(payload + 3);
        out->tx_ack      = Be16(payload + 5);
        out->prev_id     = payload[7];
        out->prev_status = payload[8];
        return true;
    }
    if (phase == 3) {
        if (len < 7)
            return false;
        out->phase       = phase;
        out->status      = payload[1];
        out->id          = payload[2];
        out->blen        = Be16(payload + 3);
        out->tx_ack      = Be16(payload + 5);
        out->prev_id     = 0;
        out->prev_status = 0xFF;
        return true;
    }
    return false;
}

MisoClass ClassifyMiso(const uint8_t raw[kFrameSize])
{
    MisoClass out;
    if (!raw)
        return out;
    if (raw[0] != Rv1106::Ac658::kMagic0 || raw[1] != Rv1106::Ac658::kMagic1) {
        out.retry = true;
        out.fault = MisoFault::kMisoMagic;
        return out;
    }
    if (raw[2] != kVersion) {
        out.retry = true;
        out.fault = MisoFault::kMisoVersion;
        return out;
    }
    const int len = (static_cast<int>(raw[6]) << 8) | raw[7];
    if (len < 0 || len > static_cast<int>(kPayloadMax)) {
        out.retry = true;
        out.fault = MisoFault::kMisoLen;
        return out;
    }
    if (Rv1106::Ac658::Crc16CcittFalse(raw, kFrameSize - 2) !=
        static_cast<uint16_t>((static_cast<uint16_t>(raw[62]) << 8) | raw[63])) {
        out.retry = true;
        out.fault = MisoFault::kMisoCrc;
        return out;
    }
    if (!Decode(raw, &out.frame)) {
        out.retry = true;
        out.fault = MisoFault::kMisoLen;
        return out;
    }
    if (out.frame.cmd == kCmdError && !out.frame.payload.empty() && out.frame.payload[0] == kErrBadFrame) {
        out.retry = true;
        const uint8_t reason = out.frame.payload.size() > 1 ? out.frame.payload[1] : 0;
        if (reason == 1)
            out.fault = MisoFault::kBadShort;
        else if (reason == 2)
            out.fault = MisoFault::kBadCrc;
        else if (reason == 4)
            out.fault = MisoFault::kBadDrop;
        else
            out.fault = MisoFault::kBadFmt;
    }
    return out;
}

RetryDecision DecideRetry(const uint8_t raw[kFrameSize], int used, int limit)
{
    RetryDecision d;
    const MisoClass c = ClassifyMiso(raw);
    if (!c.retry)
        return d;
    d.fault = c.fault;
    if (limit < 0)
        limit = 0;
    if (used >= limit) {
        d.fatal = true;
        return d;
    }
    d.retry = true;
    return d;
}

const char* FaultName(MisoFault fault)
{
    switch (fault) {
    case MisoFault::kBadShort:    return "short";
    case MisoFault::kBadCrc:      return "crc";
    case MisoFault::kBadFmt:      return "fmt";
    case MisoFault::kBadDrop:     return "drop";
    case MisoFault::kMisoCrc:     return "miso_crc";
    case MisoFault::kMisoMagic:   return "miso_magic";
    case MisoFault::kMisoVersion: return "miso_version";
    case MisoFault::kMisoLen:     return "miso_len";
    default:                      return "none";
    }
}

void UsStat::Add(int64_t us)
{
    if (n == 0 || us < min_us)
        min_us = us;
    if (n == 0 || us > max_us)
        max_us = us;
    sum_us += us;
    ++n;
}

void RetryStats::Add(MisoFault fault, bool did_resend)
{
    if (did_resend)
        ++retries;
    switch (fault) {
    case MisoFault::kBadShort:    ++bad_short; break;
    case MisoFault::kBadCrc:      ++bad_crc; break;
    case MisoFault::kBadFmt:      ++bad_fmt; break;
    case MisoFault::kBadDrop:     ++bad_drop; break;
    case MisoFault::kMisoCrc:     ++miso_crc; break;
    case MisoFault::kMisoMagic:   ++miso_magic; break;
    case MisoFault::kMisoVersion: ++miso_ver; break;
    case MisoFault::kMisoLen:     ++miso_len; break;
    default: break;
    }
}

RetryStats RetryStats::Delta(const RetryStats& older) const
{
    RetryStats d;
    d.retries    = retries - older.retries;
    d.bad_short  = bad_short - older.bad_short;
    d.bad_crc    = bad_crc - older.bad_crc;
    d.bad_fmt    = bad_fmt - older.bad_fmt;
    d.bad_drop   = bad_drop - older.bad_drop;
    d.miso_crc   = miso_crc - older.miso_crc;
    d.miso_magic = miso_magic - older.miso_magic;
    d.miso_ver   = miso_ver - older.miso_ver;
    d.miso_len   = miso_len - older.miso_len;
    return d;
}

void Stream::Clear()
{
    tx_sent_   = 0;
    rx_expect_ = 0;
    txq_.clear();
    rxq_.clear();
}

void Stream::SetTx(const std::string& bytes)
{
    txq_ = bytes;
}

void Stream::AppendTx(const std::string& bytes)
{
    txq_ += bytes;
}

void Stream::DropRx(std::size_t n)
{
    if (n >= rxq_.size())
        rxq_.clear();
    else
        rxq_.erase(0, n);
}

void Stream::DropTx(std::size_t n)
{
    if (n >= txq_.size())
        txq_.clear();
    else
        txq_.erase(0, n);
}

void Stream::PrependTx(const std::string& bytes)
{
    if (!bytes.empty())
        txq_.insert(0, bytes);
}

void Stream::AppendRx(const uint8_t* data, int len)
{
    if (!data || len <= 0)
        return;
    rxq_.append(reinterpret_cast<const char*>(data), static_cast<std::size_t>(len));
}

void StatusPeak::Reset()
{
    max_tx_used   = 0;
    max_rx_used   = 0;
    max_rx_unsent = 0;
}

void StatusPeak::Update(const Status& st)
{
    if (st.tx_used > max_tx_used)
        max_tx_used = st.tx_used;
    if (st.rx_used > max_rx_used)
        max_rx_used = st.rx_used;
    if (st.rx_unsent > max_rx_unsent)
        max_rx_unsent = st.rx_unsent;
}

int Stream::FillXfer(uint8_t body[kPayloadMax]) const
{
    std::memset(body, 0, kPayloadMax);
    int n = static_cast<int>(txq_.size());
    if (n > kXferTxMax)
        n = kXferTxMax;
    if (n > 0)
        std::memcpy(body + 4, txq_.data(), static_cast<std::size_t>(n));
    PutBe16(body, tx_sent_);
    PutBe16(body + 2, rx_expect_);
    return 4 + n;
}

bool Stream::ApplyXfer(const uint8_t* payload, std::size_t len)
{
    XferReply rep;
    if (!ParseXferReply(payload, len, &rep))
        return false;
    // 先按 int 相减再截成 int16，跨 65535 时低 16 位仍是先后差。
    const int16_t got = static_cast<int16_t>(rep.tx_ack - tx_sent_);
    if (got > 0) {
        std::size_t drop = static_cast<std::size_t>(got);
        if (drop > txq_.size())
            drop = txq_.size();
        txq_.erase(0, drop);
        tx_sent_ = rep.tx_ack;
    }
    if (rep.len <= 0)
        return true;
    const int16_t rel = static_cast<int16_t>(rx_expect_ - rep.rx_off);
    if (rel < 0 || rel >= rep.len)
        return true;
    rxq_.append(reinterpret_cast<const char*>(rep.data + rel), static_cast<std::size_t>(rep.len - rel));
    rx_expect_ = static_cast<uint16_t>(rx_expect_ + (rep.len - rel));
    return true;
}

}  // namespace V2
}  // namespace Ac658
}  // namespace Rv1106
