#ifndef __HEXPROTO_BASIC_HPP__
#define __HEXPROTO_BASIC_HPP__

#include <functional>

#include "generator.hpp"
#include "hexproto.h"
#include "on_command.hpp"
#include "on_query.hpp"

namespace Rv1106 {
    namespace HexProto {
        using namespace ::HexProto;

        class HexProtoProcessor : public Processor
        {
        public:
            HexProtoProcessor(Id id, const std::string& title = "")
                : Processor(id,
                            std::bind(&HexProtoProcessor::Sender, this, std::placeholders::_1),
                            std::bind(&HexProtoProcessor::OnQuery, this, std::placeholders::_1),
                            std::bind(&HexProtoProcessor::OnCommand, this, std::placeholders::_1))
                , title_(title)
            {
            }

            void ActivelyReport() { Processor::Report(GenerateReport()); }

        private:
            virtual void Send(const Raw& raw) = 0;

            void Sender(const Raw& raw)
            {
                try {
                    Send(raw);
                    std::cout << "[HexProtoProcessor::" << title_ << "] Sender " << ::HexProto::Dump(raw) << std::endl;
                }
                catch (const std::exception& e) {
                    std::cout << "[HexProtoProcessor::" << title_ << "] Sender exception: " << e.what() << std::endl;
                }
            }
            Raw OnQuery(const Raw& raw)
            {
                std::cout << "[HexProtoProcessor::" << title_ << "] OnQuery " << ::HexProto::Dump(raw) << std::endl;
                if (!raw.empty()) {
                    try {
                        return Rv1106::HexProto::HandleQuery(raw);
                    }
                    catch (...) {
                        // 未匹配到新的 query 类型，回退到默认上报
                    }
                }
                return GenerateReport();
            }
            Raw OnCommand(const Raw& raw)
            {
                std::cout << "[HexProtoProcessor::" << title_ << "] OnCommand " << ::HexProto::Dump(raw) << std::endl;
                try {
                    return Rv1106::HexProto::OnCommand(raw, title_);
                }
                catch (...) {
                    std::cout << "[HexProtoProcessor::" << title_ << "] OnCommand exception, discarded" << std::endl;
                }
                return Raw{};
            }

        private:
            std::string title_;
        };
    }  // namespace HexProto
}  // namespace Rv1106
#endif