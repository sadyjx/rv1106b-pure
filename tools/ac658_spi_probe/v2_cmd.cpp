#include "ac658_v2_link.hpp"
#include "probe_shared.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

void PrintMqttUsage();
struct MqttRunConfig {
    bool pub_blk        = false;
    bool pub_inline     = false;
    bool blk_timing     = false;
    bool down_blk       = false;
    int  pub_piece_ms   = 300;
    int  bench_up_size  = 0;
    int  bench_up_count = 30;
};
int  RunMqttMode(Rv1106::Ac658::V2::Driver& link, const std::string& mode, const std::string& env_path,
                 const std::string& payload, bool fresh, const std::string& pub_file, int pub_interval_ms,
                 int pub_count, int run_for_sec, const MqttRunConfig& mcfg, std::string* err);
bool HexPayload(const std::string& hex, std::string* out, std::string* err);

int RunV2(int argc, char** argv)
{
    const char* dev     = "/dev/spidev0.0";
    uint32_t    ctrl    = 100000;
    uint32_t    dma     = 1000000;
    int         gap     = 50;
    int         idle    = 15;
    int         rounds  = 3;
    int         len     = 256;
    int         timeout  = 2000;
    int         ready_ms = 10000;
    uint32_t    uart_baud = 0;
    int         empty_wait_ms = 0;
    int         retries = Rv1106::Ac658::V2::kDefaultRetries;
    bool        dn_pad   = false;
    bool        wait_int = false;
    bool        wait_int_edge = false;
    int         settle_us = 0;
    bool        blk_armgo = true;
    bool        blk_timing = false;
    bool        blk_timeline = false;
    bool        blk_pipe     = false;
    bool        http_blk   = false;
    std::string http_img_file;
    std::string tcp_http_img_file;
    std::string tcp_http_latency_variant;
    int         mqtt_down_bench_sec = 0;
    int         mqtt_down_payload   = 64;
    int         mqtt_cached_mode    = 0;
    int         mqtt_down_disc_seg  = 30;
    int         mqtt_up_bench_sec   = 0;
    int         mqtt_up_payload     = 512;
    int         spi_pump_bench_sec  = 0;
    MqttDownBenchOpts down_bench_opts;
    std::string mqtt_tcp_mix_img;
    int         mqtt_tcp_stress_sec = 0;
    int         mqtt_tcp_stress_pre = 12;
    int         mqtt_updown_sec = 0;
    int         mqtt_updown_combo_sec = 0;
    int         mqtt_http_mix_sec     = 0;
    int         mqtt_http_mix_interval = 0;
    int         xfer_delay_ms = -1;
    bool        fresh    = false;
    std::string pub_file;
    int         pub_interval_ms = 2000;
    int         pub_count       = 0;
    int         run_for_sec     = 0;
    MqttRunConfig mcfg;
    std::string mode;
    std::string at;
    std::string env_path;
    std::string payload;
    std::string http_method;
    std::string http_url;
    std::string http_body;
    unsigned    ctrl_sub = 0;
    std::string ctrl_extra;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto        need = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", name);
                return nullptr;
            }
            return argv[++i];
        };
        if (a == "--at") {
            mode          = "at";
            const char* v = need("--at");
            if (!v)
                return 1;
            at = v;
        } else if (a == "--v2-status")
            mode = "status";
        else if (a == "--v2-info")
            mode = "info";
        else if (a == "--at-cpin")
            mode = "cpin";
        else if (a == "--at-cereg")
            mode = "cereg";
        else if (a == "--at-mipcall")
            mode = "mipcall";
        else if (a == "--at-mqttstate")
            mode = "mqttstate";
        else if (a == "--boot-mqtt")
            mode = "boot";
        else if (a == "--mqtt-fresh")
            fresh = true;
        else if (a == "--mqtt-run")
            mode = "run";
        else if (a == "--pub-file") {
            const char* v = need("--pub-file");
            if (!v)
                return 1;
            pub_file = v;
        } else if (a == "--pub-interval-ms") {
            const char* v = need("--pub-interval-ms");
            if (!v)
                return 1;
            pub_interval_ms = std::atoi(v);
            if (pub_interval_ms < 2000) {
                std::fprintf(stderr, "--pub-interval-ms must be >= 2000\n");
                return 1;
            }
        } else if (a == "--pub-count") {
            const char* v = need("--pub-count");
            if (!v)
                return 1;
            pub_count = std::atoi(v);
            if (pub_count < 0) {
                std::fprintf(stderr, "--pub-count must be >= 0\n");
                return 1;
            }
        } else if (a == "--run-for-sec") {
            const char* v = need("--run-for-sec");
            if (!v)
                return 1;
            run_for_sec = std::atoi(v);
            if (run_for_sec < 0) {
                std::fprintf(stderr, "--run-for-sec must be >= 0\n");
                return 1;
            }
        } else if (a == "--pub-blk")
            mcfg.pub_blk = true;
        else if (a == "--http-blk")
            http_blk = true;
        else if (a == "--http-upload-img") {
            const char* v = need("--http-upload-img");
            if (!v)
                return 1;
            http_img_file = v;
            mode          = "http";
            http_method   = "post";
        } else if (a == "--mqtt-tcp-coexist") {
            mode = "mqtt_tcp_coexist";
        } else if (a == "--tcp-http-upload-img") {
            const char* v = need("--tcp-http-upload-img");
            if (!v)
                return 1;
            tcp_http_img_file = v;
            mode              = "tcp_http";
        } else if (a == "--tcp-http-latency") {
            const char* v = need("--tcp-http-latency");
            if (!v)
                return 1;
            tcp_http_latency_variant = v;
            mode                     = "tcp_http_latency";
        } else if (a == "--tcp-http-get") {
            mode = "tcp_http_get";
        } else if (a == "--mqtt-down-bench") {
            const char* v = need("--mqtt-down-bench");
            if (!v)
                return 1;
            mqtt_down_bench_sec = std::atoi(v);
            mode                = "mqtt_down_bench";
        } else if (a == "--mqtt-down-disc-cycle") {
            const char* v = need("--mqtt-down-disc-cycle");
            if (!v)
                return 1;
            mqtt_down_bench_sec = std::atoi(v);
            mode                = "mqtt_down_disc_cycle";
        } else if (a == "--mqtt-down-disc-segment") {
            const char* v = need("--mqtt-down-disc-segment");
            if (!v)
                return 1;
            mqtt_down_disc_seg = std::atoi(v);
            if (mqtt_down_disc_seg < 5)
                mqtt_down_disc_seg = 5;
        } else if (a == "--mqtt-down-dn-thr") {
            const char* v = need("--mqtt-down-dn-thr");
            if (!v)
                return 1;
            down_bench_opts.dn_thr_override = static_cast<uint16_t>(std::atoi(v));
        } else if (a == "--mqtt-down-xfer-only")
            down_bench_opts.xfer_only = true;
        else if (a == "--mqtt-down-force-blk")
            down_bench_opts.force_blk_down = true;
        else if (a == "--mqtt-up-bench") {
            const char* v = need("--mqtt-up-bench");
            if (!v)
                return 1;
            mqtt_up_bench_sec = std::atoi(v);
            mode              = "mqtt_up_bench";
        } else if (a == "--mqtt-up-payload") {
            const char* v = need("--mqtt-up-payload");
            if (!v)
                return 1;
            mqtt_up_payload = std::atoi(v);
        } else if (a == "--spi-pump-bench") {
            const char* v = need("--spi-pump-bench");
            if (!v)
                return 1;
            spi_pump_bench_sec = std::atoi(v);
            mode               = "spi_pump_bench";
        } else if (a == "--mqtt-down-payload") {
            const char* v = need("--mqtt-down-payload");
            if (!v)
                return 1;
            mqtt_down_payload = std::atoi(v);
        } else if (a == "--mqtt-cached-mode") {
            const char* v = need("--mqtt-cached-mode");
            if (!v)
                return 1;
            mqtt_cached_mode = std::atoi(v);
        } else if (a == "--mqtt-tcp-mix-img") {
            const char* v = need("--mqtt-tcp-mix-img");
            if (!v)
                return 1;
            mqtt_tcp_mix_img = v;
            mode             = "mqtt_tcp_mix";
        } else if (a == "--mqtt-tcp-stress") {
            const char* v = need("--mqtt-tcp-stress");
            if (!v)
                return 1;
            mqtt_tcp_stress_sec = std::atoi(v);
            mode                = "mqtt_tcp_stress";
        } else if (a == "--mqtt-tcp-stress-pre") {
            const char* v = need("--mqtt-tcp-stress-pre");
            if (!v)
                return 1;
            mqtt_tcp_stress_pre = std::atoi(v);
            if (mqtt_tcp_stress_pre < 1)
                mqtt_tcp_stress_pre = 12;
        } else if (a == "--mqtt-updown-mix") {
            const char* v = need("--mqtt-updown-mix");
            if (!v)
                return 1;
            mqtt_updown_sec = std::atoi(v);
            mode            = "mqtt_updown_mix";
        } else if (a == "--mqtt-http-mix-sec") {
            const char* v = need("--mqtt-http-mix-sec");
            if (!v)
                return 1;
            mqtt_http_mix_sec = std::atoi(v);
            mode              = "mqtt_http_mix";
        } else if (a == "--mqtt-http-mix-interval") {
            const char* v = need("--mqtt-http-mix-interval");
            if (!v)
                return 1;
            mqtt_http_mix_interval = std::atoi(v);
        } else if (a == "--mqtt-updown-combo") {
            const char* v = need("--mqtt-updown-combo");
            if (!v)
                return 1;
            mqtt_updown_combo_sec = std::atoi(v);
            mode                  = "mqtt_updown_combo";
        }
        else if (a == "--pub-inline")
            mcfg.pub_inline = true;
        else if (a == "--down-blk")
            mcfg.down_blk = true;
        else if (a == "--pub-piece-ms") {
            const char* v = need("--pub-piece-ms");
            if (!v)
                return 1;
            mcfg.pub_piece_ms = std::atoi(v);
            if (mcfg.pub_piece_ms < 0)
                mcfg.pub_piece_ms = 0;
        } else if (a == "--bench-up-size") {
            const char* v = need("--bench-up-size");
            if (!v)
                return 1;
            mcfg.bench_up_size = std::atoi(v);
        } else if (a == "--bench-up-count") {
            const char* v = need("--bench-up-count");
            if (!v)
                return 1;
            mcfg.bench_up_count = std::atoi(v);
            if (mcfg.bench_up_count < 1)
                mcfg.bench_up_count = 1;
        }
        else if (a == "--mqtt-help") {
            PrintMqttUsage();
            return 0;
        } else if (a == "--mqtt-env") {
            const char* v = need("--mqtt-env");
            if (!v)
                return 1;
            env_path = v;
        } else if (a == "--mqtt-pub") {
            mode          = "pub";
            const char* v = need("--mqtt-pub");
            if (!v)
                return 1;
            payload = v;
        } else if (a == "--mqtt-pub-file") {
            mode          = "pub";
            const char* v = need("--mqtt-pub-file");
            if (!v)
                return 1;
            std::ifstream in(v, std::ios::binary);
            if (!in) {
                std::fprintf(stderr, "cannot open payload file\n");
                return 1;
            }
            payload.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        } else if (a == "--http-get") {
            mode          = "http";
            http_method   = "get";
            const char* v = need("--http-get");
            if (!v)
                return 1;
            http_url = v;
        } else if (a == "--http-post") {
            mode          = "http";
            http_method   = "post";
            const char* v = need("--http-post");
            if (!v)
                return 1;
            http_url = v;
        } else if (a == "--http-body") {
            const char* v = need("--http-body");
            if (!v)
                return 1;
            http_body = v;
        } else if (a == "--http-body-file") {
            const char* v = need("--http-body-file");
            if (!v)
                return 1;
            std::ifstream hin(v, std::ios::binary);
            if (!hin) {
                std::fprintf(stderr, "cannot open http body\n");
                return 1;
            }
            http_body.assign(std::istreambuf_iterator<char>(hin), std::istreambuf_iterator<char>());
            std::fprintf(stderr, "http_body_file=%s bytes=%zu\n", v, http_body.size());
        } else if (a == "--http-body-hex") {
            const char* v = need("--http-body-hex");
            if (!v)
                return 1;
            std::string herr;
            if (!HexPayload(v, &http_body, &herr)) {
                std::fprintf(stderr, "%s\n", herr.c_str());
                return 1;
            }
        } else if (a == "--mqtt-pub-hex") {
            mode          = "pub";
            const char* v = need("--mqtt-pub-hex");
            if (!v)
                return 1;
            std::string err;
            if (!HexPayload(v, &payload, &err)) {
                std::fprintf(stderr, "%s\n", err.c_str());
                return 1;
            }
        }
        else if (a == "--ctrl") {
            mode          = "ctrl";
            const char* v = need("--ctrl");
            if (!v)
                return 1;
            char* end = nullptr;
            const unsigned long sub = std::strtoul(v, &end, 0);
            if (!end || *end || sub > 255) {
                std::fprintf(stderr, "bad ctrl sub\n");
                return 1;
            }
            ctrl_sub = static_cast<unsigned>(sub);
            std::string hex;
            while (i + 1 < argc && argv[i + 1][0] != '-')
                hex += argv[++i];
            if (!hex.empty()) {
                std::string herr;
                if (!HexPayload(hex, &ctrl_extra, &herr)) {
                    std::fprintf(stderr, "%s\n", herr.c_str());
                    return 1;
                }
            }
        } else if (a == "--reset-658-soft")
            mode = "soft";
        else if (a == "--reset-658")
            mode = "hard_rst";
        else if (a == "--blk-up")
            mode = "up";
        else if (a == "--blk-dn")
            mode = "dn";
        else if (a == "--blk-armgo")
            blk_armgo = true;
        else if (a == "--blk-legacy")
            blk_armgo = false;
        else if (a == "--timing" || a == "--blk-timing") {
            blk_timing      = true;
            mcfg.blk_timing = true;
        } else if (a == "--blk-timeline") {
            blk_timeline = true;
            blk_timing   = true;
            mcfg.blk_timing = true;
        } else if (a == "--blk-pipe")
            blk_pipe = true;
        else if (a == "--dn-pad")
            dn_pad = true;
        else if (a == "-d") {
            const char* v = need("-d");
            if (!v)
                return 1;
            dev = v;
        } else if (a == "-s") {
            const char* v = need("-s");
            if (!v)
                return 1;
            ctrl = static_cast<uint32_t>(std::strtoul(v, nullptr, 0));
        } else if (a == "--dma-hz") {
            const char* v = need("--dma-hz");
            if (!v)
                return 1;
            dma = static_cast<uint32_t>(std::strtoul(v, nullptr, 0));
        } else if (a == "--retries") {
            const char* v = need("--retries");
            if (!v)
                return 1;
            retries = std::atoi(v);
        } else if (a == "--wait-int")
            wait_int = true;
        else if (a == "--wait-int-edge") {
            wait_int      = true;
            wait_int_edge = true;
        } else if (a == "--wait-int-poll-level") {
            wait_int      = true;
            wait_int_edge = false;
        } else if (a == "--int-settle-us") {
            const char* v = need("--int-settle-us");
            if (!v)
                return 1;
            settle_us = std::atoi(v);
            if (settle_us < 0)
                settle_us = 0;
        }
        else if (a == "--xfer-delay-ms") {
            const char* v = need("--xfer-delay-ms");
            if (!v)
                return 1;
            xfer_delay_ms = std::atoi(v);
            if (xfer_delay_ms < 0)
                xfer_delay_ms = 0;
        }
        else if (a == "--gap") {
            const char* v = need("--gap");
            if (!v)
                return 1;
            gap = std::atoi(v);
        } else if (a == "--idle-ms") {
            const char* v = need("--idle-ms");
            if (!v)
                return 1;
            idle = std::atoi(v);
        } else if (a == "-n") {
            const char* v = need("-n");
            if (!v)
                return 1;
            rounds = std::atoi(v);
        } else if (a == "--len") {
            const char* v = need("--len");
            if (!v)
                return 1;
            len = std::atoi(v);
        } else if (a == "--empty-wait-ms") {
            const char* v = need("--empty-wait-ms");
            if (!v)
                return 1;
            empty_wait_ms = std::atoi(v);
        } else if (a == "--ready-ms") {
            const char* v = need("--ready-ms");
            if (!v)
                return 1;
            ready_ms = std::atoi(v);
        } else if (a == "--uart-baud") {
            const char* v = need("--uart-baud");
            if (!v)
                return 1;
            uart_baud = static_cast<uint32_t>(std::strtoul(v, nullptr, 0));
        } else if (a == "--timeout-ms") {
            const char* v = need("--timeout-ms");
            if (!v)
                return 1;
            timeout = std::atoi(v);
        }
    }
    if (mode.empty()) {
        std::fprintf(stderr,
                     "v2: --v2-status | --v2-info | --at TEXT | --ctrl SUB [hex] | --reset-658 | --reset-658-soft | --blk-up | --blk-dn | --wait-int\n"
                     "  --v2-info 先发带会话号的 FLUSH（每进程固定、重发不变），再读 CTRL sub 7 INFO。\n"
                     "  --blk-up 默认 ARMGO 一帧武装（--blk-armgo），--blk-legacy 退回 ARM/GO 两帧。\n"
                     "  控制帧可试 -s 200000，块突发仍 1 MHz；建议配合 --wait-int（只读 GPIO41）。\n"
                     "  --wait-int 时传输前不再固定睡 1 ms，默认电平轮询。BLK 武装在 ARMGO 传输期间就采样 INT 脉冲，不靠 --xfer-delay-ms。\n"
                     "  验收：--wait-int --xfer-delay-ms 0。脉冲超时发 PING 再试，不把 delay=1 当 MQTT/BLK 默认。\n"
                     "  --wait-int-edge 改等 GPIO41 上升沿（武装等待时，进 poll 前已经是高也算等到）。\n"
                     "  突发返回后的结果等待先等变低再等变高；低电平超时记 int_low_timeout，不发控制帧。\n"
                     "  --int-settle-us N 只在边沿等到之后忙等 N 微秒。--wait-int-poll-level 强制电平轮询。\n"
                     "  --timing（或 --blk-timing）在 BLK_UP 结束时打印 wait-int / ctrl-spi / dma-spi 摘要。\n"
                     "  量产传图：--http-post URL --http-upload-img FILE（模组 HTTP AT，MHTTPCONTENT 按 4096 分包）。\n"
                     "  可选独占提速：--tcp-http-upload-img FILE（TCP 透传 POST，期间不能发 MQTT AT）。\n");
        return 1;
    }
    Rv1106::Ac658::V2::Driver link;
    link.set_ctrl_hz(ctrl);
    link.set_dma_hz(dma);
    link.set_gap_ms(gap);
    link.set_idle_ms(idle);
    link.set_ready_ms(ready_ms);
    if (uart_baud == 0) {
        const char* eb = std::getenv("AC658_UART_BAUD");
        if (eb && eb[0])
            uart_baud = static_cast<uint32_t>(std::strtoul(eb, nullptr, 0));
    }
    if (uart_baud == Rv1106::Ac658::V2::kUartBaudDefault)
        uart_baud = 0;
    link.set_uart_baud(uart_baud);
    link.set_empty_wait_ms(empty_wait_ms);
    link.set_max_retries(retries);
    link.set_wait_int(wait_int);
    link.set_wait_int_edge(wait_int_edge);
    link.set_int_settle_us(settle_us);
    link.set_xfer_delay_ms(xfer_delay_ms);
    link.set_blk_armgo(blk_armgo);
    link.set_blk_timing(blk_timing);
    link.set_blk_timeline(blk_timeline);
    link.set_blk_pipe(blk_pipe);
    link.set_dn_pad(dn_pad);
    if (!pub_file.empty() && mode != "run") {
        std::fprintf(stderr, "--pub-file requires --mqtt-run\n");
        return 1;
    }
    if ((pub_count > 0 || run_for_sec > 0) && mode != "run") {
        std::fprintf(stderr, "--pub-count and --run-for-sec require --mqtt-run\n");
        return 1;
    }
    std::string err;
    if (!link.Open(dev, &err)) {
        std::fprintf(stderr, "open failed: %s\n", err.c_str());
        return 1;
    }
    if (mode == "http")
        return RunHttp(link, http_method, http_url, http_body, http_blk, http_img_file, &err);
    if (mode == "tcp_http")
        return RunTcpHttpUpload(link, tcp_http_img_file, blk_timeline, &err);
    if (mode == "tcp_http_latency") {
        if (tcp_http_img_file.empty()) {
            const char* img = std::getenv("TCP_HTTP_IMG");
            if (img)
                tcp_http_img_file = img;
        }
        return RunTcpHttpLatency(link, tcp_http_latency_variant, tcp_http_img_file, &err);
    }
    if (mode == "tcp_http_get")
        return RunTcpHttpGet(link, &err);
    if (mode == "spi_pump_bench")
        return RunSpiPumpBench(link, spi_pump_bench_sec > 0 ? spi_pump_bench_sec : 60, &err);
    if (mode == "mqtt_up_bench") {
        std::string path = env_path;
        if (path.empty()) {
            const char* e = std::getenv("AC658_MQTT_ENV");
            if (e)
                path = e;
        }
        if (path.empty()) {
            std::fprintf(stderr, "need --mqtt-env\n");
            return 1;
        }
        return RunMqttUpBench(link, path, mqtt_up_bench_sec > 0 ? mqtt_up_bench_sec : 60, mqtt_up_payload, &err);
    }
    if (mode == "mqtt_down_disc_cycle") {
        std::string path = env_path;
        if (path.empty()) {
            const char* e = std::getenv("AC658_MQTT_ENV");
            if (e)
                path = e;
        }
        if (path.empty()) {
            std::fprintf(stderr, "need --mqtt-env\n");
            return 1;
        }
        return RunMqttDownDiscCycle(link, path, mqtt_down_bench_sec > 0 ? mqtt_down_bench_sec : 300, mqtt_down_disc_seg,
                                    mqtt_down_payload, mqtt_cached_mode, &err);
    }
    if (mode == "mqtt_updown_mix") {
        std::string path = env_path;
        if (path.empty()) {
            const char* e = std::getenv("AC658_MQTT_ENV");
            if (e)
                path = e;
        }
        if (path.empty()) {
            std::fprintf(stderr, "need --mqtt-env\n");
            return 1;
        }
        return RunMqttUpDownMix(link, path, mqtt_updown_sec > 0 ? mqtt_updown_sec : 60, &err);
    }
    if (mode == "mqtt_updown_combo") {
        std::string path = env_path;
        if (path.empty()) {
            const char* e = std::getenv("AC658_MQTT_ENV");
            if (e)
                path = e;
        }
        if (path.empty()) {
            std::fprintf(stderr, "need --mqtt-env\n");
            return 1;
        }
        const int piece_ms = mcfg.pub_piece_ms > 0 && mcfg.pub_piece_ms != 300 ? mcfg.pub_piece_ms : 1;
        return RunMqttUpDownCombo(link, path, mqtt_updown_combo_sec > 0 ? mqtt_updown_combo_sec : 120,
                                  mqtt_up_payload > 0 ? mqtt_up_payload : 1024, mqtt_down_payload, mcfg.pub_blk,
                                  piece_ms, &err);
    }
    if (mode == "mqtt_http_mix") {
        std::string path = env_path;
        if (path.empty()) {
            const char* e = std::getenv("AC658_MQTT_ENV");
            if (e)
                path = e;
        }
        if (path.empty()) {
            std::fprintf(stderr, "need --mqtt-env\n");
            return 1;
        }
        if (tcp_http_img_file.empty()) {
            std::fprintf(stderr, "--tcp-http-upload-img required for mqtt-http-mix\n");
            return 1;
        }
        const int sec = mqtt_http_mix_sec > 0 ? mqtt_http_mix_sec : 3600;
        const int iv  = mqtt_http_mix_interval > 0 ? mqtt_http_mix_interval : 180;
        return RunMqttHttpMixHour(link, path, tcp_http_img_file, sec, iv,
                                  mqtt_up_payload > 0 ? mqtt_up_payload : 1024, mqtt_down_payload, &err);
    }
    if (mode == "mqtt_down_bench" || mode == "mqtt_tcp_mix" || mode == "mqtt_tcp_stress") {
        std::string path = env_path;
        if (path.empty()) {
            const char* e = std::getenv("AC658_MQTT_ENV");
            if (e)
                path = e;
        }
        if (path.empty()) {
            std::fprintf(stderr, "need --mqtt-env or AC658_MQTT_ENV\n");
            return 1;
        }
        if (mode == "mqtt_down_bench")
            return RunMqttDownBench(link, path, mqtt_down_bench_sec, mqtt_down_payload, mqtt_cached_mode,
                                    down_bench_opts, &err);
        if (mqtt_tcp_mix_img.empty())
            mqtt_tcp_mix_img = tcp_http_img_file;
        if (mqtt_tcp_mix_img.empty()) {
            std::fprintf(stderr, "--mqtt-tcp-mix-img or --tcp-http-upload-img required\n");
            return 1;
        }
        if (mode == "mqtt_tcp_stress") {
            const int post = mqtt_tcp_stress_sec > 0 ? mqtt_tcp_stress_sec : 45;
            return RunMqttTcpStress(link, path, mqtt_tcp_mix_img, mqtt_cached_mode, mqtt_tcp_stress_pre, post,
                                    mqtt_up_payload > 0 ? mqtt_up_payload : 1024, mqtt_down_payload, &err);
        }
        return RunMqttTcpMix(link, path, mqtt_tcp_mix_img, mqtt_cached_mode, &err);
    }
    if (mode == "mqtt_tcp_coexist") {
        std::string path = env_path;
        if (path.empty()) {
            const char* e = std::getenv("AC658_MQTT_ENV");
            if (e)
                path = e;
        }
        if (path.empty()) {
            std::fprintf(stderr, "--mqtt-tcp-coexist needs --mqtt-env or AC658_MQTT_ENV\n");
            return 1;
        }
        return RunMqttTcpCoexist(link, path, &err);
    }
    if (mode == "status")
        return link.ReadStatus();
    if (mode == "info")
        return link.ReadInfo();
    if (mode == "ctrl") {
        const auto* extra = reinterpret_cast<const uint8_t*>(ctrl_extra.data());
        return link.Ctrl(static_cast<uint8_t>(ctrl_sub), ctrl_extra.empty() ? nullptr : extra,
                         static_cast<int>(ctrl_extra.size()));
    }
    if (mode == "soft")
        return link.SoftReset();
    if (mode == "hard_rst")
        return link.HardResetPhyRst();
    if (mode == "at")
        return link.ExchangeAt(at, timeout);
    if (mode == "cpin" || mode == "cereg" || mode == "mipcall" || mode == "mqttstate" || mode == "boot" ||
        mode == "pub" || mode == "run") {
        std::string err;
        const int   rc = RunMqttMode(link, mode, env_path, payload, fresh, pub_file, pub_interval_ms, pub_count,
                                     run_for_sec, mcfg, &err);
        if (!err.empty())
            std::fprintf(stderr, "%s\n", err.c_str());
        return rc;
    }
    if (len < 1 || len > 2047 || rounds < 1)
        return 1;
    if (mode == "up")
        return link.BlkUp(len, rounds);
    return link.BlkDn(len, rounds);
}
