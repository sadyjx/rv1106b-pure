#ifndef __MQTT_MSG_HPP__
#define __MQTT_MSG_HPP__

#include <cstdint>
#include <string>

#include "json.hpp"

#include "mqtt.hpp"
#include "msg_errcode.hpp"
#include "utils.hpp"

namespace Rv1106 {
    struct Msg
    {
        using json = nlohmann::json;

        struct Head
        {
            Head() = default;
            Head(uint method, ErrCode code = ErrCode::Success, const std::string& msg = "")
                : method(method)
                , req_id(Utils::UUID())
                , from_topic(Mqtt::SubTopic())
                , ts(std::to_string(Utils::Ts()))
                , sign("-1")
                , project_code(Config::manager.GetProjectCode())
                , code((int)code)
                , msg(msg)
            {
            }
            Head(const Head& other, ErrCode code = ErrCode::Success, const std::string& msg = "")
                : method(other.method)
                , req_id(other.req_id)
                , from_topic(Mqtt::SubTopic())
                , ts(std::to_string(Utils::Ts()))
                , sign(other.sign)
                , project_code(Config::manager.GetProjectCode())
                , code((int)code)
                , msg(msg)
            {
            }
            uint        method;
            std::string req_id;
            std::string from_topic;
            std::string ts;
            std::string sign;
            std::string project_code;
            int         code = 0;
            std::string msg  = "";
            NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(Head,
                                                        method,
                                                        req_id,
                                                        from_topic,
                                                        ts,
                                                        sign,
                                                        project_code,
                                                        code,
                                                        msg);
        };

        static Msg
        Create(uint method, ErrCode code = ErrCode::Success, const std::string& msg = "", json&& body = json::object())
        {
            return Msg{Head(method, code, msg), std::move(body)};
        }
        static Msg Create(const Head&        head,
                          ErrCode            code = ErrCode::Success,
                          const std::string& msg  = "",
                          json&&             body = json::object())
        {
            return Msg{Head(head, code, msg), std::move(body)};
        }
        static Msg Create(const Head& head, json&& body = json::object()) { return Msg{Head(head), std::move(body)}; }
        static Msg Create(uint method, json&& body = json::object()) { return Msg{Head(method), std::move(body)}; }

        Head head;
        json body;
        NLOHMANN_DEFINE_TYPE_INTRUSIVE(Msg, head, body);
    };
}  // namespace Rv1106
#endif