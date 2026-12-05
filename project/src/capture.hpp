#ifndef CAPTURE_HPP
#define CAPTURE_HPP

#include <cstddef>
#include <cstdint>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <unordered_map>

#include "luckfox_mpi.h"

namespace Rv1106 {

    struct CaptureTask
    {
        uint64_t                                   id;
        std::string                                host;
        std::string                                tag;  // 4G 那一路执行时是 req_id，见 Ac658::PostImageFile
        std::unique_ptr<std::promise<std::string>> promise;
    };

    class CaptureManager
    {
    public:
        static CaptureManager& Instance()
        {
            static CaptureManager instance;
            return instance;
        }

        // 同步截图请求：返回 future，调用方阻塞 fut.get() 等待 HTTP 上传完成获取 url
        // 返回无效 future 表示队列已满
        std::future<std::string> Request(const std::string& host, const std::string& tag = std::string())
        {
            auto t0 = TEST_COMM_GetNowUs();
            std::lock_guard<std::mutex> lock(mtx_);
            auto t1 = TEST_COMM_GetNowUs();
            if (outstanding_ >= kMaxOutstanding) {
                std::cout << "[CaptureMgr::Request] lock " << (t1 - t0) / 1000 << "ms queue_full" << std::endl;
                return {};
            }
            uint64_t id = next_id_++;
            pending_.push(id);
            ++outstanding_;
            auto& slot   = slots_[id];
            slot.host    = host;
            slot.tag     = tag;
            slot.promise = std::make_unique<std::promise<std::string>>();
            std::cout << "[CaptureMgr::Request] lock " << (t1 - t0) / 1000 << "ms id=" << id
                      << " outstanding=" << outstanding_ << std::endl;
            return slot.promise->get_future();
        }

        bool Take(CaptureTask& task)
        {
            auto t0 = TEST_COMM_GetNowUs();
            std::lock_guard<std::mutex> lock(mtx_);
            auto t1 = TEST_COMM_GetNowUs();
            if (pending_.empty()) {
                return false;
            }
            task.id = pending_.front();
            pending_.pop();
            auto it      = slots_.find(task.id);
            task.host    = it->second.host;
            task.tag     = it->second.tag;
            task.promise = std::move(it->second.promise);
            slots_.erase(it);
            std::cout << "[CaptureMgr::Take] lock " << (t1 - t0) / 1000 << "ms id=" << task.id
                      << " pending=" << pending_.size() << " outstanding=" << outstanding_ << std::endl;
            return true;
        }

        void Complete()
        {
            auto t0 = TEST_COMM_GetNowUs();
            std::lock_guard<std::mutex> lock(mtx_);
            auto t1 = TEST_COMM_GetNowUs();
            if (outstanding_ > 0)
                --outstanding_;
            std::cout << "[CaptureMgr::Complete] lock " << (t1 - t0) / 1000
                      << "ms outstanding=" << outstanding_ << std::endl;
        }

    private:
        static constexpr size_t kMaxOutstanding = 4;
        std::mutex              mtx_;
        std::queue<uint64_t>    pending_;
        size_t                  outstanding_ = 0;
        uint64_t                next_id_     = 1;

        struct Slot
        {
            std::string                                host;
            std::string                                tag;
            std::unique_ptr<std::promise<std::string>> promise;
        };
        std::unordered_map<uint64_t, Slot> slots_;
    };

}  // namespace Rv1106

#endif  // CAPTURE_HPP
