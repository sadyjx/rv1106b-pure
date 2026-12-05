#ifndef __XcEntity_H__
#define __XcEntity_H__

#include "json.hpp"
#include <string>

class XcEntity
{
public:
    int getCode() { return code; }
    std::string getMessage() { return message; }
    // std::string getContent() { return content.dump(); }

    NLOHMANN_DEFINE_TYPE_INTRUSIVE(XcEntity, code, message);

private:
    int         code;
    std::string message;
};
#endif