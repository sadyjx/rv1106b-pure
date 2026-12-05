#ifndef __WIFI_HPP__
#define __WIFI_HPP__

#include <iostream>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>

#include <array>
#include <atomic>
#include <string>

#include "config.hpp"

extern "C" {
int mode_change(char is_ap);
int ap_enable(const char* ssid, const char* pass);
int sta_connect(const char* ssid, size_t ssid_len, const char* pass, size_t pass_len);
int is_wifi_sta_mode(void);
int wifi_ap_sta_count(void);
int wifi_scan_find_best_ssid(const char* prefix, char* ssid, size_t ssid_size);
int clear_wifi_config(void);
int wifi_set_auto_reconn(int enable);
}

namespace Rv1106 {
    class Wifi
    {
        static constexpr const char* DEFAULT_AP_SSID     = "rv1106b";
        static constexpr const char* DEFAULT_AP_PASSWORD = "12345678";

    public:
        static bool ClearSavedConfig()
        {
            std::cout << "[WIFI] clear saved wifi config" << std::endl;
            if (clear_wifi_config())
                return true;

            std::cerr << "[WIFI] clear saved wifi config failed" << std::endl;
            return false;
        }

        // net_path=4G 时为真。STA/AP 看到它就不再把网卡拉起来。
        static bool NicDown() { return nic_down.load(); }

        // 关固件自动重连，清掉模组里记住的热点，再 ifconfig down。SSID 仍在 config.json。
        // 不卸 atbm 驱动：/dev/atbm_ioctl 还要给版本检测用，卸掉会把看门狗打进重启。
        static void DownNic()
        {
            nic_down.store(true);
            std::cout << "[WIFI] net_path=4G, ifconfig wlan0 down" << std::endl;
            wifi_set_auto_reconn(0);
            clear_wifi_config();
            const int rc = ::system("ifconfig wlan0 down");
            if (rc != 0)
                std::cerr << "[WIFI] ifconfig wlan0 down rc=" << rc << std::endl;
        }

        static void UpNic()
        {
            std::cout << "[WIFI] ifconfig wlan0 up" << std::endl;
            const int rc = ::system("ifconfig wlan0 up");
            if (rc != 0)
                std::cerr << "[WIFI] ifconfig wlan0 up rc=" << rc << std::endl;
            wifi_set_auto_reconn(1);
            nic_down.store(false);
        }

        // 按配置里的 SSID 重新连。纯 4G 时直接返回。
        static void BringUpSaved()
        {
            if (NicHeld())
                return;
            const auto ssid = Config::manager.GetSsid();
            const auto pass = Config::manager.GetPassword();
            if (!ssid.empty()) {
                if (Config::manager.IsDefaultStaWifi())
                    STAWithPrefixDiscovery(Config::DEFAULT_STA_DISCOVERY_PREFIX, Config::DEFAULT_STA_PASSWORD);
                else
                    STA(ssid, pass);
            }
            else
                AP(Config::manager.GetApSsid(), Config::manager.GetApPassword());
        }

        // 指示模式切 STA/AP：不改 net_path，不 StopDual。网卡若被纯 4G 关掉则先 up。
        static void IndicatorSta()
        {
            if (nic_down.load())
                UpNic();
            std::cout << "[WIFI] indicator STA, net_path unchanged" << std::endl;
            for (int i = 0; i < 3 && !mode_change(0); i++) {
                std::cerr << "mode_change(0) failed" << std::endl;
                std::this_thread::yield();
            }
            if (Config::manager.IsDefaultStaWifi()) {
                std::array<char, 33> discovered_ssid{};
                int scan_result = wifi_scan_find_best_ssid(Config::DEFAULT_STA_DISCOVERY_PREFIX,
                                                           discovered_ssid.data(),
                                                           discovered_ssid.size());
                if (scan_result > 0) {
                    ConnectSta(discovered_ssid.data(), Config::DEFAULT_STA_PASSWORD, "WPA2", false);
                    return;
                }
            }
            const auto ssid = Config::manager.GetSsid();
            const auto pass = Config::manager.GetPassword();
            if (!ssid.empty())
                ConnectSta(ssid, pass, "WPA2", true);
        }

