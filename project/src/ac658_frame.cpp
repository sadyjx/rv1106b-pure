#include "ac658_frame.hpp"

#include <algorithm>
#include <cstring>

namespace Rv1106 {
namespace Ac658 {

namespace {

void PutBe16(uint8_t* p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v & 0xFF);
}

uint16_t GetBe16(const uint8_t* p)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

void SetErr(std::string* err, const char* msg)
{
    if (err)
        *err = msg;
}

}  // namespace

uint16_t Crc16CcittFalse(const uint8_t* data, std::size_t len)
{
    // CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF, refin/refout false, xorout 0.
    uint16_t crc = 0xFFFF;
    for (std::size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint16_t>(data[i]) << 8;
        for (int bit = 0; bit < 8; ++bit) {
            if (crc & 0x8000)
                crc = static_cast<uint16_t>((crc << 1) ^ 0x1021);
            else
                crc = static_cast<uint16_t>(crc << 1);
        }
    }
    return crc;
}

bool Encode(const Frame& in, uint8_t out[kFrameSize], std::string* err)
{
    if (in.payload.size() > kPayloadMax) {
        SetErr(err, "payload longer than 54");
        return false;
    }
    if (in.version != kVersion) {
        SetErr(err, "unsupported version");
        return false;
    }
    std::memset(out, 0, kFrameSize);
    out[0] = kMagic0;
    out[1] = kMagic1;
    out[2] = in.version;
    out[3] = in.cmd;
    PutBe16(out + 4, in.seq);
    PutBe16(out + 6, static_cast<uint16_t>(in.payload.size()));
    if (!in.payload.empty())
        std::memcpy(out + kHeaderSize, in.payload.data(), in.payload.size());
    PutBe16(out + (kFrameSize - kCrcSize), Crc16CcittFalse(out, kFrameSize - kCrcSize));
    return true;
}

RxResult InterpretRx(const uint8_t raw[kFrameSize],
                     uint16_t req_seq,
                     uint8_t req_cmd,
                     bool check_match,
                     std::string* err)
{
    RxResult result;
    std::string decode_err;
    if (!Decode(raw, &result.frame, &decode_err)) {
        SetErr(err, decode_err.c_str());
        result.action = decode_err == "bad crc" ? RxAction::kDiscardCrc : RxAction::kDiscardOther;
        return result;
    }
    if (result.frame.cmd == kCmdEmpty) {
        result.action = RxAction::kIgnoreEmpty;
        return result;
    }
    if (result.frame.cmd == kCmdError) {
        if (!result.frame.payload.empty()) {
            result.has_error_code = true;
            result.error_code     = result.frame.payload[0];
        }
        if (check_match && result.frame.seq != req_seq) {
            result.action = RxAction::kMismatch;
            return result;
        }
        result.action = RxAction::kLogError;
        return result;
    }
    if (!check_match) {
        result.action = RxAction::kNoRequest;
        return result;
    }
    const uint8_t expect = static_cast<uint8_t>(req_cmd | kCmdReplyBit);
    if (result.frame.seq == req_seq && result.frame.cmd == expect)
        result.action = RxAction::kAccept;
    else
        result.action = RxAction::kMismatch;
    return result;
}

bool Decode(const uint8_t in[kFrameSize], Frame* out, std::string* err)
{
    if (!out) {
        SetErr(err, "null frame");
        return false;
    }
    if (in[0] != kMagic0 || in[1] != kMagic1) {
        SetErr(err, "bad magic");
        return false;
    }
    if (in[2] != kVersion) {
        SetErr(err, "unsupported version");
        return false;
    }
    const uint16_t len = GetBe16(in + 6);
    if (len > kPayloadMax) {
        SetErr(err, "payload length over 54");
        return false;
    }
    const uint16_t expect = Crc16CcittFalse(in, kFrameSize - kCrcSize);
    const uint16_t got    = GetBe16(in + (kFrameSize - kCrcSize));
    if (expect != got) {
        SetErr(err, "bad crc");
        return false;
    }
    out->version = in[2];
    out->cmd     = in[3];
    out->seq     = GetBe16(in + 4);
    out->payload.assign(in + kHeaderSize, in + kHeaderSize + len);
    return true;
}

bool EncodeBulkPayload(const BulkChunk& chunk, std::vector<uint8_t>* payload, std::string* err)
{
    if (!payload) {
        SetErr(err, "null payload");
        return false;
    }
    if (chunk.data.size() > kBulkDataMax) {
        SetErr(err, "bulk data longer than 48");
        return false;
    }
    if (chunk.count == 0 || chunk.index >= chunk.count) {
        SetErr(err, "bulk index/count invalid");
        return false;
    }
    payload->assign(kBulkHdrSize + chunk.data.size(), 0);
    (*payload)[0] = chunk.flags;
    (*payload)[1] = chunk.msg_id;
    PutBe16(payload->data() + 2, chunk.index);
    PutBe16(payload->data() + 4, chunk.count);
    if (!chunk.data.empty())
        std::memcpy(payload->data() + kBulkHdrSize, chunk.data.data(), chunk.data.size());
    return true;
}

bool DecodeBulkPayload(const uint8_t* data, std::size_t len, BulkChunk* chunk, std::string* err)
{
    if (!chunk) {
        SetErr(err, "null chunk");
        return false;
    }
    if (!data || len < kBulkHdrSize || len > kPayloadMax) {
        SetErr(err, "bulk payload size invalid");
        return false;
    }
    chunk->flags  = data[0];
    chunk->msg_id = data[1];
    chunk->index  = GetBe16(data + 2);
    chunk->count  = GetBe16(data + 4);
    if (chunk->count == 0 || chunk->index >= chunk->count) {
        SetErr(err, "bulk index/count invalid");
        return false;
    }
    chunk->data.assign(data + kBulkHdrSize, data + len);
    return true;
}

std::vector<BulkChunk> SplitBulk(uint8_t msg_id, const uint8_t* data, std::size_t len, std::string* err)
{
    std::vector<BulkChunk> out;
    if (len > kPubMax) {
        SetErr(err, "bulk longer than 2048");
        return out;
    }
    if (len > 0 && !data) {
        SetErr(err, "null bulk data");
        return out;
    }
    const std::size_t count = len == 0 ? 1 : (len + kBulkDataMax - 1) / kBulkDataMax;
    if (count > 0xFFFF) {
        SetErr(err, "bulk chunk count exceeds uint16");
        return out;
    }
    out.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        BulkChunk chunk;
        chunk.msg_id = msg_id;
        chunk.index  = static_cast<uint16_t>(i);
        chunk.count  = static_cast<uint16_t>(count);
        const std::size_t off = i * kBulkDataMax;
        const std::size_t n   = len > off ? std::min(kBulkDataMax, len - off) : 0;
        if (n)
            chunk.data.assign(data + off, data + off + n);
        if (i + 1 == count)
            chunk.flags = kBulkFlagLast;
        out.push_back(std::move(chunk));
    }
    return out;
}

