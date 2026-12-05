#ifndef __M_RTMP_H__
#define __M_RTMP_H__

#ifndef RV1106_ENABLE_RTMP
#define RV1106_ENABLE_RTMP 1
#endif

#if !RV1106_ENABLE_RTMP

#include <cstddef>
#include <cstdint>
#include <string>

// 0x0208 仍会调用 Start/Stop。推流实现没编进来。
class Rtmp
{
public:
    static Rtmp& Instance()
    {
        static Rtmp instance;
        return instance;
    }
    void SetUrl(const std::string&) {}
    void H264Push(uint8_t*, size_t, uint32_t) {}
    void Start() {}
    void Stop() {}

private:
    Rtmp() = default;
};

#else

#include <atomic>
#include <future>
#include <iostream>
#include <mutex>
#include <stdio.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>

#include <librtmp/log.h>
#include <librtmp/rtmp.h>

// H264 NALU类型定义
#define NALU_TYPE_SPS 0x07
#define NALU_TYPE_PPS 0x08
#define NALU_TYPE_IDR 0x05
#define NALU_TYPE_NON_IDR 0x01

// FLV Tag类型
#define FLV_TAG_TYPE_AUDIO 0x08
#define FLV_TAG_TYPE_VIDEO 0x09
#define FLV_TAG_TYPE_SCRIPT 0x12

// 帧类型
#define FRAME_TYPE_KEY 0x01    // 关键帧
#define FRAME_TYPE_INTER 0x02  // 非关键帧

// AVC Packet类型
#define AVC_PACKET_SEQUENCE_HEADER 0x00
#define AVC_PACKET_NALU 0x01

extern int g_sps_pps_sent;
int        h264_to_rtmp_push(RTMP* rtmp, unsigned char* data, size_t size, int64_t timestamp);

class Rtmp
{
public:
    static Rtmp& Instance()
    {
        static Rtmp instance;
        return instance;
    }

    void SetUrl(const std::string& url) { this->url = url; }

    void H264Push(uint8_t* data, size_t size, uint32_t timestamp)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (rtmp) {
            if (!RTMP_IsConnected(rtmp) || RTMP_IsTimedout(rtmp)) {
                std::cerr << "RTMP connection lost" << std::endl;
                RTMP_Close(rtmp);
                RTMP_Free(rtmp);
                rtmp = NULL;
                g_sps_pps_sent = false;
            }
            if (h264_to_rtmp_push(rtmp, data, size, timestamp) < 0) {
                std::cerr << "H264 push failed" << std::endl;
                RTMP_Close(rtmp);
                RTMP_Free(rtmp);
                rtmp           = NULL;
                g_sps_pps_sent = false;
            }
        }
        else {
            // std::cerr << "RTMP not connected" << std::endl;
        }
    }

    void Start()
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (auto_connect)
            return;

        auto_connect   = true;
        connect_future = std::async(std::launch::async, [this]() {
            while (auto_connect) {
                {
                    bool valid = false;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        valid = (rtmp != NULL);
                    }
                    if (!valid)
                        try {
                            std::cout << "RTMP not connected, try to connect" << std::endl;
                            DoConnect();
                        }
                        catch (const std::exception& e) {
                            std::cerr << "RTMP connection failed: " << e.what() << std::endl;
                        }
                }
                std::this_thread::sleep_for(std::chrono::seconds(5));
            }
        });
    }

    void Stop()
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!auto_connect)
            return;
        auto_connect = false;
        if (connect_future.valid())
            connect_future.wait();
    }

private:
    Rtmp() = default;
    ~Rtmp()
    {
        if (rtmp) {
            if (RTMP_IsConnected(rtmp)) {
                RTMP_Close(rtmp);
            }
            RTMP_Free(rtmp);
            rtmp = NULL;
        }
    }

    void DoConnect()
    {
        RTMP* rtmp_tmp = RTMP_Alloc();
        if (!rtmp_tmp)
            throw std::runtime_error("RTMP_Alloc failed");
        RTMP_Init(rtmp_tmp);
        rtmp_tmp->Link.timeout = 3;
        std::cout << "rtmp_tmp connect url: " << url << std::endl;
        if (!RTMP_SetupURL(rtmp_tmp, (char*)url.c_str())) {
            RTMP_Free(rtmp_tmp);
            rtmp_tmp = NULL;
            throw std::runtime_error("RTMP_SetupURL failed");
        }

        RTMP_EnableWrite(rtmp_tmp);
        if (!RTMP_Connect(rtmp_tmp, NULL)) {
            RTMP_Free(rtmp_tmp);
            rtmp_tmp = NULL;
            throw std::runtime_error("RTMP_Connect failed");
        }
        if (!RTMP_ConnectStream(rtmp_tmp, 0)) {
            RTMP_Close(rtmp_tmp);
            RTMP_Free(rtmp_tmp);
            rtmp_tmp = NULL;
            throw std::runtime_error("RTMP_ConnectStream failed");
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            rtmp = rtmp_tmp;
        }
        std::cout << "rtmp connect stream success!" << std::endl;
    }

private:
    std::mutex mtx_;

    RTMP* rtmp;

    std::string url;
    std::mutex  mutex;

    std::atomic<bool> auto_connect{false};
    std::future<void> connect_future;
};

#endif  // RV1106_ENABLE_RTMP

#endif
