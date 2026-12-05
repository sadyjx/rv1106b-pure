//
// Created by ThinkPad on 2021-04-20.
//
#include "../utils/json.hpp"
#include "../utils/log.h"
#include <ctime>
#include <jni.h>
#include <string>

#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "../utils/AESUtils.h"
#include "../utils/RSAUtils.h"
#include "../utils/deviceUtils.h"
#include "../utils/httplib.h"
#include "Base64.h"

//#include "wrapper/CountDownLatch.h"

#include "../entity/ActivateContent.h"
#include "../entity/CommonEntity.h"
#include "../entity/LicenseEntity.h"
#include "../entity/XcEntity.h"
#include "LicenseFile.h"
#include "LicenseToken.h"
#include "license.h"

using namespace std;
using json = nlohmann::json;

/**
 * @brief   Clear license
 * @return  Return @com_dalitek_face_license_entity_XcEntity java class
 * */
void License::ClearLicense() { LicenseFile::clear(); }

/**
 * @brief   Verify license
 * @return  Return @com_dalitek_face_license_entity_XcEntity java class
 * */
bool License::Verify()
{
    try {
        if (!LicenseFile::exist()) {
            return false;
        }
        LicenseEntity licenseEntity = GetLicenseEntity();
        if (!matchMac(GetMac(), licenseEntity.getMac())) {
            LOGI("mac 比对未通过");
            return false;
        }
    }
    catch (std::exception& ex) {
        return false;
    }
    return true;
}

/**
 * @brief   Verify license
 * @return  Return @com_dalitek_face_license_entity_XcEntity java class
 * */
int License::VerifyLocal()
{
    try {
        if (!LicenseFile::exist()) {
            LOGE("设备未激活!");
            return -40001;
        }
        LicenseEntity licenseEntity = GetLicenseEntity();
        //        if ( licenseEntity.getMac() != GetMac(env) ) {
        if (!matchMac(GetMac(), licenseEntity.getMac())) {
            LOGE("error mac! License无效，请先清除License，重新激活!");
            return -40000;
        }
    }
    catch (std::exception& ex) {
        LOGE("License无效，请先清除License，重新激活! %s", ex.what());
        return -40002;
    }
    return 0;
}

/**
 * @brief   Activate
 * @param   serverIp:   The license server
 * @param   code:       The license code
 * @return  Return @com_dalitek_face_license_entity_XcEntity java class
 * */
bool License::Activate(const std::string& url)
{
    if (IsActivated())
        return true;
    const string content = GeneratePostRequestContent();
    if (content.empty())
        return false;
    const string response = PostHttp(url, content);
    if (response.empty()) {
        LOGI("服务器请求失败");
        return false;
    }
    return ConsumeResponse(response);
}

std::string License::BuildActivateBody() { return GeneratePostRequestContent(); }

std::string License::PostHttp(const std::string& url, const std::string& content)
{
    if (content.empty())
        return "";
    try {
        const string hostSchema = url.substr(0, url.find_first_of("://"));
        const string host       = url.substr(url.find_first_of("://") + 3);
        int          hostPort   = 443;
        if (hostSchema == "http") {
            int         lastIndex = url.rfind(":");
            std::string hostStr   = "";
            if (lastIndex > 4) {  //有port
                const string hostPortStr_tmp = url.substr(url.rfind(":") + 1);
                const string hostPortStr
                    = hostPortStr_tmp.substr(0, hostPortStr_tmp.find_first_of("/"));
                hostPort = atoi(hostPortStr.c_str());
                hostStr  = host.substr(0, host.find_first_of(":"));
            }
            else {
                hostPort = 80;
                hostStr  = host.substr(0, host.find_first_of("/"));
            }
            return ServerPostRequest(hostStr, hostPort, host.substr(host.find_first_of("/")), content,
                                     "application/json;charset=UTF-8");
        }
        return SSLServerPostRequest(host, hostPort, content, "application/json;charset=UTF-8");
    }
    catch (std::exception& ex) {
        LOGI("地址解析/请求失败 %s", ex.what());
        return "";
    }
}

bool License::ConsumeResponse(const std::string& response)
{
    if (response.empty()) {
        LOGI("服务器请求失败");
        return false;
    }
    XcEntity xcEntity;
    try {
        auto js = json::parse(response);
        js.get_to<XcEntity>(xcEntity);
        if (xcEntity.getCode() == 0) {
            json cont = js.at("content");
            if (ActivateResult(cont.dump())) {
                LOGI("激活成功");
                return true;
            }
            LOGI("激活文件解析失败!");
            return false;
        }
        LOGI("服务器错误码 %d %s", xcEntity.getCode(), xcEntity.getMessage().c_str());
    }
    catch (...) {
        LOGI("服务器响应解析失败! %s", response.c_str());
    }
    return false;
}

/**
 * @brief   Return true if is activated
 * */
bool License::IsActivated()
{
    try {
        if (!LicenseFile::exist()) {
            return false;
        }
        LicenseEntity licenseEntity = GetLicenseEntity();
        if (!matchMac(GetMac(), licenseEntity.getMac())) {
            return false;
        }
    }
    catch (std::exception& ex) {
        LOGD("License无效，请先清除License，重新激活! %s", ex.what());
        return false;
    }
    return true;
}

/**
 * @brief   Get license entity from local license file
 * */
