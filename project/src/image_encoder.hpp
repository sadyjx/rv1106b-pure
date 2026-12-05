#ifndef IMAGE_ENCODER_HPP
#define IMAGE_ENCODER_HPP

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#include "hv/HttpClient.h"
#include "msg_proto.hpp"
#include <opencv2/opencv.hpp>

namespace Rv1106 {

    enum class ImageFormat
    {
        JPEG,
        PNG
    };

    struct ImageTask
    {
        std::string                 url;
        Proto::_0101_ReportOnChange reportMsg = Proto::_0101_ReportOnChange(0, 0, 0, {}, "");
        std::vector<uint8_t>        img_data;
        int                         width      = 720;
        int                         height     = 480;
        bool                        enable_img = false;
        std::string                 file_stem;
        std::function<void()>       on_complete;
    };

    class ImageEncoder
    {
    public:
        static ImageEncoder& Instance();

        void Init(int width = 720, int height = 480, ImageFormat fmt = ImageFormat::JPEG, int jpeg_quality = 70);
        bool Push(ImageTask&& task);
        void Stop();

    private:
        ImageEncoder();
        ~ImageEncoder();

        void workerLoop();

        bool encodeJpeg(const std::vector<uint8_t>& bgr_data, int width, int height, std::vector<uint8_t>& out);
        bool encodePng(const std::vector<uint8_t>& bgr_data, int width, int height, std::vector<uint8_t>& out);
        void uploadImage(const std::string&                 url,
                         const Proto::_0101_ReportOnChange& reportMsg,
                         std::string                        imgPath,
                         bool                               enable_img,
                         std::function<void()>              on_complete);

        std::queue<ImageTask>   task_queue_;
        std::mutex              mtx_;
        std::condition_variable cv_;
        std::thread             worker_;
        std::atomic<bool>       running_{false};

        int         width_;
        int         height_;
        ImageFormat format_;
        int         jpeg_quality_;
        int         venc_chn_;

        hv::HttpClient client_;
    };

}  // namespace Rv1106

#endif  // IMAGE_ENCODER_HPP
