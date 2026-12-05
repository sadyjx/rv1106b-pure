
#include "json.hpp"

#include "image_encoder.hpp"

#include <fcntl.h>
#include <fstream>
#include <opencv2/core/mat.hpp>
#include <opencv2/highgui/highgui.hpp>
#include <opencv2/imgproc.hpp>
#include <string.h>
#include <unistd.h>

#include "ac658_dual.hpp"

// main.cc：WiFi 的云端 MQTT 是否连着。
bool WifiMqttConnected();
#include "luckfox_mpi.h"
#include "utils.hpp"

namespace Rv1106 {

    ImageEncoder& ImageEncoder::Instance()
    {
        static ImageEncoder instance;
        return instance;
    }

    ImageEncoder::ImageEncoder()
        : width_(720)
        , height_(480)
        , format_(ImageFormat::JPEG)
        , jpeg_quality_(70)
        , venc_chn_(-1)
    {
    }

    ImageEncoder::~ImageEncoder() { Stop(); }

    void ImageEncoder::Init(int width, int height, ImageFormat fmt, int jpeg_quality)
    {
        width_        = width;
        height_       = height;
        format_       = fmt;
        jpeg_quality_ = jpeg_quality;

        running_ = true;
        worker_  = std::thread(&ImageEncoder::workerLoop, this);
        printf("[ImageEncoder] Async worker started\n");
    }

    bool ImageEncoder::Push(ImageTask&& task)
    {
        if (!running_)
            return false;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            task_queue_.push(std::move(task));
        }
        cv_.notify_one();
        return true;
    }

    void ImageEncoder::Stop()
    {
        running_ = false;
        cv_.notify_all();
        if (worker_.joinable())
            worker_.join();

        std::queue<ImageTask> cancelled;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            cancelled.swap(task_queue_);
        }
        while (!cancelled.empty()) {
            if (cancelled.front().on_complete)
                cancelled.front().on_complete();
            cancelled.pop();
        }

        printf("[ImageEncoder] Stopped\n");
    }

    void ImageEncoder::workerLoop()
    {
        while (running_) {
            ImageTask task;
            {
                std::unique_lock<std::mutex> lock(mtx_);
                cv_.wait(lock, [this] { return !running_ || !task_queue_.empty(); });
                if (!running_ && task_queue_.empty())
                    break;
                task = std::move(task_queue_.front());
                task_queue_.pop();
            }

            if (!task.enable_img) {
                uploadImage(task.url, task.reportMsg, "", false, std::move(task.on_complete));
                continue;
            }

            // std::string ext  = (format_ == ImageFormat::JPEG) ? ".jpg" : ".png";
            std::string ext  = ".jpg";
            auto        stem = task.file_stem.empty() ? task.reportMsg.count_time : task.file_stem;
            std::string path = "/tmp/" + stem + ext;
            bool encoded = false;
            try {
                cv::Mat img(task.height, task.width, CV_8UC3, task.img_data.data());
                cv::cvtColor(img, img, cv::COLOR_BGR2RGB);
                encoded = cv::imwrite(path, img, {CV_IMWRITE_JPEG_QUALITY, jpeg_quality_});
            }
            catch (const cv::Exception&) {
                encoded = false;
            }
            if (!encoded) {
                if (task.on_complete)
                    task.on_complete();
                continue;
            }

            uploadImage(task.url, task.reportMsg, path, true, std::move(task.on_complete));
        }
    }

    std::string InOutBoxesQuery(const std::vector<Proto::InOutBox>& boxes)
    {
        nlohmann::ordered_json arr = nlohmann::ordered_json::array();
        for (const auto& b : boxes) {
            nlohmann::ordered_json o = nlohmann::ordered_json::object();
            o["x"]                   = b.x;
            o["y"]                   = b.y;
            o["w"]                   = b.w;
            o["h"]                   = b.h;
            o["score"]               = b.score;
            o["id"]                  = b.id;
            o["type"]                = b.type;
            arr.push_back(std::move(o));
        }
        return arr.dump();
    }

    void ImageEncoder::uploadImage(const std::string&                 url,
                                   const Proto::_0101_ReportOnChange& reportMsg,
                                   std::string                        imgPath,
                                   bool                               enable_img,
                                   std::function<void()>              on_complete)
    {
        using json = nlohmann::json;
        std::string full_url(url);
        full_url += "?in_count=" + std::to_string(reportMsg.in_count);
        full_url += "&out_count=" + std::to_string(reportMsg.out_count);
        full_url += "&count_time=" + reportMsg.count_time;
        full_url += "&boxes=" + InOutBoxesQuery(reportMsg.http_boxes);
        full_url += "&rect=" + json(Rv1106::Config::manager.GetRect()).dump();
        full_url += "&mac=" + Rv1106::Utils::MacAddr();
        full_url += "&width=" + std::to_string(width_);
        full_url += "&height=" + std::to_string(height_);
        full_url += "&enable_img=" + std::to_string(enable_img ? 1 : 2);
        full_url += "&count_change=" + std::to_string(reportMsg.count_change);

        if (!enable_img || imgPath.empty()) {
            std::string empty_path = "/tmp/" + reportMsg.count_time + "_empty.txt";
            {
                std::ofstream ofs(empty_path);
                ofs << " ";
            }
            imgPath = empty_path;
        }

        auto req          = std::make_shared<HttpRequest>();
        req->method       = HTTP_POST;
        req->url          = full_url;
        req->timeout      = 60;
        req->content_type = MULTIPART_FORM_DATA;
        req->SetFormFile("count_img", imgPath.c_str());

        // 只在 WiFi 断开时走 4G；WiFi 正常时只走 WiFi，传失败也不转 4G（4G 只做 WiFi 断开时的备用通道）。
        if (!WifiMqttConnected() && Ac658::Online()) {
            (void)Ac658::PostImageFile(full_url, imgPath);  // 4G 图队列满了就丢这张，不再去试 WiFi
            ::remove(imgPath.c_str());
            if (on_complete)
                on_complete();
            return;
        }
        auto path_copy = imgPath;
        client_.sendAsync(req, [full_url, path_copy, on_complete = std::move(on_complete)](const HttpResponsePtr& resp) {
            // 传失败先留 2 min，随后判出 WiFi 断开时经 4G 补传。
            if (!resp || resp->status_code != 200)
                Ac658::HoldFailedImage(full_url, path_copy);
            ::remove(path_copy.c_str());
            if (on_complete)
                on_complete();
        });
    }
}  // namespace Rv1106
