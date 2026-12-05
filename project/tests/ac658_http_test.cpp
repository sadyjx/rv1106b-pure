#include "ac658_at.hpp"
#include "ac658_http.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_fails = 0;

void Expect(bool ok, const char* what)
{
    if (ok)
        return;
    std::fprintf(stderr, "FAIL %s\n", what);
    ++g_fails;
}

using namespace Rv1106::Ac658::V2;

class FakePort : public AtPort {
public:
    int                      clock = 0;
    std::string              rx;
    std::vector<std::string> writes;
    bool Write(const std::string& data, std::string*) override
    {
        writes.push_back(data);
        if (on_write)
            on_write(this, data);
        return true;
    }
    bool Poll(int wait_ms, std::string*) override
    {
        clock += wait_ms;
        return true;
    }
    std::string Pull() override
    {
        std::string out = rx;
        rx.clear();
        return out;
    }
    std::function<void(FakePort*, const std::string&)> on_write;
};

void TestParser()
{
    AtParser p;
    const std::string header = "+MHTTPURC: \"header\",0,200,11,HTTP/1.1 OK";
    p.Feed(header);
    HttpMsg msg;
    Expect(p.NextHttp(&msg) && msg.kind == "header" && msg.code == 200 && msg.data == "HTTP/1.1 OK",
           "header urc is taken by length");

    p.Feed("+MHTTPURC: \"content\",0,5,2,2,ab");
    Expect(p.NextHttp(&msg) && msg.kind == "content" && msg.content_len == 5 && msg.sum_len == 2 && msg.data == "ab",
           "first content piece");
    p.Feed("+MHTTPURC: \"content\",0,5,5,3,cde");
    Expect(p.NextHttp(&msg) && msg.data == "cde" && msg.sum_len == 5, "second content piece");

    p.Feed("+MHTTPURC: \"err\",1,656\r\n");
    Expect(p.NextHttp(&msg) && msg.kind == "err" && msg.id == 1 && msg.code == 656, "err urc");
}

void TestJsonAndUrl()
{
    std::string origin;
    std::string path;
    Expect(SplitHttpUrl("http://httpbin.org/get", &origin, &path) && origin == "http://httpbin.org" && path == "/get",
           "split url");
    std::string data;
    Expect(JsonStringField("{\"data\": \"a\\\"b\\\\c\"}", "data", &data) && data == "a\"b\\c", "json data field");
}

void TestGetDeletes()
{
    FakePort port;
    port.on_write = [](FakePort* self, const std::string& data) {
        if (data.find("AT+MHTTPCREATE=") == 0)
            self->rx += "+MHTTPCREATE: 2\r\n";
        else if (data.find("AT+MHTTPREQUEST=") == 0)
            self->rx += "OK\r\n+MHTTPURC: \"header\",2,200,4,HEAD+MHTTPURC: \"content\",2,3,3,3,xyz";
        else if (data.find("AT+MHTTPDEL=") == 0)
            self->rx += "OK\r\n";
    };
    AtClient client(port, [&]() { return port.clock; });
    HttpSession http(client);
    HttpResult  got;
    AtStatus    st = http.Get("http://httpbin.org/get", &got);
    Expect(st.ok && got.status == 200 && got.body == "xyz", "get joins the body");
    int dels = 0;
    for (const auto& w : port.writes) {
        if (w.find("AT+MHTTPDEL=2") == 0)
            ++dels;
    }
    Expect(dels == 1, "get deletes the instance");
}

void TestPostAndFailDel()
{
    FakePort port;
    port.on_write = [](FakePort* self, const std::string& data) {
        if (data.find("AT+MHTTPCREATE=") == 0)
            self->rx += "+MHTTPCREATE: 0\r\n";
        else if (data.find("AT+MHTTPCONTENT=") == 0)
            self->rx += ">\r";
        else if (data == "hi\"\\")
            self->rx += "OK\r\n";
        else if (data.find("AT+MHTTPREQUEST=") == 0)
            self->rx += "+CME ERROR: 653\r\n";
        else if (data.find("AT+MHTTPDEL=") == 0)
            self->rx += "OK\r\n";
    };
    AtClient client(port, [&]() { return port.clock; });
    HttpSession http(client);
    HttpResult  got;
    AtStatus    st = http.Post("http://httpbin.org/post", "hi\"\\", &got);
    Expect(!st.ok && got.cme == 653, "post cme is kept");
    bool saw_body = false;
    bool saw_del  = false;
    for (const auto& w : port.writes) {
        if (w == "hi\"\\")
            saw_body = true;
        if (w.find("AT+MHTTPDEL=0") == 0)
            saw_del = true;
    }
    Expect(saw_body && saw_del, "data mode body is raw and instance is deleted");
}

