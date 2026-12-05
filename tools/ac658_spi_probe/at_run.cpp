#include "ac658_at.hpp"
#include "ac658_mqtt.hpp"
#include "ac658_v2_link.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>

#include <time.h>

namespace {

void PrintBj(const char* tag)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    char buf[32];
    std::strftime(buf, sizeof buf, "%F %T", &tm);
    std::fprintf(stderr, "bj_time %s %s\n", tag, buf);
    std::fflush(stderr);
}

int NowMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int>(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

void LogModemRx(const std::string& bytes)
{
    std::fputs("modem rx hex=", stderr);
    for (unsigned char c : bytes)
        std::fprintf(stderr, "%02X", c);
    std::fputs(" text=", stderr);
    for (unsigned char c : bytes)
        std::fputc((c >= 0x20 && c <= 0x7E) ? static_cast<char>(c) : '.', stderr);
    std::fputc('\n', stderr);
}

class DriverPort : public Rv1106::Ac658::V2::AtPort {
public:
    explicit DriverPort(Rv1106::Ac658::V2::Driver& driver)
        : driver_(driver)
    {
    }
    void set_log_rx(bool on) { log_rx_ = on; }
    bool Write(const std::string& data, std::string* err) override { return driver_.Write(data, err); }
    bool Poll(int wait_ms, std::string* err) override { return driver_.Poll(wait_ms, err); }
    std::string Pull() override
    {
        const std::string out = driver_.Received();
        driver_.DropReceived(out.size());
        if (log_rx_ && !out.empty())
            LogModemRx(out);
        return out;
    }

private:
    Rv1106::Ac658::V2::Driver& driver_;
    bool                       log_rx_ = false;
};

}  // namespace

void ParseOptInt(const std::string& value, int* out)
{
    if (value.empty() || !out)
        return;
    char* end = nullptr;
    const long v = std::strtol(value.c_str(), &end, 10);
    if (end == value.c_str() || (end && *end != '\0'))
        return;
    *out = static_cast<int>(v);
}

void ApplyEnv(const char* key, const std::string& value, Rv1106::Ac658::V2::MqttBringUp* cfg)
{
    if (std::strcmp(key, "MQTT_HOST") == 0)
        cfg->host = value;
    else if (std::strcmp(key, "MQTT_PORT") == 0)
        cfg->port = std::atoi(value.c_str());
    else if (std::strcmp(key, "MQTT_CLIENT_ID") == 0)
        cfg->client_id = value;
    else if (std::strcmp(key, "MQTT_USER") == 0)
        cfg->user = value;
    else if (std::strcmp(key, "MQTT_PASSWD") == 0)
        cfg->passwd = value;
    else if (std::strcmp(key, "APN") == 0)
        cfg->apn = value;
    else if (std::strcmp(key, "MQTT_DOWN_TOPIC") == 0)
        cfg->down_topic = value;
    else if (std::strcmp(key, "MQTT_UP_TOPIC") == 0)
        cfg->up_topic = value;
    else if (std::strcmp(key, "MQTT_KEEPALIVE") == 0)
        ParseOptInt(value, &cfg->keepalive_s);
    else if (std::strcmp(key, "MQTT_CLEAN_SESSION") == 0)
        ParseOptInt(value, &cfg->clean_session);
}

bool LoadMqttEnv(const std::string& path, Rv1106::Ac658::V2::MqttBringUp* cfg, std::string* err)
{
    if (!path.empty()) {
        std::ifstream in(path.c_str());
        if (!in) {
            if (err)
                *err = "cannot open " + path;
            return false;
        }
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#')
                continue;
            const std::size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            std::string key = line.substr(0, eq);
            std::string val = line.substr(eq + 1);
            if (!val.empty() && val.back() == '\r')
                val.pop_back();
            ApplyEnv(key.c_str(), val, cfg);
        }
    }
    auto over = [&](const char* env, const char* key) {
        const char* v = std::getenv(env);
        if (v && v[0])
            ApplyEnv(key, v, cfg);
    };
    over("AC658_MQTT_HOST", "MQTT_HOST");
    over("AC658_MQTT_PORT", "MQTT_PORT");
    over("AC658_MQTT_CLIENT_ID", "MQTT_CLIENT_ID");
    over("AC658_MQTT_USER", "MQTT_USER");
    over("AC658_MQTT_PASSWD", "MQTT_PASSWD");
    over("AC658_MQTT_APN", "APN");
    return true;
}