bool ReassembleBulk(const std::vector<BulkChunk>& chunks, std::vector<uint8_t>* out, std::string* err)
{
    if (!out) {
        SetErr(err, "null output");
        return false;
    }
    out->clear();
    if (chunks.empty()) {
        SetErr(err, "no bulk chunks");
        return false;
    }
    const uint16_t count  = chunks.front().count;
    const uint8_t  msg_id = chunks.front().msg_id;
    if (count == 0) {
        SetErr(err, "bulk chunk count mismatch");
        return false;
    }
    std::vector<const BulkChunk*> ordered(count, nullptr);
    for (const auto& chunk : chunks) {
        if (chunk.msg_id != msg_id || chunk.count != count || chunk.index >= count) {
            SetErr(err, "bulk chunk header mismatch");
            return false;
        }
        if (chunk.data.size() > kBulkDataMax) {
            SetErr(err, "bulk data longer than 48");
            return false;
        }
        const bool last = (chunk.flags & kBulkFlagLast) != 0;
        if (last != (chunk.index + 1 == count)) {
            SetErr(err, "bulk last flag mismatch");
            return false;
        }
        if (ordered[chunk.index]) {
            if (ordered[chunk.index]->data == chunk.data)
                continue;
            out->clear();
            SetErr(err, "duplicate bulk index differs");
            return false;
        }
        ordered[chunk.index] = &chunk;
    }
    for (uint16_t i = 0; i < count; ++i) {
        if (!ordered[i]) {
            SetErr(err, "missing bulk index");
            return false;
        }
        if (i + 1 != count && ordered[i]->data.size() != kBulkDataMax) {
            SetErr(err, "non-final bulk chunk is short");
            return false;
        }
        out->insert(out->end(), ordered[i]->data.begin(), ordered[i]->data.end());
    }
    if (out->size() > kPubMax) {
        out->clear();
        SetErr(err, "bulk reassembled longer than 2048");
        return false;
    }
    return true;
}

bool IsAtSafeText(const std::string& text)
{
    for (unsigned char c : text) {
        if (c < 0x20 || c > 0x7E || c == '"' || c == '\\')
            return false;
    }
    return true;
}