void TestPostChunked()
{
    FakePort port;
    int      hooks = 0;
    port.on_write = [](FakePort* self, const std::string& data) {
        if (data.find("AT+MHTTPCREATE=") == 0)
            self->rx += "+MHTTPCREATE: 1\r\n";
        else if (data.find("AT+MHTTPCONTENT=") == 0)
            self->rx += ">\r";
        else if (data.find("AT+MHTTPREQUEST=") == 0)
            self->rx += "OK\r\n+MHTTPURC: \"header\",1,200,2,OK+MHTTPURC: \"content\",1,1,1,1,Z";
        else if (data.find("AT+MHTTPDEL=") == 0)
            self->rx += "OK\r\n";
        else if (!data.empty() && data[0] == 'B')
            self->rx += "OK\r\n";
    };
    AtClient client(port, [&]() { return port.clock; });
    HttpSession http(client);
    HttpResult  got;
    HttpChunkOpts opts;
    opts.chunk      = 4096;
    opts.after_body = [&](int n, std::string*) {
        ++hooks;
        return n == 4096 || n == 904;
    };
    const std::string body(5000, 'B');
    AtStatus          st = http.PostChunked("http://host/up", body, &got, opts);
    Expect(st.ok && got.status == 200 && got.body == "Z", "chunked post completes");
    Expect(hooks == 2, "hook once per chunk");
    bool saw_more = false;
    bool saw_last = false;
    for (const auto& w : port.writes) {
        if (w.find("AT+MHTTPCONTENT=1,1,4096") == 0)
            saw_more = true;
        if (w.find("AT+MHTTPCONTENT=1,0,904") == 0)
            saw_last = true;
    }
    Expect(saw_more && saw_last, "eof=1 then eof=0");
}

// 会话销毁后迟到的 +MHTTPURC 不能调到它。用 -fsanitize=address 跑才看得出来。
void TestSessionUnhooks()
{
    FakePort port;
    AtClient at(port, [&] { return port.clock; });
    {
        HttpSession http(at);
    }
    port.rx = "+MHTTPURC: \"content\",0,3,3,3,abc";
    at.PumpWait(1);
    Expect(true, "late urc after the session is gone");
}

// 下载到一半模组复位：几秒内失败，不发 MHTTPTERM / MHTTPDEL，已收全的那片照常交给 sink。
void TestDownloadStopsOnModuleReboot()
{
    FakePort port;
    AtClient at(port, [&] { return port.clock; });
    int      terms = 0;
    int      dels  = 0;
    port.on_write = [&](FakePort* p, const std::string& d) {
        if (d.rfind("AT+MHTTPCREATE", 0) == 0) {
            p->rx += "\r\n+MHTTPCREATE: 0\r\n\r\nOK\r\n";
        } else if (d.rfind("AT+MHTTPCFG", 0) == 0) {
            p->rx += "\r\nOK\r\n";
        } else if (d.rfind("AT+MHTTPREQUEST", 0) == 0) {
            p->rx += "\r\nOK\r\n+MHTTPURC: \"header\",0,200,4,abcd";
            p->rx += "+MHTTPURC: \"content\",0,100,10,10,0123456789";
            p->rx += "+MHTTPURC: \"content\",0,100,20,80,012";
            p->rx += "\r\n+MATREADY\r\n\r\n+CPIN: READY\r\n";
        } else if (d.rfind("AT+MHTTPTERM", 0) == 0) {
            ++terms;
            p->rx += "\r\nOK\r\n";
        } else if (d.rfind("AT+MHTTPDEL", 0) == 0) {
            ++dels;
            p->rx += "\r\nOK\r\n";
        }
    };
    HttpSession      http(at);
    HttpResult       got;
    HttpDownloadOpts opts;
    std::string      body;
    opts.sink = [&](const std::string& d) {
        body += d;
        return true;
    };
    const int      t0 = port.clock;
    const AtStatus st = http.Download("http://example.com/f.bin", &got, opts);
    Expect(!st.ok && got.detail == "module rebooted", "download fails on module reboot");
    Expect(port.clock - t0 < 10000, "fails within seconds, not after the 30 s idle timeout");
    Expect(terms == 0 && dels == 0, "no MHTTPTERM or MHTTPDEL after the module rebooted");
    Expect(body == "0123456789", "the whole piece before the cut reaches the sink");
}

}  // namespace

int main()
{
    TestParser();
    TestJsonAndUrl();
    TestGetDeletes();
    TestPostAndFailDel();
    TestPostChunked();
    TestSessionUnhooks();
    TestDownloadStopsOnModuleReboot();
    if (g_fails) {
        std::fprintf(stderr, "%d failed\n", g_fails);
        return 1;
    }
    std::printf("ac658 http tests ok\n");
    return 0;
}
