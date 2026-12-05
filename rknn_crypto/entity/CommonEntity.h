//
// Created by DELL on 2021/5/14.
//

#ifndef FACELICENSE_COMMONENTITY_H
#define FACELICENSE_COMMONENTITY_H

#include <jni.h>
#include <string>
#include "../utils/json.hpp"

class CommonEntity {
public:
    CommonEntity( const std::string& content ):
        content(content)
    {}
    NLOHMANN_DEFINE_TYPE_INTRUSIVE(CommonEntity, content);

private:
    std::string content;
};


#endif //FACELICENSE_COMMONENTITY_H
