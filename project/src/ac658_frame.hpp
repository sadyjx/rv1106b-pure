#ifndef RV1106B_AC658_FRAME_HPP
#define RV1106B_AC658_FRAME_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// 正式协议帧编解码，与从机 docs/spi_protocol.md 的帧头、CRC、命令号一致。
// 不依赖 spidev / GPIO，主机单测直接编译这一层。
//
// 布局：
//   0..1  魔数 A5 5A
//   2     版本，当前只认 1
//   3     命令
//   4..5  序号，uint16 大端
//   6..7  有效载荷长度，uint16 大端，0..54
//   8..61 载荷，不足补 0
//   62..63 CRC-16/CCITT-FALSE，大端（高字节在前）。
//          多项式 0x1021，初值 0xFFFF，输入输出都不反转，结果不异或。
//          校验字节 0..61：8 字节帧头 + 54 字节数据区（未用的数据字节按 0 参与）。
//          CRC 自身不参与。标准校验："123456789" -> 0x29B1。
// 从机回复在下一次事务的 MISO 上带回。
// 回复 seq 与请求相同，cmd = 请求 cmd | 0x80（PING=1 回 0x81）。
// cmd=0 是空帧，忽略。cmd=0xFF 是错误，数据区第 1 字节为错误码。
// CRC 错误只丢弃并计数，不当成链路故障。
// 两次 CS 事务至少间隔 kMinCsGapMs，默认时钟 kDefaultSpeedHz。

