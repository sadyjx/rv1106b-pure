#ifndef MSG_ERCODE_HPP
#define MSG_ERCODE_HPP

#include <stdexcept>
#include <string>

namespace Rv1106 {

    enum class ErrCode
    {
        Success       = 0,
        SignError     = 10001,
        MD5Error      = 10002,
        InvalidParam  = 10003,
        ConfigFileErr = 10004,
        Unknown       = 10005,
        Busy          = 10006,
        AuthFailed    = 30001,
    };

    // 业务拒绝。入站分发据此回 head.code / head.msg，body 为空。
    struct MethodFail : std::runtime_error
    {
        ErrCode code;
        MethodFail(ErrCode code, const std::string& msg)
            : std::runtime_error(msg)
            , code(code)
        {
        }
    };
}

#endif
