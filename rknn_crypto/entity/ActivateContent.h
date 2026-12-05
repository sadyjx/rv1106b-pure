//
// Created by DELL on 2021/5/14.
//

#ifndef FACELICENSE_ACTIVATECONTENT_H
#define FACELICENSE_ACTIVATECONTENT_H

#include "../utils/json.hpp"
#include <jni.h>
#include <string>


class ActivateContent
{
public:
    ActivateContent(const std::string& device_key, const std::string& ip, const std::string& sn_dt)
        : device_key(device_key)
        , ip(ip)
        , sn_dt(sn_dt)
    {
    }
    NLOHMANN_DEFINE_TYPE_INTRUSIVE(ActivateContent, device_key, ip, sn_dt);

private:
    std::string device_key;
    std::string ip;
    std::string sn_dt;
};

#endif  // FACELICENSE_ACTIVATECONTENT_H
