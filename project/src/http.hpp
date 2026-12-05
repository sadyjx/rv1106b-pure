#ifndef HTTP_HPP
#define HTTP_HPP

#include <functional>
#include <string>

#include "config.hpp"
#include "hv/HttpClient.h"
#include <opencv2/opencv.hpp>

#include "ac658_dual.hpp"
#include "image_encoder.hpp"
#include "msg_proto.hpp"
#include "utils.hpp"

// main.cc：WiFi 的 MQTT 是否连着。
bool WifiMqttConnected();

namespace Rv1106 {
    class Http
    {
    public:
        void UploadChange(const std::string& _url, const Proto::_0101_ReportOnChange& reportMsg, cv::Mat& original)
        {
            bool enable_img = Rv1106::Config::manager.GetEnableImg();

            ImageTask task;
            task.url        = _url;
            task.reportMsg  = reportMsg;
            task.enable_img = enable_img;
            task.width      = original.cols;
            task.height     = original.rows;

            if (enable_img) {
                int size = original.cols * original.rows * 3;
                task.img_data.resize(size);
                memcpy(task.img_data.data(), original.data, size);
            }

            ImageEncoder::Instance().Push(std::move(task));
        }

        // 同步截图上传：与 ImageEncoder::uploadImage 参数对齐
        std::string UploadCapture(const std::string& url, cv::Mat& original, const std::string& file_stem,
                                  const std::string& tag = std::string())
        {
            cv::Mat rgb;
            cv::cvtColor(original, rgb, cv::COLOR_BGR2RGB);
            std::string path = file_stem + ".jpg";
            if (!cv::imwrite(path, rgb, {cv::IMWRITE_JPEG_QUALITY, 70}))
                return {};

            auto enter_count  = Rv1106::Config::manager.GetInCount();
            auto exit_count   = Rv1106::Config::manager.GetOutCount();
            int  count_change = (enter_count - exit_count) - Rv1106::Config::manager.GetLastInRoom();
            auto reportMsg    = Rv1106::Proto::_0101_ReportOnChange(enter_count, exit_count, count_change, {});
            auto report =
                Proto::_0101_ReportOnChange(Config::manager.GetInCount(), Config::manager.GetOutCount(), 0, {});

            std::string full_url(url);
            full_url += "?in_count=" + std::to_string(reportMsg.in_count);
            full_url += "&out_count=" + std::to_string(reportMsg.out_count);
            full_url += "&count_time=" + reportMsg.count_time;
            full_url += "&boxes=" + nlohmann::json(reportMsg.rects).dump();
            full_url += "&rect=" + nlohmann::json(Rv1106::Config::manager.GetRect()).dump();
            full_url += "&mac=" + Rv1106::Utils::MacAddr();
            full_url += "&width=" + std::to_string(original.cols);
            full_url += "&height=" + std::to_string(original.rows);
            full_url += "&enable_img=" + std::to_string(Config::manager.GetEnableImg() ? 1 : 2);
            full_url += "&count_change=" + std::to_string(reportMsg.count_change);

            hv::HttpClient client;
            auto           req = std::make_shared<HttpRequest>();
            req->method        = HTTP_POST;
            req->url           = full_url;
            req->timeout       = 60;
            req->content_type  = MULTIPART_FORM_DATA;
            req->SetFormFile("count_img", path.c_str());
            // 只在 WiFi 断开时走 4G：WiFi 的 MQTT 断着，或这条抓拍是 4G 执行的（tag 非空，说明 WiFi 5 s 内没把指令送到）。
            // 这时不再同步试 WiFi（到不了服务器要等 10 s 连接超时，期间抓拍占着指令锁），抓拍应答的地址由 4G 传完后补上。
            // 4G 图队列满了就丢这张。
            if ((!WifiMqttConnected() || !tag.empty()) && Ac658::Online()) {
                const bool queued = Ac658::PostImageFile(full_url, path, tag);
                ::remove(path.c_str());
                std::cout << "UploadCapture via 4G: wifi mqtt offline" << (queued ? "" : ", dropped (queue full)")
                          << std::endl;
                return {};
            }

            // WiFi 正常时只走 WiFi。传失败不马上转 4G，先留 2 min：随后判出 WiFi 断开（失败多半就是因为断了）再经 4G 补传。
            HttpResponse resp;
            int          ret = client.send(req.get(), &resp);
            if (ret != 0 || resp.status_code != 200) {
                Ac658::HoldFailedImage(full_url, path, tag);
                ::remove(path.c_str());
                std::cout << "UploadCapture ret=" << ret << " status=" << resp.status_code << std::endl;
                return {};
            }
            ::remove(path.c_str());

            // std::cout << "UploadCapture resp.body: " << resp.body << std::endl;
            try {
                auto j = nlohmann::json::parse(resp.body);
                if (j.contains("content") && j["content"].contains("url"))
                    return j["content"]["url"].get<std::string>();
            }
            catch (...) {
            }
            return {};
        }

        // 遮挡触发时主动推当前帧，参数与 UploadCapture 对齐
        void UploadOcclusion(cv::Mat& original)
        {
            std::string host = Config::manager.GetClIp();
            if (host.empty() || original.empty())
                return;
            std::string stem = "/tmp/occlusion_" + std::to_string(Utils::Ts());
            UploadCapture("http://" + host + "/hc/file/hc/upload/occluded", original, stem);
        }

    private:
        hv::HttpClient _client;
    };
}  // namespace Rv1106

#endif
