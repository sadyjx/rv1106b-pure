#ifndef RV1106B_AC658_LINK_HPP
#define RV1106B_AC658_LINK_HPP

// net_path 为 WiFi，或编译时没接模组（-DRV1106_NO_AC658）时立刻返回，不打开 spidev。
// 否则 StartIfEnabled 只启动 v2 双发（ac658_dual），独占 /dev/spidev0.0，不跑 v1 PUB 循环。
// PublishText 仍给 main.cc 调用，但不把 v1 的 in= / occluded= 文本送上云端 topic。

#include <string>

namespace Rv1106 {
namespace Ac658 {

void StartIfEnabled();

// 调用点保留。v2 双发不把这段 ASCII 发到云端 topic；平台报文走 Mqtt::ActivelyPublish。
void PublishText(const std::string& text);

}  // namespace Ac658
}  // namespace Rv1106

#endif
