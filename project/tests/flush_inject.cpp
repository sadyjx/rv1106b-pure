// 临时验证工具：精确复刻生产 DoFlush 的写入方式（open O_TRUNC|O_SYNC + write + close），
// 并在指定的"写入时间点"触发真实看门狗硬件复位，验证部分写入的真实产物。
// 注入点 -p:
//   0 = 写主文件到一半时复位
//   1 = 主文件写完、写备份之前复位
//   2 = 写备份文件到一半时复位
//   3 = 主备全部写完（对照，不应损坏）
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <getopt.h>
#include <iostream>
#include <string>
#include <unistd.h>

#include "json.hpp"      // 生产同款 nlohmann json（dump 出与生产一致的 667B 配置）
#include "watchdog.hpp"  // 生产同款看门狗复位

using json = nlohmann::json;

static const char* CONFIG_MAIN = "/userdata/config.json";
static const char* CONFIG_BAK  = "/userdata/config.json.bak";

// 复刻生产 Struct 序列化结果（关键字段一致，长度 ~667B，与真实 config.json 相同）
static std::string MakeConfigJson()
{
    json j;
    j["ap_password"]              = "87654321";
    j["ap_ssid"]                  = "ZD101";
    j["box_id"]                   = 0;
    j["camera_scan_keywords"]     = {"camera", "ipcam", "dvr"};
    j["camera_scan_period"]       = 60;
    j["camera_scan_way"]          = 1;
    j["config_change_timestamp"]  = 1774074058841LL;
    j["enable_box"]               = true;
    j["enable_camera_scan"]       = true;
    j["enable_daily_reboot"]      = true;
    j["enable_img"]               = false;
    j["enable_led"]               = true;
    j["enable_mqtt_inout_report"] = 1;
    j["enable_offline_auto_reboot"] = true;
    j["enable_rtmp"]              = false;
    j["hex_valid_hours"]          = 240000;
    j["host"]                     = "192.168.31.199";
    j["in_count"]                 = 0;
    j["in_eg_out"]                = true;
    j["last_in_room"]             = 0;
    j["mobile_ip"]                = "";
    j["out_count"]                = 0;
    j["password"]                 = "aihh26..";
    j["project_code"]             = "";
    j["reboot_cnt"]               = 12;
    j["reboot_time"]              = 1609635140792LL;
    j["rect"]                     = {{"h", 0}, {"w", 0}, {"x", 0}, {"y", 0}};
    j["room_name"]                = "";
    j["run_hours"]                = 660;
    j["ssid"]                     = "sadyjx";
    return j.dump();
}

static int g_inject   = -1;
static int g_file_seq = 0;  // 0=主 1=备

static void ResetNow(const char* msg)
{
    std::cout << "[INJECT] " << msg << std::endl;
    std::cout.flush();
    Rv1106::EnableWatchdog(1);  // TOP=0, ~2.7ms 后硬件复位
    for (;;)
        sleep(1);  // 等复位（永不返回）
}

// 分块写入；在指定分块后检查注入点，命中即硬件复位
static void WriteChunksWithInject(int fd, const char* data, size_t len)
{
    const size_t chunk = 128;
    size_t       off   = 0;
    while (off < len) {
        size_t   n  = std::min(chunk, len - off);
        ssize_t  wr = write(fd, data + off, n);
        if (wr <= 0) {
            perror("write");
            exit(1);
        }
        off += (size_t)wr;
        std::cout << "[W] " << (g_file_seq == 0 ? "MAIN" : "BAK") << " wrote " << off << "/" << len << std::endl;

        if (g_inject == 0 && g_file_seq == 0 && off >= len / 2)
            ResetNow("reset while writing MAIN half");
        if (g_inject == 2 && g_file_seq == 1 && off >= len / 2)
            ResetNow("reset while writing BACKUP half");
    }
}

// 复刻生产 DoFlush：open(O_WRONLY|O_CREAT|O_TRUNC|O_SYNC) -> write -> close
static void DoFlush(const char* filename, bool is_backup)
{
    g_file_seq = is_backup ? 1 : 0;
    int fd = open(filename, O_WRONLY | O_CREAT | O_TRUNC | O_SYNC, 0644);
    if (fd == -1) {
        perror("open");
        exit(1);
    }
    auto raw = MakeConfigJson();
    WriteChunksWithInject(fd, raw.c_str(), raw.length());
    if (close(fd) != 0) {
        perror("close");
        exit(1);
    }
}

int main(int argc, char* argv[])
{
    int opt;
    while ((opt = getopt(argc, argv, "m:b:p:")) != -1) {
        switch (opt) {
            case 'm': CONFIG_MAIN = optarg; break;
            case 'b': CONFIG_BAK = optarg; break;
            case 'p': g_inject = atoi(optarg); break;
            default: break;
        }
    }
    if (g_inject < 0 || g_inject > 4) {
        std::cerr << "usage: flush_inject -p 0|1|2|3|4  (0=写主一半 1=主备之间 2=写备一半 3=全部写完对照)" << std::endl;
        return 1;
    }
    std::cout << "[flush_inject] inject=" << g_inject << " main=" << CONFIG_MAIN << " bak=" << CONFIG_BAK << std::endl;

    if (g_inject == 1) {
        DoFlush(CONFIG_MAIN, false);
        ResetNow("reset between MAIN done and BACKUP start");
    }

    DoFlush(CONFIG_MAIN, false);  // 注入0 可能在此复位
    DoFlush(CONFIG_BAK, true);    // 注入2 可能在此复位

    if (g_inject == 4) {
        std::cout << "[INJECT] reset right after both files fully written (O_SYNC done)" << std::endl;
        std::cout.flush();
        Rv1106::EnableWatchdog(1);
        for (;;)
            sleep(1);
    }

    std::cout << "[flush_inject] flush completed without reset (inject=3 or missed)" << std::endl;
    return 0;
}