        static void IndicatorAp()
        {
            if (nic_down.load())
                UpNic();
            std::cout << "[WIFI] indicator AP, net_path unchanged" << std::endl;
            const auto ssid = Config::manager.GetApSsid();
            const auto pass = Config::manager.GetApPassword();
            for (int i = 0; i < 3 && !mode_change(1); i++) {
                std::cerr << "mode_change(1) failed" << std::endl;
                std::this_thread::yield();
            }
            for (int i = 0; i < 3 && !ap_enable(ssid.c_str(), pass.c_str()); i++) {
                std::cerr << "ap_enable failed" << std::endl;
                std::this_thread::yield();
            }
        }

        static void AP(const std::string& ssid     = DEFAULT_AP_SSID,
                       const std::string& password = DEFAULT_AP_PASSWORD,
                       const std::string  mgmt     = "WPA2")
        {
            if (NicHeld())
                return;
            std::cout << "[WIFI] try to enable AP mode" << std::endl;
            for (int i = 0; i < 3 && !mode_change(1); i++) {
                std::cerr << "mode_change(1) failed" << std::endl;
                std::this_thread::yield();
            }
            for (int i = 0; i < 3 && !ap_enable(ssid.c_str(), password.c_str()); i++) {
                std::cerr << "ap_enable failed" << std::endl;
                std::this_thread::yield();
            }
        }

        static void STA(const std::string& ssid,
                        const std::string& password,
                        const std::string  mgmt              = "WPA2",
                        bool               persist_to_config = true)
        {
            if (NicHeld())
                return;
            EnterStaMode();
            ConnectSta(ssid, password, mgmt, persist_to_config);
        }

        static void STAWithPrefixDiscovery(const std::string& prefix, const std::string& password)
        {
            if (NicHeld())
                return;
            EnterStaMode();

            std::array<char, 33> discovered_ssid{};
            int scan_result = wifi_scan_find_best_ssid(prefix.c_str(), discovered_ssid.data(), discovered_ssid.size());
            if (scan_result > 0) {
                std::cout << "[WIFI] connect discovered SSID " << discovered_ssid.data() << std::endl;
                ConnectSta(discovered_ssid.data(), password, "WPA2", false);
                return;
            }

            if (scan_result < 0)
                std::cerr << "[WIFI] scan failed, fall back to configured default SSID" << std::endl;
            else
                std::cout << "[WIFI] no matching SSID, fall back to configured default SSID" << std::endl;
        }

        struct Info
        {
            std::string ssid, password, mgmt;
            bool        persist_to_config = true;
        };
        static Info GetLastWifi() { return lastWifi; }

        static bool isStaChangeSta;

    private:
        static std::atomic<bool> nic_down;

        static bool NicHeld() { return nic_down.load() || Config::manager.GetNetPath() == "4G"; }

        static void EnterStaMode()
        {
            if (NicHeld())
                return;
            bool curr_is_sta = is_wifi_sta_mode();
            isStaChangeSta   = curr_is_sta;
            std::cout << "[WIFI] try to enable STA mode" << std::endl;
            for (int i = 0; i < 3 && !mode_change(0); i++) {
                std::cerr << "mode_change(0) failed" << std::endl;
                std::this_thread::yield();
            }
        }

        static void ConnectSta(const std::string& ssid,
                               const std::string& password,
                               const std::string& mgmt,
                               bool               persist_to_config)
        {
            sta_connect(ssid.data(), ssid.size(), password.data(), password.size());  //!< must call 2 times to connect
            for (int i = 0; i < 3 && !sta_connect(ssid.data(), ssid.size(), password.data(), password.size()); i++) {
                std::cerr << "sta_connect failed" << std::endl;
                std::this_thread::yield();
            }
            lastWifi = {ssid, password, mgmt, persist_to_config};
        }
        static Info lastWifi;
    };
}  // namespace Rv1106

#endif