namespace {

bool AccountReady(const Rv1106::Ac658::V2::MqttBringUp& cfg, std::string* err)
{
    if (cfg.host.empty() || cfg.client_id.empty() || cfg.user.empty() || cfg.passwd.empty()) {
        if (err)
            *err = "need MQTT_HOST, MQTT_CLIENT_ID, MQTT_USER and MQTT_PASSWD";
        return false;
    }
    if (cfg.passwd.find('<') != std::string::npos) {
        if (err)
            *err = "MQTT_PASSWD is still a placeholder";
        return false;
    }
    return true;
}

void PrintUrc(const Rv1106::Ac658::V2::UrcMsg& urc)
{
    if (urc.kind == "conn")
        std::printf("urc conn state=%d\n", urc.conn_state);
    else if (urc.kind == "suback")
        std::printf("urc suback code=%d\n", urc.codes.empty() ? -1 : urc.codes[0]);
    else
        std::printf("urc %s\n", urc.kind.c_str());
    std::fflush(stdout);
}

struct MqttRunStats {
    int down    = 0;
    int pub_ok  = 0;
    int pub_fail = 0;
    int at_err  = 0;
};

MqttRunStats* g_run_stats = nullptr;

void PrintPub(const Rv1106::Ac658::V2::PublishMsg& msg)
{
    const int ts = NowMs();
    struct timespec rt;
    clock_gettime(CLOCK_REALTIME, &rt);
    struct tm tm;
    localtime_r(&rt.tv_sec, &tm);
    char wall[32];
    std::strftime(wall, sizeof wall, "%F %T", &tm);
    std::printf("down mid=%d len=%zu\n", msg.mid, msg.payload.size());
    std::printf("down_wall=%s down_ts=%d mid=%d len=%zu\n", wall, ts, msg.mid, msg.payload.size());
    std::fwrite(msg.payload.data(), 1, msg.payload.size(), stdout);
    std::printf("\n");
    std::fflush(stdout);
    if (g_run_stats)
        ++g_run_stats->down;
}

}  // namespace

bool HexPayload(const std::string& hex, std::string* out, std::string* err)
{
    out->clear();
    int nibble = -1;
    for (char c : hex) {
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t')
            continue;
        int v = -1;
        if (c >= '0' && c <= '9')
            v = c - '0';
        else if (c >= 'a' && c <= 'f')
            v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            v = c - 'A' + 10;
        else {
            if (err)
                *err = "bad hex";
            return false;
        }
        if (nibble < 0)
            nibble = v;
        else {
            out->push_back(static_cast<char>((nibble << 4) | v));
            nibble = -1;
        }
    }
    if (nibble >= 0) {
        if (err)
            *err = "odd hex length";
        return false;
    }
    return true;
}

void PrintMqttUsage()
{
    std::fputs(
        "mqtt env: --mqtt-env FILE, or AC658_MQTT_ENV, plus optional AC658_MQTT_HOST / PORT /\n"
        "  CLIENT_ID / USER / PASSWD. APN is optional; set it only to send AT+CGDCONT.\n"
        "  MQTT_KEEPALIVE and MQTT_CLEAN_SESSION are optional. Omit them to keep the\n"
        "  module defaults (120 s, clean 0) and not send AT+MQTTCFG.\n"
        "  Example: tools/ac658_spi_probe/mqtt.env.example\n"
        "  Do not put the real password in the repo.\n"
        "  --at-cpin | --at-cereg | --at-mipcall | --at-mqttstate\n"
        "  --boot-mqtt [--mqtt-fresh]\n"
        "      default reuses MQTTSTATE 2 and only resubscribes;\n"
        "      --mqtt-fresh forces AT+MQTTDISC=0 then MQTTCONN\n"
        "  --mqtt-pub TEXT | --mqtt-pub-file PATH | --mqtt-pub-hex HEX\n"
        "      raw modem bytes go to stderr as hex and text, including the > prompt\n"
        "  --mqtt-run     stay up, print URC, downlink and CSQ; reconnect on conn 2/4,\n"
        "      90s stuck in 1/5/6/255, or two MQTTSTATE 3 replies in a row\n"
        "  --pub-file PATH          with --mqtt-run: repeat this file on the up topic\n"
        "  --pub-interval-ms N      gap between file sends, default 2000, minimum 2000\n"
        "  --pub-count N            how many times to send the file; 0 means until exit\n"
        "  --run-for-sec N          stop the session and print a summary; 0 means stay up\n"
        "      files longer than 4000 bytes are split; each piece waits for +MQTTPUB\n"
        "      and the next piece is at least 300 ms later. No other AT during a publish.\n"
        "      stdout adds down_wall= down_ts= mid= len= before the payload bytes\n"
        "  --pub-blk                after > send payload with BLK_UP (2044B chunks)\n"
        "  --pub-piece-ms N         gap between 4000B MQTT pieces, default 300\n"
        "  --down-blk               pull downlink with BLK_DN when rx_unsent>=384\n"
        "  --bench-up-size N        with --mqtt-run: publish N-byte payloads in a loop\n"
        "  --bench-up-count M       how many publishes (default 30)\n",
        stderr);
}

