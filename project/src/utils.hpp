#ifndef __UTILS_HPP__
#define __UTILS_HPP__

#include <chrono>
#include <ctime>
#include <mutex>
#include <string>

#include <arpa/inet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

// #include "File_io.h"
#include "config.hpp"
#include "uuid4.h"
#include "helper.hpp"

#include "hv/md5.h"

extern std::mutex systime_mtx;
extern std::mutex systime_delay_sync_mtx;
extern int64_t    sync_self_ts;
extern int64_t    sync_recv_ts;
void SystimeDelaySync();  //!< 调用时须已持有 systime_mtx

namespace Rv1106 {
    struct Utils
    {
        static std::string IpAddr(const std::string& if_name = "wlan0")
        {
            int          fd;
            struct ifreq ifr;

            fd = socket(AF_INET, SOCK_DGRAM, 0);
            if (fd < 0) {
                perror("socket");
                return "";
            }
            strncpy(ifr.ifr_name, if_name.c_str(), IFNAMSIZ - 1);

            // 获取 IP 地址
            if (ioctl(fd, SIOCGIFADDR, &ifr) < 0) {
                perror("ioctl SIOCGIFADDR");
                close(fd);
                return "";
            }

            struct sockaddr_in* ip_addr = (struct sockaddr_in*)&ifr.ifr_addr;
            char                ip_buf[INET_ADDRSTRLEN];
            if (!inet_ntop(AF_INET, &ip_addr->sin_addr, ip_buf, INET_ADDRSTRLEN)) {
                perror("inet_ntop (IP)");
                close(fd);
                return "";
            }
            close(fd);
            return std::string(ip_buf);
        }
        static std::array<uint8_t, 4> HexIpAddr(const std::string& if_name = "wlan0")
        {
            std::array<uint8_t, 4> ret;
            inet_pton(AF_INET, IpAddr(if_name).c_str(), ret.data());
            return ret;
        }
        static std::array<uint8_t, 6> HexMacAddr(const std::string& if_name = "wlan0")
        {
            std::array<uint8_t, 6> ret;
            int                    fd = socket(AF_INET, SOCK_DGRAM, 0);
            if (fd < 0) {
                perror("socket");
                return ret;
            }

            struct ifreq ifr;
            strncpy(ifr.ifr_name, if_name.c_str(), IFNAMSIZ - 1);

            if (ioctl(fd, SIOCGIFHWADDR, &ifr) < 0) {
                perror("ioctl SIOCGIFHWADDR");
                close(fd);
                return ret;
            }
            close(fd);

            unsigned char* mac = (unsigned char*)ifr.ifr_hwaddr.sa_data;
            for (int i = 0; i < 6; ++i) {
                ret[i] = mac[i];
            }
            return ret;
        }

        static std::string MacAddr(const std::string& if_name = "wlan0")
        {
            auto mac = HexMacAddr(if_name);
            char mac_buf[18];
            snprintf(mac_buf, sizeof(mac_buf), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4],
                     mac[5]);
            return std::string(mac_buf);
        }

        static int64_t Ts()
        {
            return ::Rv1106::Ts();
        }

        static inline int64_t MTs()
        {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
        }

        static void SyncTs(int64_t ts)
        {
            struct timespec _ts
            {
                .tv_sec = ts / 1000, .tv_nsec = (long int)(ts % 1000) * 1000000,
            };
            std::unique_lock<std::mutex> ul(systime_mtx, std::defer_lock);
            if (ul.try_lock()) {
                std::cout << "[Systime] Sync to " << ts << std::endl;
                clock_settime(CLOCK_REALTIME, &_ts);
                std::lock_guard<std::mutex> lg(systime_delay_sync_mtx);
                sync_self_ts = 0;
                sync_recv_ts = 0;
            }
            else {
                std::cout << "[Systime] Skip sync, systime occupied by nmap" << std::endl;
                std::lock_guard<std::mutex> lg(systime_delay_sync_mtx);
                sync_self_ts = Ts();
                sync_recv_ts = ts;
            }
        }

        static std::string OtaVer()
        {
            try {
                std::ifstream ifs("/userdata/rv1106b_daemon.sh");
                char          buf[100];
                ifs.getline(buf, sizeof(buf));
                memset(buf, 0, sizeof(buf));
                ifs.getline(buf, sizeof(buf));
                std::string ver(buf);
                auto        pos = ver.find("OTA_VER=");
                if (pos == std::string::npos) {
                    return "unknown";
                }
                ver = ver.substr(pos + strlen("OTA_VER="));
                return ver;
            }
            catch (...) {
                return "unknown";
            }
        }

        static std::string UUID()
        {
            char uuid[37];  //!< confirm uuid has inited
            uuid4_generate(uuid);
            return std::string(uuid);
        }

        static inline char i2hex(unsigned char i) { return i < 10 ? i + '0' : i - 10 + 'a'; }

        static std::string MD5(const std::string& path)
        {
            std::ifstream ifs(path, std::ios::binary);
            // 打不开（比如 OTA 下载失败没生成文件）就返回空串。以前 eof 永远不置位，下面的循环出不来。
            if (!ifs.is_open())
                return {};
            ifs.seekg(0, std::ios::end);
            std::streamsize size = ifs.tellg();
            ifs.seekg(0, std::ios::beg);

            unsigned char digest[16];
            HV_MD5_CTX    ctx;
            HV_MD5Init(&ctx);
            std::vector<char> buffer(1024 * 1024);
            while (true) {
                size = ifs.read(buffer.data(), buffer.size()).gcount();
                if (size > 0)
                    HV_MD5Update(&ctx, (unsigned char*)buffer.data(), size);
                if (!ifs)
                    break;
            }
            HV_MD5Final(&ctx, digest);

            char md5[33] = {0};
            for (int i = 0; i < 16; ++i) {
                md5[i * 2]     = i2hex(digest[i] >> 4);
                md5[i * 2 + 1] = i2hex(digest[i] & 0x0F);
            }
            md5[32] = '\0';
            return std::string(md5);
        }

        static float ReadCpuTemp()
        {
            std::ifstream ifs("/sys/class/thermal/thermal_zone0/temp");
            if (!ifs) return -1.0f;
            int temp_millideg;
            ifs >> temp_millideg;
            return temp_millideg / 1000.0f;
        }
    };
}  // namespace Rv1106

#endif