bool BuildPubBody(const std::string& topic, const std::string& payload, std::vector<uint8_t>* body, std::string* err)
{
    if (!body) {
        SetErr(err, "null pub body");
        return false;
    }
    body->clear();
    if (!IsAtSafeText(topic) || !IsAtSafeText(payload)) {
        SetErr(err, "topic or payload not printable ASCII");
        return false;
    }
    if (topic.size() > kTopicMax) {
        SetErr(err, "topic longer than 63");
        return false;
    }
    if (topic.empty() && payload.empty())
        return true;
    if (topic.empty()) {
        body->assign(1 + payload.size(), 0);
        std::memcpy(body->data() + 1, payload.data(), payload.size());
    }
    else {
        body->assign(1 + topic.size() + payload.size(), 0);
        (*body)[0] = static_cast<uint8_t>(topic.size());
        std::memcpy(body->data() + 1, topic.data(), topic.size());
        if (!payload.empty())
            std::memcpy(body->data() + 1 + topic.size(), payload.data(), payload.size());
    }
    if (body->size() > kPubMax) {
        body->clear();
        SetErr(err, "pub longer than 2048");
        return false;
    }
    return true;
}

bool PlanPublish(const std::string& topic,
                 const std::string& payload,
                 uint8_t msg_id,
                 std::vector<Frame>* frames,
                 std::string* err)
{
    if (!frames) {
        SetErr(err, "null frame list");
        return false;
    }
    frames->clear();
    std::vector<uint8_t> body;
    if (!BuildPubBody(topic, payload, &body, err))
        return false;
    if (body.size() <= kPayloadMax) {
        Frame frame;
        frame.cmd     = kCmdPub;
        frame.payload = std::move(body);
        frames->push_back(std::move(frame));
        return true;
    }
    const auto chunks = SplitBulk(msg_id, body.data(), body.size(), err);
    if (chunks.empty())
        return false;
    frames->reserve(chunks.size());
    for (const auto& chunk : chunks) {
        Frame frame;
        frame.cmd = kCmdBulk;
        if (!EncodeBulkPayload(chunk, &frame.payload, err)) {
            frames->clear();
            return false;
        }
        frames->push_back(std::move(frame));
    }
    return true;
}

int PubRestartWaitMs(int pub_gap_ms, int since_accept_ms, bool have_accept, bool busy_retry, int since_busy_ms)
{
    if (busy_retry) {
        if (since_busy_ms < 0)
            since_busy_ms = 0;
        const int left = kPubBusyBackoffMs - since_busy_ms;
        return left > 0 ? left : 0;
    }
    if (!have_accept)
        return 0;
    if (pub_gap_ms < 0)
        pub_gap_ms = 0;
    if (since_accept_ms < 0)
        since_accept_ms = 0;
    const int left = pub_gap_ms - since_accept_ms;
    return left > 0 ? left : 0;
}

bool ParseStatus(const uint8_t* data, std::size_t len, Status* out, std::string* err)
{
    if (!out) {
        SetErr(err, "null status");
        return false;
    }
    if (!data || len != kStatusSize) {
        SetErr(err, "status length not 16");
        return false;
    }
    out->link          = data[0];
    out->mqtt_up       = data[1];
    out->csq_rssi      = data[2];
    out->csq_ber       = data[3];
    out->frames_ok     = GetBe16(data + 4);
    out->frames_size   = GetBe16(data + 6);
    out->crc_errors    = GetBe16(data + 8);
    out->header_errors = GetBe16(data + 10);
    out->drops         = GetBe16(data + 12);
    out->down_queued   = data[14];
    out->flags         = data[15];
    return true;
}

const char* ErrorName(uint8_t code)
{
    switch (code) {
    case kErrBadCmd: return "BAD_CMD";
    case kErrBadLen: return "BAD_LEN";
    case kErrBusy:   return "BUSY";
    case kErrBulk:   return "BULK";
    case kErrTooBig: return "TOO_BIG";
    case kErrParam:  return "PARAM";
    default:         return "UNKNOWN";
    }
}

const char* LinkName(uint8_t link)
{
    switch (link) {
    case 0: return "boot";
    case 1: return "wait-sim";
    case 2: return "wait-reg";
    case 3: return "wait-pdp";
    case 4: return "mqtt-connecting";
    case 5: return "mqtt-up";
    case 6: return "failed";
    default: return "unknown";
    }
}

bool IsDemoEcho(const uint8_t* data, std::size_t len)
{
    if (!data || len == 0)
        return false;
    int phase = -1;
    for (int i = 0; i < 4; ++i) {
        if (data[0] == kDemoPat[i])
            phase = i;
    }
    if (phase < 0)
        return false;
    for (std::size_t i = 0; i < len; ++i) {
        if (data[i] != kDemoPat[(phase + static_cast<int>(i)) & 3])
            return false;
    }
    return true;
}

std::string ToHex(const uint8_t* data, std::size_t len)
{
    static const char kHex[] = "0123456789ABCDEF";
    std::string       out;
    out.reserve(len * 3);
    for (std::size_t i = 0; i < len; ++i) {
        if (i)
            out.push_back(' ');
        out.push_back(kHex[data[i] >> 4]);
        out.push_back(kHex[data[i] & 0x0F]);
    }
    return out;
}

}  // namespace Ac658
}  // namespace Rv1106