LicenseEntity License::GetLicenseEntity()
{
    string license = Base64::decode(LicenseFile::toStr());

    LicenseToken licenseToken = json::parse(license).get<LicenseToken>();
    string       aesKey       = RSAUtils::decrypt(licenseToken.getToken());
    string       payload      = AESUtils::decrypt(licenseToken.getPayload(), aesKey);

    return json::parse(payload).get<LicenseEntity>();
}

/**
 * @brief   Check the activate response from https server
 * @param   content:    The https server response content
 * @return  Return true on valid activate result
 * */
bool License::ActivateResult(const std::string& content)
{
    LicenseToken licenseToken;
    try {
        json::parse(content).get_to(licenseToken);

        string AES_KEY = RSAUtils::decrypt(licenseToken.getToken());
        string payload = AESUtils::decrypt(licenseToken.getPayload(), AES_KEY);

        LicenseEntity licenseEntity = json::parse(payload).get<LicenseEntity>();
        licenseToken.setPayload(AESUtils::encrypt(json(licenseEntity).dump(), AES_KEY));
        string d_1 = Base64::encode(json(licenseToken).dump());

        try {
            LicenseFile::cover(d_1);
        }
        catch (...) {
            LOGW("license 文件写入失败");
            return false;
        }
        return true;
    }
    catch (std::exception& e) {
        LOGW("%s", e.what());
        return false;
    }
}

bool License::ActivateText(const std::string& text)
{
    try {
        try {
            LicenseFile::cover(text);
        }
        catch (...) {
            return false;
        }
        return true;
    }
    catch (std::exception& e) {
        LOGW("%s", e.what());
        return false;
    }
}

/**
 * @brief   Generate https post request content
 * @param   code:   License code
 * @return  Return the license content on success, or "" on failure
 * */
std::string License::GeneratePostRequestContent()
{
    try {
        std::string ip;
        try {
            ip = GetIp();
        }
        catch (...) {
            ip.clear();
        }
        if (ip.empty())
            ip = "0.0.0.0";
        return json(ActivateContent(GetMac(), ip, GetSnDt())).dump();
        // string content = json(ActivateContent(GetIp(), GetMac())).dump();
        // return json(CommonEntity(RSAUtils::encrypt(content))).dump();
    }
    catch (...) {
        return "";
    }
}

/**
 * @brief   Https server post request
 * @param   host:           Https server
 * @param   port:           Https server port
 * @param   path:           Post request path
 * @param   content:        The post request content
 * @param   content_type:   The post request content type
 * @return  Return the response body on success or "" on failure
 * */
std::string License::SSLServerPostRequest(const std::string& host,
                                          int                port,
                                          const std::string& content,
                                          const std::string& content_type)
{
    size_t             pos = host.find('/');
    httplib::SSLClient client(host.substr(0, pos), port);
    client.enable_server_certificate_verification(false);
    client.set_connection_timeout(6);
    client.set_read_timeout(15);
    client.set_write_timeout(15);
    auto res = client.Post(pos == string::npos ? "/" : host.substr(pos).c_str(), content,
                           content_type.c_str());
    return res && res->status == 200 ? res->body : "";
}
/**
 * @brief   Https server post request
 * @param   host:           Https server
 * @param   port:           Https server port
 * @param   path:           Post request path
 * @param   content:        The post request content
 * @param   content_type:   The post request content type
 * @return  Return the response body on success or "" on failure
 * */
std::string License::ServerPostRequest(const std::string& host,
                                       int                port,
                                       const std::string& path,
                                       const std::string& content,
                                       const std::string& content_type)
{
    httplib::Client client(host, port);
    client.set_connection_timeout(6);
    client.set_read_timeout(15);
    client.set_write_timeout(15);
    auto res = client.Post(path.c_str(), content, content_type.c_str());
    return res && res->status == 200 ? res->body : "";
}

/**
 * @brief  获取设备ID
 * */
std::string License::GetMac() { return deviceUtils::getId(); }

std::string License::GetIp() { return deviceUtils::getIp(); }

std::string License::GetSnDt() { return "GDT" + deviceUtils::getMac().substr(6, 6); }

/**
 * @brief   Convert milliseconds time stamp to format string
 * @param[in] ts:   milliseconds time stamp
 * */
std::string License::msTimestamp2Str(long long ts)
{
    char   now[64];
    time_t tt = ts / 1000;
    strftime(now, 64, "%Y-%m-%d %H:%M:%S", localtime(&tt));
    return string(now) + "." + to_string(ts % 1000);
}

vector<string> split(const string& str, const string& delim)
{
    vector<string> res;
    if ("" == str)
        return res;
    //先将要切割的字符串从string类型转换为char*类型
    char* strs = new char[str.length() + 1];  //不要忘了
    strcpy(strs, str.c_str());

    char* d = new char[delim.length() + 1];
    strcpy(d, delim.c_str());

    char* p = strtok(strs, d);
    while (p) {
        string s = p;      //分割得到的字符串转换为string类型
        res.push_back(s);  //存入结果数组
        p = strtok(NULL, d);
    }
    return res;
}
bool License::matchMac(const string& localMac, const string& mac)
{
    vector<string> AllStr = split(mac, "|_|");
    for (int i = 0; i < AllStr.size(); i++) {
        if (AllStr[i].c_str() == localMac) {
            return true;
        }
    }
    return false;
}
