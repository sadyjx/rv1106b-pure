//
// Created by DELL on 2021/5/12.
//

#ifndef FACELICENSE_LICENSEENTITY_H
#define FACELICENSE_LICENSEENTITY_H

#include <string>
#include "../utils/json.hpp"

class LicenseEntity {
public:
    void setTimestamp( long long ts )       { generate_timestamp = ts; }
    void setMac( const std::string& mac )   { this->mac = mac; }
    void setSalt( const std::string& salt ) { this->salt = salt; }

    long long getTimestamp()    { return generate_timestamp; }
    std::string getMac()        { return mac; }
    std::string getSalt()       { return salt; }

    NLOHMANN_DEFINE_TYPE_INTRUSIVE(LicenseEntity, generate_timestamp, mac, salt)

private:
    long long generate_timestamp;
    std::string mac;
    std::string salt;
};
#endif //FACELICENSE_LICENSEENTITY_H
