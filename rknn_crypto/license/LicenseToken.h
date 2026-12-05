//
// Created by DELL on 2021/5/7.
//

#ifndef FACELICENSE_LICENSETOKEN_H
#define FACELICENSE_LICENSETOKEN_H

#include <string>
#include "../utils/json.hpp"

class LicenseToken{
public:
    void setToken( const std::string& newToken )        { token = newToken; }
    void setPayload( const std::string& newPayload )    { payload = newPayload; }

    std::string getToken() const    { return token; }
    std::string getPayload() const  { return payload; }

    NLOHMANN_DEFINE_TYPE_INTRUSIVE(LicenseToken, token, payload);
private:
    std::string token;
    std::string payload;
};

#endif //FACELICENSE_LICENSETOKEN_H
