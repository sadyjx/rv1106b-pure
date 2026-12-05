#include "ac658_at.hpp"
#include "ac658_http.hpp"
#include "ac658_v2_link.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>

#include <time.h>

namespace {

struct Md5Ctx {
    uint32_t      state[4];
    uint32_t      count[2];
    unsigned char buffer[64];
};

#define MD5_ROTL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
#define MD5_F(x, y, z) (((x) & (y)) | ((~x) & (z)))
#define MD5_G(x, y, z) (((x) & (z)) | ((y) & (~z)))
#define MD5_H(x, y, z) ((x) ^ (y) ^ (z))
#define MD5_I(x, y, z) ((y) ^ ((x) | (~z)))
#define MD5_STEP(f, a, b, c, d, x, t, s) \
    (a) += f((b), (c), (d)) + (x) + (t); \
    (a) = (b) + MD5_ROTL((a), (s));

void Md5Transform(uint32_t state[4], const unsigned char block[64])
{
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t x[16];
    for (int i = 0; i < 16; ++i)
        x[i] = static_cast<uint32_t>(block[i * 4]) | (static_cast<uint32_t>(block[i * 4 + 1]) << 8) |
               (static_cast<uint32_t>(block[i * 4 + 2]) << 16) | (static_cast<uint32_t>(block[i * 4 + 3]) << 24);
    MD5_STEP(MD5_F, a, b, c, d, x[0], 0xd76aa478, 7);
    MD5_STEP(MD5_F, d, a, b, c, x[1], 0xe8c7b756, 12);
    MD5_STEP(MD5_F, c, d, a, b, x[2], 0x242070db, 17);
    MD5_STEP(MD5_F, b, c, d, a, x[3], 0xc1bdceee, 22);
    MD5_STEP(MD5_F, a, b, c, d, x[4], 0xf57c0faf, 7);
    MD5_STEP(MD5_F, d, a, b, c, x[5], 0x4787c62a, 12);
    MD5_STEP(MD5_F, c, d, a, b, x[6], 0xa8304613, 17);
    MD5_STEP(MD5_F, b, c, d, a, x[7], 0xfd469501, 22);
    MD5_STEP(MD5_F, a, b, c, d, x[8], 0x698098d8, 7);
    MD5_STEP(MD5_F, d, a, b, c, x[9], 0x8b44f7af, 12);
    MD5_STEP(MD5_F, c, d, a, b, x[10], 0xffff5bb1, 17);
    MD5_STEP(MD5_F, b, c, d, a, x[11], 0x895cd7be, 22);
    MD5_STEP(MD5_F, a, b, c, d, x[12], 0x6b901122, 7);
    MD5_STEP(MD5_F, d, a, b, c, x[13], 0xfd987193, 12);
    MD5_STEP(MD5_F, c, d, a, b, x[14], 0xa679438e, 17);
    MD5_STEP(MD5_F, b, c, d, a, x[15], 0x49b40821, 22);
    MD5_STEP(MD5_G, a, b, c, d, x[1], 0xf61e2562, 5);
    MD5_STEP(MD5_G, d, a, b, c, x[6], 0xc040b340, 9);
    MD5_STEP(MD5_G, c, d, a, b, x[11], 0x265e5a51, 14);
    MD5_STEP(MD5_G, b, c, d, a, x[0], 0xe9b6c7aa, 20);
    MD5_STEP(MD5_G, a, b, c, d, x[5], 0xd62f105d, 5);
    MD5_STEP(MD5_G, d, a, b, c, x[10], 0x02441453, 9);
    MD5_STEP(MD5_G, c, d, a, b, x[15], 0xd8a1e681, 14);
    MD5_STEP(MD5_G, b, c, d, a, x[4], 0xe7d3fbc8, 20);
    MD5_STEP(MD5_G, a, b, c, d, x[9], 0x21e1cde6, 5);
    MD5_STEP(MD5_G, d, a, b, c, x[14], 0xc33707d6, 9);
    MD5_STEP(MD5_G, c, d, a, b, x[3], 0xf4d50d87, 14);
    MD5_STEP(MD5_G, b, c, d, a, x[8], 0x455a14ed, 20);
    MD5_STEP(MD5_G, a, b, c, d, x[13], 0xa9e3e905, 5);
    MD5_STEP(MD5_G, d, a, b, c, x[2], 0xfcefa3f8, 9);
    MD5_STEP(MD5_G, c, d, a, b, x[7], 0x676f02d9, 14);
    MD5_STEP(MD5_G, b, c, d, a, x[12], 0x8d2a4c8a, 20);
    MD5_STEP(MD5_H, a, b, c, d, x[5], 0xfffa3942, 4);
    MD5_STEP(MD5_H, d, a, b, c, x[8], 0x8771f681, 11);
    MD5_STEP(MD5_H, c, d, a, b, x[11], 0x6d9d6122, 16);
    MD5_STEP(MD5_H, b, c, d, a, x[14], 0xfde5380c, 23);
    MD5_STEP(MD5_H, a, b, c, d, x[1], 0xa4beea44, 4);
    MD5_STEP(MD5_H, d, a, b, c, x[4], 0x4bdecfa9, 11);
    MD5_STEP(MD5_H, c, d, a, b, x[7], 0xf6bb4b60, 16);
    MD5_STEP(MD5_H, b, c, d, a, x[10], 0xbebfbc70, 23);
    MD5_STEP(MD5_H, a, b, c, d, x[13], 0x289b7ec6, 4);
    MD5_STEP(MD5_H, d, a, b, c, x[0], 0xeaa127fa, 11);
    MD5_STEP(MD5_H, c, d, a, b, x[3], 0xd4ef3085, 16);
    MD5_STEP(MD5_H, b, c, d, a, x[6], 0x04881d05, 23);
    MD5_STEP(MD5_H, a, b, c, d, x[9], 0xd9d4d039, 4);
    MD5_STEP(MD5_H, d, a, b, c, x[12], 0xe6db99e5, 11);
    MD5_STEP(MD5_H, c, d, a, b, x[15], 0x1fa27cf8, 16);
    MD5_STEP(MD5_H, b, c, d, a, x[2], 0xc4ac5665, 23);
    MD5_STEP(MD5_I, a, b, c, d, x[0], 0xf4292244, 6);
    MD5_STEP(MD5_I, d, a, b, c, x[7], 0x432aff97, 10);
    MD5_STEP(MD5_I, c, d, a, b, x[14], 0xab9423a7, 15);
    MD5_STEP(MD5_I, b, c, d, a, x[5], 0xfc93a039, 21);
    MD5_STEP(MD5_I, a, b, c, d, x[12], 0x655b59c3, 6);
    MD5_STEP(MD5_I, d, a, b, c, x[3], 0x8f0ccc92, 10);
    MD5_STEP(MD5_I, c, d, a, b, x[10], 0xffeff47d, 15);
    MD5_STEP(MD5_I, b, c, d, a, x[1], 0x85845dd1, 21);
    MD5_STEP(MD5_I, a, b, c, d, x[8], 0x6fa87e4f, 6);
    MD5_STEP(MD5_I, d, a, b, c, x[15], 0xfe2ce6e0, 10);
    MD5_STEP(MD5_I, c, d, a, b, x[6], 0xa3014314, 15);
    MD5_STEP(MD5_I, b, c, d, a, x[13], 0x4e0811a1, 21);
    MD5_STEP(MD5_I, a, b, c, d, x[4], 0xf7537e82, 6);
    MD5_STEP(MD5_I, d, a, b, c, x[11], 0xbd3af235, 10);
    MD5_STEP(MD5_I, c, d, a, b, x[2], 0x2ad7d2bb, 15);
    MD5_STEP(MD5_I, b, c, d, a, x[9], 0xeb86d391, 21);
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

void Md5Init(Md5Ctx* ctx)
{
    ctx->count[0] = ctx->count[1] = 0;
    ctx->state[0]                 = 0x67452301;
    ctx->state[1]                 = 0xefcdab89;
    ctx->state[2]                 = 0x98badcfe;
    ctx->state[3]                 = 0x10325476;
}

void Md5Update(Md5Ctx* ctx, const unsigned char* data, std::size_t len)
{
    std::size_t index = (ctx->count[0] >> 3) & 0x3f;
    if ((ctx->count[0] += static_cast<uint32_t>(len << 3)) < static_cast<uint32_t>(len << 3))
        ctx->count[1]++;
    ctx->count[1] += static_cast<uint32_t>(len >> 29);
    std::size_t part = 64 - index;
    std::size_t i    = 0;
    if (len >= part) {
        std::memcpy(&ctx->buffer[index], data, part);
        Md5Transform(ctx->state, ctx->buffer);
        for (i = part; i + 63 < len; i += 64)
            Md5Transform(ctx->state, &data[i]);
        index = 0;
    }
    std::memcpy(&ctx->buffer[index], &data[i], len - i);
}

void Md5Final(Md5Ctx* ctx, unsigned char digest[16])
{
    unsigned char bits[8];
    for (int i = 0; i < 4; ++i) {
        bits[i]     = static_cast<unsigned char>(ctx->count[0] >> (i * 8));
        bits[i + 4] = static_cast<unsigned char>(ctx->count[1] >> (i * 8));
    }
    unsigned char pad[64] = {0x80};
    std::size_t   index   = (ctx->count[0] >> 3) & 0x3f;
    std::size_t   pad_len = index < 56 ? 56 - index : 120 - index;
    Md5Update(ctx, pad, pad_len);
    Md5Update(ctx, bits, 8);
    for (int i = 0; i < 4; ++i) {
        digest[i * 4]     = static_cast<unsigned char>(ctx->state[i]);
        digest[i * 4 + 1] = static_cast<unsigned char>(ctx->state[i] >> 8);
        digest[i * 4 + 2] = static_cast<unsigned char>(ctx->state[i] >> 16);
        digest[i * 4 + 3] = static_cast<unsigned char>(ctx->state[i] >> 24);
    }
}

void Md5Hex(const unsigned char digest[16], char out[33])
{
    for (int i = 0; i < 16; ++i)
        std::sprintf(out + i * 2, "%02x", digest[i]);
    out[32] = '\0';
}

void Md5Of(const std::string& data, char out[33])
{
    Md5Ctx        ctx;
    unsigned char dig[16];
    Md5Init(&ctx);
    Md5Update(&ctx, reinterpret_cast<const unsigned char*>(data.data()), data.size());
    Md5Final(&ctx, dig);
    Md5Hex(dig, out);
}

bool Md5SelfTest()
{
    Md5Ctx        ctx;
    unsigned char dig[16];
    char          hex[33];
    Md5Init(&ctx);
    Md5Update(&ctx, reinterpret_cast<const unsigned char*>("abc"), 3);
    Md5Final(&ctx, dig);
    Md5Hex(dig, hex);
    return std::strcmp(hex, "900150983cd24fb0d6963f7d28e17f72") == 0;
}

int NowMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int>(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

class DriverPort : public Rv1106::Ac658::V2::AtPort {
public:
    explicit DriverPort(Rv1106::Ac658::V2::Driver& driver)
        : driver_(driver)
    {
    }
    bool Write(const std::string& data, std::string* err) override { return driver_.Write(data, err); }
    bool Poll(int wait_ms, std::string* err) override { return driver_.Poll(wait_ms, err); }
    std::string Pull() override
    {
        const std::string out = driver_.Received();
        driver_.DropReceived(out.size());
        return out;
    }

private:
    Rv1106::Ac658::V2::Driver& driver_;
};

void PrintMqttState(Rv1106::Ac658::V2::AtClient& client, const char* when)
{
    int      code = -1;
    Rv1106::Ac658::V2::AtStatus st = client.Command(
        "AT+MQTTSTATE=0", 2000, [&](const std::string& line) {
            if (Rv1106::Ac658::V2::LineIsError(line))
                return true;
            const std::size_t at = line.find("+MQTTSTATE:");
            if (at == std::string::npos)
                return false;
            std::size_t i = line.find(':', at);
            if (i == std::string::npos)
                return false;
            ++i;
            while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
                ++i;
            if (i >= line.size() || line[i] < '0' || line[i] > '9')
                return false;
            if (i + 1 < line.size() && line[i + 1] >= '0' && line[i + 1] <= '9')
                return false;
            code = line[i] - '0';
            return true;
        });
    if (!st.ok || code < 0)
        std::fprintf(stderr, "mqttstate %s=missing\n", when);
    else
        std::fprintf(stderr, "mqttstate %s=%d\n", when, code);
}

}  // namespace

int RunHttp(Rv1106::Ac658::V2::Driver& link, const std::string& method, const std::string& url,
            const std::string& body, bool http_blk, const std::string& img_file, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    (void)http_blk;
    std::string post_url  = url;
    std::string post_body = body;
    if (!img_file.empty() && post_body.empty()) {
        std::ifstream in(img_file, std::ios::binary);
        if (!in) {
            if (err)
                *err = "cannot open image";
            return 2;
        }
        post_body.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    if (method == "post" && !img_file.empty() && post_url.empty()) {
        if (const char* env_u = std::getenv("HTTP_POST_URL"))
            post_url = env_u;
    }
    if (method == "post" && !img_file.empty() && post_url.empty()) {
        if (err)
            *err = "need --http-post or HTTP_POST_URL";
        return 2;
    }
    if (!link.Start(err))
        return 1;
    DriverPort port(link);
    AtClient   client(port, NowMs);
    PrintMqttState(client, "before");
    HttpSession http(client);
    HttpResult  got;
    AtStatus    st;
    char        local_md5[33] = {};
    int         chunks        = 0;
    int         total_ms      = -1;
    const char* kind          = "raw";
    if (method == "post" && !img_file.empty()) {
        Md5Of(post_body, local_md5);
        chunks = post_body.empty()
                     ? 0
                     : static_cast<int>((post_body.size() + static_cast<std::size_t>(kHttpAtChunkMax) - 1) /
                                        static_cast<std::size_t>(kHttpAtChunkMax));
        const char* ctype = std::getenv("HTTP_AT_CONTENT_TYPE");
        kind              = (ctype && std::strstr(ctype, "multipart")) ? "multipart" : "raw";
        std::fprintf(stderr, "http_at_md5_selftest=%d\n", Md5SelfTest() ? 1 : 0);
        std::fprintf(stderr,
                     "http_at_local body_kind=%s bytes=%zu chunks=%d chunk_max=%d chunked=0 local_md5=%s\n", kind,
                     post_body.size(), chunks, kHttpAtChunkMax, local_md5);
        HttpChunkOpts opts;
        if (ctype && ctype[0])
            opts.content_type = ctype;
        const int t0 = NowMs();
        opts.after_body = [&](int nbytes, std::string* why) {
            // 排空本片 TX。interleave_rx=false：不在块间优先抽 MQTT。
            link.set_blk_pipe(true);
            const bool drained = link.BlkUpDrainTxQueue(2044, why, false);
            link.set_blk_pipe(false);
            if (!drained)
                return false;
            int uart_ms = static_cast<int>((static_cast<long long>(nbytes) * 10) / 460) + 12;
            if (uart_ms < 12)
                uart_ms = 12;
            if (uart_ms > 400)
                uart_ms = 400;
            link.YieldSpi(uart_ms);
            return link.WaitTxUsedZeroFast(2000, why);
        };
        st       = http.PostChunked(post_url, post_body, &got, opts);
        total_ms = NowMs() - t0;
    } else {
        st = method == "post" ? http.Post(post_url, post_body, &got) : http.Get(post_url, &got);
    }
    std::fprintf(stderr, "http status=%d header_len=%zu body_len=%zu cme=%d urc_err=%d %s\n", got.status,
                 got.header.size(), got.body.size(), got.cme, got.urc_err, st.ok ? "ok" : got.detail.c_str());
    if (method == "post" && !img_file.empty()) {
        std::string server_md5;
        std::string stored_url;
        if (!JsonStringField(got.body, "md5", &server_md5) && !JsonStringField(got.body, "hash", &server_md5))
            JsonStringField(got.body, "body_md5", &server_md5);
        JsonStringField(got.body, "url", &stored_url);
        const bool content_fail = got.detail.find("no >") != std::string::npos ||
                                  got.detail.find("write failed") != std::string::npos ||
                                  got.detail.find("content not") != std::string::npos ||
                                  got.detail.find("after body") != std::string::npos ||
                                  got.detail.find("create") != std::string::npos ||
                                  got.detail.find("header cfg") != std::string::npos ||
                                  got.detail.find("bad ") != std::string::npos;
        const int  content_ok = content_fail ? 0 : 1;
        const int  md5_match  = (!server_md5.empty() && server_md5 == local_md5) ? 1 : 0;
        const long long total_bps =
            total_ms > 0 ? (static_cast<long long>(post_body.size()) * 1000) / total_ms : 0;
        std::fprintf(stderr,
                     "http_at_result chunked=0 body_kind=%s bytes=%zu chunks=%d local_md5=%s server_md5=%s "
                     "md5_match=%d content_ok=%d http_status=%d cme=%d urc_err=%d total_ms=%d total_Bps=%lld url=%s "
                     "detail=%s\n",
                     kind, post_body.size(), chunks, local_md5, server_md5.empty() ? "-" : server_md5.c_str(), md5_match,
                     content_ok, got.status, got.cme, got.urc_err, total_ms, total_bps,
                     stored_url.empty() ? "-" : stored_url.c_str(), got.detail.empty() ? "-" : got.detail.c_str());
    }
    if (!got.header.empty())
        std::fwrite(got.header.data(), 1, got.header.size(), stderr);
    std::fwrite(got.body.data(), 1, got.body.size(), stdout);
    if (!got.body.empty() && got.body.back() != '\n')
        std::fputc('\n', stdout);
    if (method == "post") {
        std::string echoed;
        const bool  match = img_file.empty() && JsonStringField(got.body, "data", &echoed) && echoed == post_body;
        std::fprintf(stderr, "http data-match=%d echoed_len=%zu\n", match ? 1 : 0, echoed.size());
    }
    PrintMqttState(client, "after");
    return st.ok ? 0 : 2;
}
