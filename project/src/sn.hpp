#ifndef __SN_HPP__
#define __SN_HPP__

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <sys/ioctl.h>
#include <unistd.h>

namespace Rv1106 {

    static constexpr uint32_t VENDOR_REQ_TAG = 0x56524551;
    static constexpr uint16_t VENDOR_SN_ID   = 1;
    static constexpr uint32_t VENDOR_MAX_SIZE = 1024;

#define VENDOR_READ_IO _IOW('v', 0x01, unsigned int)

#pragma pack(push, 1)
    struct vendor_req
    {
        uint32_t tag;
        uint16_t id;
        uint16_t len;
        uint8_t  data[VENDOR_MAX_SIZE];
    };
#pragma pack(pop)

    // 去掉读取带来的终止符。不删中间的其它字符，小写 a 也不会被改成 A。
    inline std::string StripSnTerminators(std::string s)
    {
        s.erase(std::remove_if(s.begin(), s.end(), [](char c) {
                    return c == '\0' || c == '\n' || c == '\r';
                }),
                s.end());
        return s;
    }

    // 只看清终止符之后的最后一个字符。成功读到且末位是大写 A 才是新板。
    // read_ok 为假表示这次没读到（设备还没起来或 ioctl 失败），调用方不得把这个空结果缓存成最终结论。
    struct BoardDecision
    {
        bool        final_decision = false;
        bool        rgb            = false;
        const char* reason         = "sn_unread";
    };

    inline BoardDecision DecideBoard(bool read_ok, const std::string& raw)
    {
        BoardDecision d;
        if (!read_ok)
            return d;
        const std::string s = StripSnTerminators(raw);
        d.final_decision    = true;
        if (s.empty()) {
            d.reason = "sn_empty";
            return d;
        }
        if (s.back() == 'A') {
            d.rgb    = true;
            d.reason = "sn_suffix_A";
            return d;
        }
        d.reason = "sn_suffix_not_A";
        return d;
    }

    struct Sn
    {
        struct Attempt
        {
            bool        ok = false;
            std::string text;
        };

        // log_fail：0x0100 等业务读取失败时照旧打日志。认板轮询传 false，避免 vendor 节点还没起来时刷屏。
        static Attempt ReadAttempted(bool log_fail)
        {
            int fd = open("/dev/vendor_storage", O_RDWR);
            if (fd < 0) {
                if (log_fail)
                    std::cerr << "[Sn] open /dev/vendor_storage failed" << std::endl;
                return {};
            }

            vendor_req req;
            std::memset(&req, 0, sizeof(req));
            req.tag = VENDOR_REQ_TAG;
            req.id  = VENDOR_SN_ID;
            req.len = VENDOR_MAX_SIZE;

            if (ioctl(fd, VENDOR_READ_IO, &req) != 0) {
                if (log_fail)
                    std::cerr << "[Sn] ioctl VENDOR_READ_IO failed" << std::endl;
                close(fd);
                return {};
            }

            close(fd);
            Attempt out;
            out.ok = true;
            if (req.len == 0)
                return out;
            out.text = std::string(reinterpret_cast<char*>(req.data), req.len - 1);
            return out;
        }

        static std::string Read()
        {
            const Attempt a = ReadAttempted(true);
            return a.ok ? a.text : "";
        }

        // 末位大写 A 才是新板。读失败不缓存，下次再读。读成功（含空串）才定论。
        static bool BoardIsRgb()
        {
            static bool        latched = false;
            static bool        rgb     = false;
            static const char* reason  = "sn_unread";
            if (latched)
                return rgb;
            const Attempt      a = ReadAttempted(false);
            const BoardDecision d = DecideBoard(a.ok, a.text);
            if (!d.final_decision) {
                static bool logged = false;
                if (!logged) {
                    logged = true;
                    std::cerr << "[Sn] board=mono reason=sn_unread (retry until vendor storage answers)" << std::endl;
                }
                return false;
            }
            latched = true;
            rgb     = d.rgb;
            reason  = d.reason;
            std::cerr << "[Sn] board=" << (rgb ? "rgb" : "mono") << " reason=" << reason << std::endl;
            return rgb;
        }
    };

}  // namespace Rv1106

#endif
