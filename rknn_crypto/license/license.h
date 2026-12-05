//
// Created by ThinkPad on 2021-04-20.
//

#ifndef FACELICENSE_LICENSE_H
#define FACELICENSE_LICENSE_H

#include "../entity/LicenseEntity.h"
// #include "../entity/XcEntity.h"
#include <jni.h>
#include <string>

class License
{
public:
    static bool Activate(const std::string& url);
    // 与 Activate 相同的 JSON（device_key / ip / sn_dt）。wlan0 没有地址时 ip 为 0.0.0.0。
    static std::string BuildActivateBody();
    // 只走本机 httplib。通路失败（连不上、超时、非 200、空 body）返回空串。拿到响应体则原样返回。
    static std::string PostHttp(const std::string& url, const std::string& content);
    // 解析激活响应并写入 license 文件。服务器已应答但业务失败也返回 false。
    static bool ConsumeResponse(const std::string& response);
    static void ClearLicense();
    static bool Verify();
    static bool ActivateText(const std::string& text);
    static int  VerifyLocal();

private:
    static LicenseEntity GetLicenseEntity();
    static bool          IsActivated();

    static bool ActivateResult(const std::string& content);

    static std::string GeneratePostRequestContent();
    static std::string SSLServerPostRequest(const std::string& host,
                                            int                port,
                                            const std::string& content,
                                            const std::string& content_type);

    static std::string GetMac();
    static std::string GetIp();
    static std::string GetSnDt();
    static std::string msTimestamp2Str(long long ts);

    static std::string ServerPostRequest(const std::string& host,
                                         int                port,
                                         const std::string& path,
                                         const std::string& content,
                                         const std::string& content_type);

    static bool matchMac(const std::string& mac, const std::string& localMac);
};

#endif  // FACELICENSE_LICENSE_H