namespace Rv1106 {
namespace Ac658 {

constexpr std::size_t kFrameSize   = 64;
constexpr std::size_t kHeaderSize  = 8;
constexpr std::size_t kCrcSize     = 2;
constexpr std::size_t kPayloadMax  = 54;
constexpr uint8_t     kMagic0      = 0xA5;
constexpr uint8_t     kMagic1      = 0x5A;
constexpr uint8_t     kVersion     = 1;
constexpr uint8_t     kCmdReplyBit = 0x80;
constexpr uint8_t     kCmdEmpty    = 0;
constexpr uint8_t     kCmdError    = 0xFF;
constexpr int         kDefaultSpeedHz    = 100000;
constexpr int         kMinCsGapMs        = 1;
constexpr int         kDefaultPubGapMs   = 350;
constexpr int         kPubBusyBackoffMs  = 100;

enum Cmd : uint8_t {
    kCmdPing   = 1,
    kCmdStatus = 2,
    kCmdPub    = 3,
    kCmdCfg    = 4,
    kCmdDown   = 5,
    kCmdBulk   = 6,
    kCmdImg    = 7,
};

// BULK 载荷：flags(1, bit0=最后一片) msg_id(1) index(2,BE) count(2,BE) data(最多 48)
constexpr uint8_t     kBulkFlagLast = 0x01;
constexpr std::size_t kBulkHdrSize  = 6;
constexpr std::size_t kBulkDataMax  = kPayloadMax - kBulkHdrSize;
constexpr std::size_t kPubMax       = 2048;
constexpr std::size_t kTopicMax     = 63;
constexpr std::size_t kStatusSize   = 16;
constexpr const char* kDefaultTopic = "watch/ab5682c/data";

enum ErrCode : uint8_t {
    kErrBadCmd = 1,
    kErrBadLen = 2,
    kErrBusy   = 3,
    kErrBulk   = 4,
    kErrTooBig = 5,
    kErrParam  = 6,
    kErrImg    = 7,
};

constexpr uint8_t kDemoTx[4]  = {0x9F, 0x00, 0x01, 0x00};
constexpr uint8_t kDemoPat[4] = {0xA1, 0xB2, 0xC3, 0xD4};

struct Frame {
    uint8_t              version = kVersion;
    uint8_t              cmd     = 0;
    uint16_t             seq     = 0;
    std::vector<uint8_t> payload;
};

struct BulkChunk {
    uint8_t              flags   = 0;
    uint8_t              msg_id  = 0;
    uint16_t             index   = 0;
    uint16_t             count   = 0;
    std::vector<uint8_t> data;
};

uint16_t Crc16CcittFalse(const uint8_t* data, std::size_t len);

bool Encode(const Frame& in, uint8_t out[kFrameSize], std::string* err);
bool Decode(const uint8_t in[kFrameSize], Frame* out, std::string* err);

enum class RxAction {
    kDiscardCrc,     // CRC 错，调用方计数后丢掉
    kDiscardOther,   // 魔数/版本不对，丢掉，不记成 CRC 错
    kIgnoreEmpty,    // cmd=0
    kLogError,       // cmd=0xFF，error_code 有效时取数据区第 1 字节
    kAccept,         // seq 相同且 cmd == 请求 | 0x80
    kMismatch,       // 帧合法，但 seq/cmd 对不上这次请求
    kNoRequest,      // 还没有待匹配的请求（第一拍）
};

struct RxResult {
    RxAction action         = RxAction::kDiscardOther;
    uint8_t  error_code     = 0;
    bool     has_error_code = false;
    Frame    frame;
};

// check_match 为 false 时不按 seq/cmd 判接受，仍处理空帧、0xFF 和 CRC。
RxResult InterpretRx(const uint8_t raw[kFrameSize], uint16_t req_seq, uint8_t req_cmd, bool check_match, std::string* err);

bool EncodeBulkPayload(const BulkChunk& chunk, std::vector<uint8_t>* payload, std::string* err);
bool DecodeBulkPayload(const uint8_t* data, std::size_t len, BulkChunk* chunk, std::string* err);

// 失败时返回空 vector，并写 err。超过 2048 或 count 超过 uint16 也失败。
std::vector<BulkChunk> SplitBulk(uint8_t msg_id, const uint8_t* data, std::size_t len, std::string* err);
// 相同 index 且数据相同则忽略；数据不同则整条失败。拼完超过 2048 失败。
// 这是整批重组：缺片、msg_id 或 count 不一致直接失败，不会从新片重新开始。
bool ReassembleBulk(const std::vector<BulkChunk>& chunks, std::vector<uint8_t>* out, std::string* err);

// topic 为空表示默认 watch/ab5682c/data（data[0]=0，空 payload 时整段长度为 0）。
// topic 与 payload 必须是可打印 ASCII，且不含 " 和 \。
bool BuildPubBody(const std::string& topic, const std::string& payload, std::vector<uint8_t>* body, std::string* err);
// 放得进 54 字节则一帧 PUB，否则拆成 BULK。seq 由调用方填写。
bool PlanPublish(const std::string& topic,
                 const std::string& payload,
                 uint8_t msg_id,
                 std::vector<Frame>* frames,
                 std::string* err);

// 下一条 PUB 整消息还要等多少毫秒。0 表示现在可以发。
// BULK 的后续分片不算新消息。busy_retry 时只按 kPubBusyBackoffMs，不再叠加 pub 间隔。
// PING / STATUS 不要走这里。
int PubRestartWaitMs(int pub_gap_ms, int since_accept_ms, bool have_accept, bool busy_retry, int since_busy_ms);

struct Status {
    uint8_t  link          = 0;
    uint8_t  mqtt_up       = 0;
    uint8_t  csq_rssi      = 0;
    uint8_t  csq_ber       = 0;
    uint16_t frames_ok     = 0;
    uint16_t frames_size   = 0;
    uint16_t crc_errors    = 0;
    uint16_t header_errors = 0;
    uint16_t drops         = 0;
    uint8_t  down_queued   = 0;
    uint8_t  flags         = 0;
};

bool ParseStatus(const uint8_t* data, std::size_t len, Status* out, std::string* err);
const char* ErrorName(uint8_t code);
const char* LinkName(uint8_t link);

// 整段都是 A1 B2 C3 D4 的某个循环移位才算通。空、全 0、全 FF 都不算。
bool IsDemoEcho(const uint8_t* data, std::size_t len);

std::string ToHex(const uint8_t* data, std::size_t len);

}  // namespace Ac658
}  // namespace Rv1106

#endif
