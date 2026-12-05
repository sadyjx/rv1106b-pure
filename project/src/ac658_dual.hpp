#ifndef RV1106B_AC658_DUAL_HPP
#define RV1106B_AC658_DUAL_HPP

#include <cstdint>
#include <string>

// 没焊 AC658 时编译加 -DRV1106_NO_AC658。运行时没有「是否启用模组」配置。
#ifndef RV1106_NO_AC658
#define RV1106_HAS_AC658 1
#else
#define RV1106_HAS_AC658 0
#endif

// net_path 为 mix 或 4G 时本模块独占 /dev/spidev0.0（v2 AT）。
// net_path 为 WiFi 时不占 SPI，下面的发送函数立刻返回。
// 探针不能同时打开该节点。
// StartDual / StopDual 可在进程内反复开关：Stop 让工作线程收尾当前 AT 后关掉 spidev。
// 失败只打日志，不抛到 WiFi 路径。
// 下行进 Mqtt::HandleInbound：相同 req_id 业务只处理一次（最近 32 条）。
// req_id 为空时不去重。传图用 HTTP AT PostChunked。
// 两片 CONTENT 之间可以插一条已排队的上行（不等 15s 应答）和一条短查询下行。
// 抓拍、重启、OTA 留在队列里，片间会越过它们去抽后面的短查询。
// 短查询若撞上 WiFi 正在持有的串行锁，放回队首，本片不等。

namespace Rv1106 {
namespace Ac658 {

// 模组接法写死，不进 config.json，协议也不能改。
constexpr const char* kSpiDevice      = "/dev/spidev0.0";
constexpr int         kSpiSpeedHz     = 100000;
constexpr int         kPollIntervalMs = 1000;
constexpr int         kIntGpio        = -1;  // 负值：不按配置脚采样，v2 仍武装 PHY_INT
constexpr int         kRstGpio        = -1;  // 负值：不碰复位脚
constexpr int         kV1Mode         = 0;   // v1 循环：0 演示回显
// 同一 req_id 只执行一次。1：后到的一侧仍发布已缓存的应答。
constexpr int         kDualReply      = 0;

// 编译进了模组，且当前 net_path 不是纯 WiFi。
bool PathUses4G();

void StartDual();
// 请求关掉 4G 栈。不等待线程退出（调用方可能正持有下行锁）。SPI 在当前 AT 收尾后释放。
void StopDual();
void PublishJson(const std::string& payload);
// 不入队。v1 的 in= / occluded= 文本不是云端 JSON。
void PublishText(const std::string& text);
// 读 JPEG（或与 WiFi 相同的表单文件）并排队，由 658 以 HTTP AT PostChunked 上传。
// URL 用调用方已经拼好的地址（与 WiFi 相同）。host 为空或文件打不开则打日志并跳过。
// tag：4G 那一路执行的抓拍填 req_id。WiFi 没传上去时，这条 0x0225 应答等图经 4G 传完、填上 4G 的地址再发。
// 返回是否排进了 4G 图队列。
bool PostImageFile(const std::string& url, const std::string& path, const std::string& tag = std::string());
// 4G 的 MQTT 在线：链路已起、模组没在重连。不是「模组是否焊上」。
bool Online();
// SPI/658 是否已经有结论。没开过 SPI、也还没连续打开失败、线程也没停过时为 false。
bool ModulePresenceKnown();
// 模组/658 链路在：当前 SPI 会话还在。没 SIM、未驻网仍算插入。
// 整个运行期连续 3 次 Open/Start 失败才算未插入（启动重试和会话丢失后的重开共用这一计数）。
// MCU 软重启 / AT 暂死只恢复链路，不改插入。4G 线程停掉、会话主动释放则立即未插入。
// 与 net_path、Online() 无关。
bool ModuleInserted();
// 4G 数据面：最近一次起链越过拨号，或周期查询到 attach+IP，或 ac658_link state=up。
// 恢复、拨号失败、查不到地址、会话丢失都会清掉。不是单看 MQTT Online()，也不会一旦为真就不再变。
bool CellDataReady();
// 模组侧 PDP 地址。4G 工作线程只读刷新：CEREG 已注册且 CGATT=1 才读
// AT+CGPADDR，没有地址再读 CGPADDR=1 和 AT+MIPCALL?，不拨号。
// 不在线、未注册、未附着或读不到时为空串。0x0100 走 4G 时用它，应答线程不要现查 AT。
std::string ModuleIp();
// 4G 信号 RSSI（dBm），由模组 AT+CSQ 换算：-113 + 2 × csq。4G 连着时每 10 s 更新一次，下载 OTA 期间保持下载前的值。
// 4G 不在线、还没查到或模组回 99 时为 0（与 WiFi 的 rssi() 读不到时相同）。
// LTE 下 RSSI 含邻区干扰和底噪，数值大不代表链路好，要看质量得用 RSRP / SINR（AT+MUESTATS="cell"）。
int Rssi();
// SIM 卡的 IMSI（AT+CIMI）和 ICCID（AT+MCCID）。4G 工作线程起链时读，读到后本进程不再读。
// 还没读到、纯 WiFi 从没起过 4G、或没焊模组时为空串。0x0100 / 0x0200 不管走哪条链路都带上。
std::string SimImsi();
std::string SimIccid();
// 4G 模组状态，供 0x0100 / 0x0200。工作线程写，应答线程只读。
// state：ok / mcu_link_fault / modem_register_fault / modem_cloud_fault / degraded / not_applicable。
// 纯 WiFi（不用 4G）为 not_applicable。
void Modem4gState(std::string& state);
// 独占模组把 url 下载到 path（先写 path.part，收全后改名），阻塞调用线程，由 4G 工作线程执行。
// 成功返回空串，否则返回原因。https 由模组做 TLS、不校验证书，调用方必须核对 MD5。
std::string DownloadFile(const std::string& url, const std::string& path, int timeout_s);
// 经 4G 模组发一次短 HTTP POST。4G 未在线、已有一份在等、或超时返回空串。
// HTTP 200 返回响应体。content_type 是 MHTTPCFG header 的整行。
std::string HttpPost(const std::string& url, const std::string& body, const std::string& content_type, int timeout_ms);
// 立刻经 4G 发一条上行并等模组回 +MQTTPUB（OTA 在 exit(0) 前报结果用）。4G 不在线或超时返回 false。
bool PublishJsonWait(const std::string& payload, int timeout_ms);
// WiFi 的云端 MQTT 发出一条上行（应答、上报）后调用。留 2 min；WiFi 判出断开时，把最后一次确认在线之后发的经 4G 补发。
void NoteWifiUp(const std::string& payload);
// WiFi 正常时传图失败调用（这时不转 4G）。留 2 min；WiFi 判出断开时经 4G 补传。
void HoldFailedImage(const std::string& url, const std::string& path, const std::string& tag = std::string());
// 监控线程判出 WiFi 断开时调用。alive_mts：WiFi 最后一次确认在线的时刻（Utils::MTs()）。
void OnWifiDown(int64_t alive_mts);
// 云端地址改了（0x0600）。4G 工作线程在下一轮断开模组上的旧连接（MQTTDISC），按新地址重新起链。
// 只置标志、不等。4G 没起链或纯 WiFi 时也安全：下次起链本来就读新地址。
void RebindHost();

}  // namespace Ac658
}  // namespace Rv1106

#endif