struct MqttRunConfig {
    bool pub_blk         = false;
    bool down_blk        = false;
    int  pub_piece_ms    = 300;
    int  bench_up_size   = 0;
    int  bench_up_count  = 30;
};

bool LoadPubFile(const std::string& path, std::string* out, std::string* err)
{
    std::ifstream in(path.c_str(), std::ios::binary);
    if (!in) {
        if (err)
            *err = "cannot open " + path;
        return false;
    }
    out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

// 一整份文件算一次发布。超过 4000 字节按片走数据模式，片间由 Publish 保证至少 300 ms。
// 发布过程里不调用 Tick，避免 CSQ / MQTTSTATE 插进 waiting_pub_。
bool PublishFile(Rv1106::Ac658::V2::MqttSession& session, const std::string& topic, int qos,
                 const std::string& bytes, MqttRunStats* stats)
{
    using Rv1106::Ac658::V2::AtStatus;
    constexpr std::size_t kPiece = 4000;
    if (bytes.empty()) {
        ++stats->pub_fail;
        ++stats->at_err;
        std::fprintf(stderr, "pub fail: empty file\n");
        return false;
    }
    for (std::size_t off = 0; off < bytes.size(); off += kPiece) {
        const std::size_t n = std::min(kPiece, bytes.size() - off);
        AtStatus          st = session.Publish(topic, bytes.substr(off, n), qos);
        if (!st.ok) {
            ++stats->pub_fail;
            ++stats->at_err;
            std::fprintf(stderr, "pub fail: %s\n", st.detail.c_str());
            return false;
        }
    }
    ++stats->pub_ok;
    std::fprintf(stderr, "pub ok bytes=%zu\n", bytes.size());
    return true;
}

void PrintRunSummary(const MqttRunStats& stats)
{
    std::fprintf(stderr, "mqtt-run summary pub_ok=%d pub_fail=%d down=%d at_err=%d\n",
                 stats.pub_ok, stats.pub_fail, stats.down, stats.at_err);
}

int RunMqttMode(Rv1106::Ac658::V2::Driver& link, const std::string& mode, const std::string& env_path,
                const std::string& payload, bool fresh, const std::string& pub_file, int pub_interval_ms,
                int pub_count, int run_for_sec, const MqttRunConfig& mcfg, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    if (!link.Start(err))
        return 1;
    DriverPort port(link);
    if (mode == "pub")
        port.set_log_rx(true);
    AtClient client(port, NowMs);
    client.OnPublish(PrintPub);
    MqttSession session(client);
    session.OnUrc(PrintUrc);
    MqttTransport tr;
    tr.link         = &link;
    tr.blk_up       = mcfg.pub_blk;
    tr.blk_down     = mcfg.down_blk;
    tr.piece_gap_ms = mcfg.pub_piece_ms;
    session.SetTransport(tr);
    link.ResetStatusPeak();
    MqttBringUp cfg;
    const char* env_from = std::getenv("AC658_MQTT_ENV");
    const std::string path = !env_path.empty() ? env_path : (env_from ? env_from : "");
    if (!path.empty() || std::getenv("AC658_MQTT_HOST") || std::getenv("AC658_MQTT_PASSWD")) {
        if (!LoadMqttEnv(path, &cfg, err))
            return 1;
    }
    if (mode == "cpin") {
        AtStatus st = client.Retry("AT+CPIN?", 1000, 3, CpinReady);
        std::printf("cpin %s\n", st.ok ? "ok" : st.detail.c_str());
        return st.ok ? 0 : 2;
    }
    if (mode == "cereg") {
        AtStatus st = client.Retry("AT+CEREG?", 2000, 30, CeregRegistered);
        std::printf("cereg %s\n", st.ok ? "ok" : st.detail.c_str());
        return st.ok ? 0 : 2;
    }
    if (mode == "mipcall") {
        AtStatus st = client.Retry("AT+MIPCALL=1,1", 10000, 3, MipcallHasIp);
        std::printf("mipcall %s\n", st.ok ? "ok" : st.detail.c_str());
        return st.ok ? 0 : 2;
    }
    if (mode == "mqttstate") {
        AtStatus st = client.Retry("AT+MQTTSTATE=0", 2000, 5, MqttStateUp);
        std::printf("mqttstate %s\n", st.ok ? "ok" : st.detail.c_str());
        return st.ok ? 0 : 2;
    }
    cfg.fresh = fresh;
    if (!AccountReady(cfg, err)) {
        PrintMqttUsage();
        return 1;
    }
    AtStatus st = session.BringUp(cfg);
    if (!st.ok) {
        std::fprintf(stderr, "boot failed: %s\n", st.detail.c_str());
        return 2;
    }
    std::printf("mqtt up\n");
    std::fflush(stdout);
    if (mode == "boot")
        return 0;
    if (mode == "pub") {
        PrintBj("start");
        st = session.Publish(cfg.up_topic, payload, cfg.qos);
        PrintBj("end");
        std::printf("pub %s\n", st.ok ? "ok" : st.detail.c_str());
        return st.ok ? 0 : 2;
    }
    if (mcfg.bench_up_size > 0 && mode == "run") {
        PrintBj("bench_up_start");
        link.ResetStatusPeak();
        std::string body(static_cast<std::size_t>(mcfg.bench_up_size), 'B');
        for (int i = 0; i < mcfg.bench_up_count; ++i)
            body[static_cast<std::size_t>(i % mcfg.bench_up_size)] = static_cast<char>('A' + (i % 26));
        int ok = 0;
        for (int i = 0; i < mcfg.bench_up_count; ++i) {
            link.MaybeSampleStatusPeak(NowMs());
            st = session.Publish(cfg.up_topic, body, cfg.qos);
            if (st.ok)
                ++ok;
            else {
                std::fprintf(stderr, "bench pub fail i=%d: %s\n", i, st.detail.c_str());
                break;
            }
        }
        PrintBj("bench_up_end");
        const StatusPeak& pk = link.status_peak();
        std::fprintf(stderr, "bench_up size=%d count=%d ok=%d peak_tx_used=%u peak_rx_used=%u peak_rx_unsent=%u\n",
                     mcfg.bench_up_size, mcfg.bench_up_count, ok, pk.max_tx_used, pk.max_rx_used, pk.max_rx_unsent);
        return ok == mcfg.bench_up_count ? 0 : 2;
    }
    MqttRunStats stats;
    g_run_stats = &stats;
    std::string file_bytes;
    if (!pub_file.empty()) {
        if (!LoadPubFile(pub_file, &file_bytes, err)) {
            g_run_stats = nullptr;
            return 1;
        }
    }
    const int   started     = NowMs();
    int         sent_files  = 0;
    int         next_pub_ms = started;
    std::string seen_err;
    int         shown = -1;
    while (true) {
        if (run_for_sec > 0 && NowMs() - started >= run_for_sec * 1000)
            break;
        const bool more = !file_bytes.empty() && (pub_count <= 0 || sent_files < pub_count);
        if (more && NowMs() >= next_pub_ms) {
            link.MaybeSampleStatusPeak(NowMs());
            if (sent_files == 0)
                PrintBj("pub_file_start");
            PublishFile(session, cfg.up_topic, cfg.qos, file_bytes, &stats);
            ++sent_files;
            next_pub_ms = NowMs() + pub_interval_ms;
            if (pub_count > 0 && sent_files >= pub_count)
                PrintBj("pub_file_end");
            continue;
        }
        const std::string before = session.LastError();
        session.Tick();
        const std::string after = session.LastError();
        if (!after.empty() && after != before && after != seen_err) {
            seen_err = after;
            ++stats.at_err;
            std::fprintf(stderr, "at err: %s\n", after.c_str());
        }
        if (client.HaveCsq() && client.Rssi() != shown) {
            shown = client.Rssi();
            std::printf("csq rssi=%d ber=%d\n", client.Rssi(), client.Ber());
            std::fflush(stdout);
        }
        if (!file_bytes.empty() && pub_count > 0 && sent_files >= pub_count && stats.pub_ok >= pub_count)
            break;
    }
    g_run_stats = nullptr;
    PrintRunSummary(stats);
    {
        const StatusPeak& pk = link.status_peak();
        std::fprintf(stderr, "status_peak tx_used=%u rx_used=%u rx_unsent=%u\n", pk.max_tx_used, pk.max_rx_used,
                     pk.max_rx_unsent);
    }
    if (!file_bytes.empty() && pub_count > 0 && stats.pub_ok < pub_count)
        return 2;
    return 0;
}
