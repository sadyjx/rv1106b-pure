#include "ac658_at.hpp"
#include "ac658_mqtt.hpp"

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

void TestPromptBytes()
{
    AtParser p;
    p.SetWantPrompt(false);
    p.Feed("+FOO: a>b\r\n");
    std::string line;
    Expect(!p.NextPrompt(), "prompt off ignores > inside a line");
    Expect(p.NextLine(&line) && line == "+FOO: a>b", "line kept intact");

    p.SetWantPrompt(true);
    p.Feed("+FOO: a>b\r\n");
    Expect(!p.NextPrompt(), "waiting still ignores > inside a line");
    Expect(p.NextLine(&line) && line == "+FOO: a>b", "line kept while waiting");
    p.Feed(">");
    Expect(p.NextPrompt(), "bare > is the prompt");
    p.Feed("> abcd");
    Expect(p.NextPrompt(), "space after > is swallowed");
    Expect(!p.NextLine(&line), "payload after prompt is not a line yet");
    p.Feed("\r\n");
    Expect(p.NextLine(&line) && line == "abcd", "space was not part of the following line");
    p.Feed("> \r\n");
    Expect(p.NextPrompt(), "space then newline is still the prompt");
    Expect(!p.NextLine(&line), "spaces after > do not become a line");
}

void TestLinesAndPublish()
{
    AtParser p;
    p.Feed("OK\r\n+CPIN: READY\r\n");
    std::string line;
    Expect(p.NextLine(&line) && line == "OK", "ok line");
    Expect(p.NextLine(&line) && CpinReady(line), "cpin ready");
    Expect(CeregRegistered("+CEREG: 0,1") && CeregRegistered("+CEREG: 0,5"), "cereg 1 and 5");
    Expect(!CeregRegistered("+CEREG: 0,2") && !CeregRegistered("+CEREG: 0,10"), "cereg searching or 10");
    Expect(MipcallHasIp("+MIPCALL: 1,1,\"10.0.0.8\""), "mipcall ip");
    Expect(!MipcallHasIp("+MIPCALL: 1,1"), "mipcall without ip");
    Expect(MqttStateUp("+MQTTSTATE: 2") && !MqttStateUp("+MQTTSTATE: 1") && !MqttStateUp("+MQTTSTATE: 20"),
           "mqttstate 2");

    std::string big(60, 'A');
    p.Feed("+MQTTURC: \"publish\",0,3,\"topic\",60,60," + big + "\r\n");
    PublishMsg msg;
    Expect(p.NextPublish(&msg) && msg.payload == big && msg.total_len == 60, "payload longer than 54");

    p.Feed("+MQTTURC: \"publish\",0,9,\"topic\",10,6,abcdef");
    Expect(!p.NextPublish(&msg), "first fragment waits");
    p.Feed("\r\n+MQTTURC: \"publish\",0,9,\"topic\",10,4,ghij\r\n");
    Expect(p.NextPublish(&msg) && msg.payload == "abcdefghij" && msg.mid == 9, "fragments joined");

    int state = -1;
    Expect(ParseConnUrc("+MQTTURC: \"conn\",0,3", &state) && state == 3, "conn 3");
    Expect(ParseConnUrc("+MQTTURC: \"conn\",0,5", &state) && state == 5, "conn 5");
    Expect(ParseConnUrc("+MQTTURC: \"conn\",0,255", &state) && state == 255, "conn 255");
    int code = 0;
    Expect(ParseSuback("+MQTTURC: \"suback\",0,1,0", &code) && code == 0, "suback 0");
    Expect(ParseSuback("+MQTTURC: \"suback\",0,1,128", &code) && code == 128, "suback 128");
    int rssi = 0;
    int ber  = 0;
    Expect(ParseCsq("+CSQ: 18,99", &rssi, &ber) && rssi == 18 && ber == 99, "csq");
    Expect(ParseCsq("+CSQ: 300,1", &rssi, &ber) && rssi == 255, "csq saturates");
}

void TestPublishResync()
{
    PublishMsg msg;
    const std::string pair = "+MQTTURC: \"publish\",0,0,\"t\",10,10,ABCDEFG\r\n\r\n"
                             "+MQTTURC: \"publish\",0,0,\"t\",10,10,HIJKLMNOPQ\r\n";
    AtParser p;
    p.Feed(pair);
    Expect(p.NextPublish(&msg) && msg.payload == "ABCDEFG", "short plen still emits");
    Expect(p.NextPublish(&msg) && msg.payload == "HIJKLMNOPQ", "next urc not swallowed");

    AtParser chunked;
    for (std::size_t i = 0; i < pair.size(); i += 7)
        chunked.Feed(pair.substr(i, 7));
    Expect(chunked.NextPublish(&msg) && msg.payload == "ABCDEFG", "chunked short emits");
    Expect(chunked.NextPublish(&msg) && msg.payload == "HIJKLMNOPQ", "chunked next urc");

    AtParser bad;
    bad.Feed("+MQTTURC: \"publish\",0,0,\"t\",26,BB,213,junk\r\n"
             "+MQTTURC: \"publish\",0,0,\"t\",4,4,WXYZ\r\n");
    Expect(bad.NextPublish(&msg) && msg.payload == "WXYZ", "bad header resyncs");
    Expect(!bad.NextPublish(&msg), "bad header does not invent a publish");

    AtParser bin;
    bin.Feed("+MQTTURC: \"publish\",0,0,\"t\",6,6,AB\r\n");
    Expect(!bin.NextPublish(&msg), "crlf at buffer end waits");
    bin.Feed("CD\r\n");
    Expect(bin.NextPublish(&msg) && msg.payload == "AB\r\nCD", "crlf inside payload kept");

    AtParser prompt;
    prompt.SetWantPrompt(true);
    prompt.Feed("+MQTTURC: \"publish\",0,0,\"t\",40,40,B,1,x\r\n\r\n> \r\n");
    Expect(prompt.NextPublish(&msg) && msg.payload.find('>') == std::string::npos, "prompt not swallowed");
    Expect(prompt.NextPrompt(), "prompt surfaced");

    AtParser torn;
    torn.SetWantPrompt(true);
    torn.Feed("+MQTTURC: \"publish\",0,0,\"test/ac658/stress/down,2556,B,351,1791887179711,xxxx\r\n"
              "\r\n> \r\n"
              "+MQTTURC: \"publish\",0,0,\"t\",8,8,B,352,yy\r\n");
    Expect(torn.NextPublish(&msg) && msg.payload.compare(0, 5, "B,351") == 0, "torn urc keeps bench seq");
    Expect(msg.payload.find('>') == std::string::npos, "torn payload stops before prompt");
    Expect(torn.NextPrompt(), "prompt after torn urc");
    Expect(torn.NextPublish(&msg) && msg.payload.compare(0, 5, "B,352") == 0, "next urc after torn");

    AtParser keyword;
    keyword.Feed("+MQQTTURC: \"publish\",0,0,\"test/ac658/stress/down\",256,256,B,786,1791888223966,xxxx\r\n");
    AtParser smashed;
    smashed.Feed("+MQTTURpubllish\",0,0,\"test/ac658/stress/down\",257,257,B,1643,1791911565047,xxxx\r\n");
    Expect(smashed.NextPublish(&msg) && msg.payload.compare(0, 6, "B,1643") == 0, "smashed MQTTUR header keeps bench seq");
    Expect(keyword.NextPublish(&msg) && msg.payload.compare(0, 5, "B,786") == 0, "damaged urc keyword keeps bench seq");
    Expect(!keyword.NextPublish(&msg), "damaged keyword does not double");

    AtParser ack;
    std::string ack_line;
    ack.Feed("+MQTTURC: \"publish\",0,0,\"t\",80,80,B,1,zz\r\n\r\n+MQTTPUB: 0,1,10\r\n\r\nOK\r\n");
    Expect(ack.NextPublish(&msg) && msg.payload.find("MQTTPUB") == std::string::npos, "ack not swallowed");
    Expect(ack.NextLine(&ack_line) && ack_line.find("+MQTTPUB:") != std::string::npos, "ack is a line");

    AtParser multi;
    multi.Feed("+MQTTURC: \"publish\",0,9,\"t\",10,6,abcdef");
    Expect(!multi.NextPublish(&msg), "multi first piece waits");
    multi.Feed("\r\n+MQTTURC: \"publish\",0,9,\"t\",10,4,gh\r\n\r\n"
               "+MQTTURC: \"publish\",0,9,\"t\",3,3,XYZ\r\n");
    Expect(multi.NextPublish(&msg) && msg.payload == "abcdefgh" && msg.mid == 9, "short last piece joins");
    Expect(multi.NextPublish(&msg) && msg.payload == "XYZ", "message after short join");

    AtParser loose;
    loose.Feed("+MQTTURC: \"publi0,0,,\"topic\",256,12,B,393,1791\r\n"
               "+MQTTURC: \"publish\",0,0,\"t\",7,7,B,394,1\r\n");
    Expect(loose.NextPublish(&msg) && msg.payload == "B,393,1791", "damaged publish keyword still yields seq");
    Expect(loose.NextPublish(&msg) && msg.payload == "B,394,1", "message after damaged header");

    AtParser mismatch;
    mismatch.Feed("+MQTTURC: \"publish\",0,0,\"t\",100,4,AAAA\r\n"
                  "+MQTTURC: \"publish\",0,0,\"t\",4,4,BBBB\r\n");
    Expect(mismatch.NextPublish(&msg) && msg.payload == "AAAA", "total mismatch flushes partial");
    Expect(mismatch.NextPublish(&msg) && msg.payload == "BBBB", "next total starts clean");
}

MqttBringUp TestCfg()
{
    MqttBringUp cfg;
    cfg.host          = "10.0.0.1";
    cfg.port          = 1883;
    cfg.client_id     = "cid";
    cfg.user          = "user";
    cfg.passwd        = "secret";
    cfg.down_topic    = "down/topic";
    cfg.up_topic      = "up/topic";
    return cfg;
}

void ReplyFor(FakePort* port, const std::string& data)
{
    if (data.find("AT+CPIN?") == 0)
        port->rx += "+CPIN: READY\r\n";
    else if (data.find("AT+CEREG?") == 0)
        port->rx += "+CEREG: 0,1\r\n";
    else if (data.find("AT+CGDCONT=") == 0)
        port->rx += "OK\r\n";
    else if (data.find("AT+MIPCALL?") == 0)
        port->rx += "OK\r\n";
    else if (data.find("AT+MIPCALL=") == 0)
        port->rx += "+MIPCALL: 1,1,\"10.1.2.3\"\r\n";
    else if (data.find("AT+MQTTCFG=") == 0)
        port->rx += "OK\r\n";
    else if (data.find("AT+MQTTCONN=") == 0)
        port->rx += "OK\r\n+MQTTURC: \"conn\",0,0\r\n";
    else if (data.find("AT+MQTTSTATE=") == 0) {
        bool saw_conn = false;
        for (const auto& w : port->writes) {
            if (w.find("AT+MQTTCONN=") == 0)
                saw_conn = true;
        }
        port->rx += saw_conn ? "+MQTTSTATE: 2\r\n" : "+MQTTSTATE: 1\r\n";
    }
    else if (data.find("AT+MQTTDISC=") == 0)
        port->rx += "OK\r\n";
    else if (data.find("AT+MQTTSUB=") == 0)
        port->rx += "+MQTTURC: \"suback\",0,4,0\r\n";
    else if (data.find("AT+MQTTPUB=") == 0)
        port->rx += ">\r";
    else if (data.find("AT+") != 0)
        port->rx += "+MQTTPUB: 0,8,4\r\nOK\r\n";
}

void TestBringUpAndPub()
{
    FakePort port;
    port.on_write = ReplyFor;
    AtClient client(port, [&]() { return port.clock; });
    MqttSession session(client);
    AtStatus st = session.BringUp(TestCfg());
    Expect(st.ok, "bring-up ok");
    Expect(session.connected() && session.subscribed() && !session.rejected(), "up and subscribed");
    int conn_writes = 0;
    int sub_writes  = 0;
    int cfg_writes  = 0;
    bool saw_cgd    = false;
    for (const auto& w : port.writes) {
        if (w.find("AT+MQTTCONN=") == 0) {
            ++conn_writes;
            Expect(w.find("secret") != std::string::npos, "connect carries the runtime password");
            Expect(w.back() == '\r' && w.find("\n") == std::string::npos, "connect ends with CR only");
        }
        if (w.find("AT+MQTTSUB=") == 0)
            ++sub_writes;
        if (w.find("AT+MQTTCFG=") == 0)
            ++cfg_writes;
        if (w.find("AT+CGDCONT=") == 0)
            saw_cgd = true;
    }
    Expect(conn_writes == 1 && sub_writes == 1 && cfg_writes == 0 && !saw_cgd, "default boot skips CFG and CGDCONT");

    st = session.Publish("up/topic", "abcd", 0);
    Expect(st.ok, "data-mode publish");
    Expect(port.writes[port.writes.size() - 2].find("AT+MQTTPUB=0,\"up/topic\",0,0,0,4\r") == 0,
           "publish omits the quoted message");
    Expect(port.writes.back() == "abcd", "raw payload after prompt");

    const int before = port.clock;
    st               = session.Publish("up/topic", "abcd", 0);
    Expect(st.ok, "second publish");
    Expect(port.clock - before >= 300, "300ms between publishes");
}

void TestPubCmeFailsFast()
{
    {
        FakePort port;
        port.on_write = [](FakePort* self, const std::string& data) {
            if (data.find("AT+MQTTPUB=") == 0) {
                self->rx += ">\r";
                return;
            }
            if (data.find("AT+") != 0) {
                self->rx += "+CME ERROR: 605\r\nOK\r\n+MQTTURC: \"conn\",0,2\r\n";
                return;
            }
            ReplyFor(self, data);
        };
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "up before cme 605");
        const int t0 = port.clock;
        AtStatus  st = session.Publish("up/topic", "abcd", 0);
        Expect(!st.ok && st.detail.find("605") != std::string::npos, "605 is the publish result");
        Expect(st.detail.find("conn state 2") != std::string::npos, "conn 2 is reported with 605");
        Expect(st.detail.find("no +MQTTPUB") == std::string::npos, "605 is not rewritten as a missing ack");
        Expect(port.clock - t0 < 800, "605 does not sit out the ack timeout");
        Expect(!session.connected(), "conn 2 drops the session");
        Expect(port.writes.back() == "abcd", "payload was sent after the prompt");
    }
    {
        FakePort port;
        port.on_write = [](FakePort* self, const std::string& data) {
            if (data.find("AT+MQTTPUB=") == 0) {
                self->rx += "+CME ERROR: 601\r\n";
                return;
            }
            ReplyFor(self, data);
        };
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "up before cme 601");
        const int t0    = port.clock;
        const int writes = static_cast<int>(port.writes.size());
        AtStatus  st    = session.Publish("up/topic", "abcd", 0);
        Expect(!st.ok && st.detail.find("601") != std::string::npos, "601 instead of prompt");
        Expect(st.detail.find("no > prompt") == std::string::npos, "601 is not a missing prompt");
        Expect(port.clock - t0 < 800, "601 does not sit out the prompt timeout");
        bool payload = false;
        for (std::size_t i = static_cast<std::size_t>(writes); i < port.writes.size(); ++i) {
            if (port.writes[i] == "abcd")
                payload = true;
        }
        Expect(!payload, "no payload when data mode was refused");
    }
}

void TestExplicitCfg()
{
    FakePort port;
    port.on_write = ReplyFor;
    AtClient client(port, [&]() { return port.clock; });
    MqttSession session(client);
    MqttBringUp cfg = TestCfg();
    cfg.apn           = "internet";
    cfg.keepalive_s   = 120;
    cfg.clean_session = 0;
    Expect(session.BringUp(cfg).ok, "bring-up with explicit cfg");
    bool saw_cgd = false;
    bool saw_ka  = false;
    bool saw_cl  = false;
    bool bad_key = false;
    for (const auto& w : port.writes) {
        if (w.find("AT+CGDCONT=1,\"IP\",\"internet\"") == 0)
            saw_cgd = true;
        if (w.find("AT+MQTTCFG=\"keepalive\",0,120\r") == 0)
            saw_ka = true;
        if (w.find("AT+MQTTCFG=\"clean\",0,0\r") == 0)
            saw_cl = true;
        if (w.find("keepalive_time") != std::string::npos || w.find("clean_session") != std::string::npos)
            bad_key = true;
        if (w.find("\"encoding\"") != std::string::npos || w.find("\"reconn\"") != std::string::npos)
            bad_key = true;
    }
    Expect(saw_cgd && saw_ka && saw_cl && !bad_key, "explicit APN and MQTTCFG keys");
}

int CountCmd(const FakePort& port, const char* prefix, int from)
{
    int n = 0;
    for (std::size_t i = static_cast<std::size_t>(from); i < port.writes.size(); ++i) {
        if (port.writes[i].find(prefix) == 0)
            ++n;
    }
    return n;
}

void TestReconnect()
{
    MqttAccount cfg = TestCfg();
    auto up = [&](FakePort& port) {
        port.on_write = ReplyFor;
        return port.clock;
    };
    {
        FakePort port;
        up(port);
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "up before wait states");
        const int base = static_cast<int>(port.writes.size());
        port.rx += "+MQTTURC: \"conn\",0,1\r\n";
        session.Tick();
        Expect(CountCmd(port, "AT+MQTTDISC=", base) == 0 && CountCmd(port, "AT+MQTTSUB=", base) == 0,
               "state 1 does not disconnect or resubscribe yet");
        port.rx += "+MQTTURC: \"conn\",0,0\r\n";
        session.Tick();
        Expect(CountCmd(port, "AT+MQTTSUB=", base) == 1 && CountCmd(port, "AT+MQTTDISC=", base) == 0,
               "state 1 then 0 resubscribes");
    }
    for (int state : {5, 6}) {
        FakePort port;
        port.on_write = ReplyFor;
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "up before 5/6");
        const int base = static_cast<int>(port.writes.size());
        port.rx += "+MQTTURC: \"conn\",0," + std::to_string(state) + "\r\n+MQTTURC: \"conn\",0,0\r\n";
        session.Tick();
        Expect(CountCmd(port, "AT+MQTTSUB=", base) == 1 && CountCmd(port, "AT+MQTTDISC=", base) == 0,
               "state 5 or 6 then 0 only resubscribes");
    }
    for (int state : {2, 4}) {
        FakePort port;
        port.on_write = ReplyFor;
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "up before active reconnect");
        const int base = static_cast<int>(port.writes.size());
        port.rx += "+MQTTURC: \"conn\",0," + std::to_string(state) + "\r\n";
        session.Tick();
        Expect(CountCmd(port, "AT+MQTTDISC=", base) == 1, "state 2 or 4 sends MQTTDISC");
        Expect(CountCmd(port, "AT+MIPCALL=", base) == 1, "reconnect checks MIPCALL");
        Expect(CountCmd(port, "AT+MQTTCONN=", base) == 1, "reconnect sends MQTTCONN");
        Expect(CountCmd(port, "AT+MQTTSUB=", base) == 1, "reconnect subscribes again");
        Expect(CountCmd(port, "AT+MQTTCFG=", base) == 0, "reconnect skips MQTTCFG when unset");
        Expect(CountCmd(port, "AT+CGDCONT=", base) == 0, "reconnect does not repeat CGDCONT");
    }
    {
        FakePort port;
        port.on_write = ReplyFor;
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        MqttBringUp cfg = TestCfg();
        cfg.apn           = "internet";
        cfg.keepalive_s   = 60;
        cfg.clean_session = 1;
        Expect(session.BringUp(cfg).ok, "up before configured reconnect");
        const int base = static_cast<int>(port.writes.size());
        port.rx += "+MQTTURC: \"conn\",0,4\r\n";
        session.Tick();
        Expect(CountCmd(port, "AT+CGDCONT=", base) == 0, "active reconnect skips CGDCONT");
        Expect(CountCmd(port, "AT+MQTTCFG=\"keepalive\",0,60\r", base) == 1, "reconnect sends keepalive");
        Expect(CountCmd(port, "AT+MQTTCFG=\"clean\",0,1\r", base) == 1, "reconnect sends clean");
        bool bad_key = false;
        for (std::size_t i = static_cast<std::size_t>(base); i < port.writes.size(); ++i) {
            const std::string& w = port.writes[i];
            if (w.find("\"encoding\"") != std::string::npos || w.find("\"reconn\"") != std::string::npos ||
                w.find("keepalive_time") != std::string::npos)
                bad_key = true;
        }
        Expect(!bad_key, "reconnect does not send encoding or reconn");
    }
    {
        FakePort port;
        port.on_write = [&](FakePort* self, const std::string& data) {
            if (data.find("AT+MQTTDISC=") == 0)
                return;
            ReplyFor(self, data);
        };
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        MqttBringUp cfg      = TestCfg();
        cfg.disc_timeout_ms  = 0;
        Expect(session.BringUp(cfg).ok, "up before disc timeout");
        const int base = static_cast<int>(port.writes.size());
        port.rx += "+MQTTURC: \"conn\",0,2\r\n";
        session.Tick();
        Expect(CountCmd(port, "AT+MQTTDISC=", base) == 1 && CountCmd(port, "AT+MIPCALL=", base) == 1,
               "MQTTDISC timeout still continues from MIPCALL");
    }
    {
        FakePort port;
        port.on_write = ReplyFor;
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "up before 90s");
        const int base  = static_cast<int>(port.writes.size());
        const int start = port.clock;
        port.rx += "+MQTTURC: \"conn\",0,1\r\n";
        bool saw = false;
        for (int i = 0; i < 6000 && !saw; ++i) {
            session.Tick();
            saw = CountCmd(port, "AT+MQTTDISC=", base) > 0;
        }
        Expect(saw && port.clock - start >= 90000, "90s in state 1 triggers MQTTDISC");
    }
    for (int state : {255}) {
        FakePort port;
        port.on_write = ReplyFor;
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "up before 255");
        const int base = static_cast<int>(port.writes.size());
        port.rx += "+MQTTURC: \"conn\",0," + std::to_string(state) + "\r\n";
        session.Tick();
        Expect(CountCmd(port, "AT+MQTTDISC=", base) == 0 && CountCmd(port, "AT+MQTTSUB=", base) == 0,
               "state 255 waits");
        port.rx += "+MQTTURC: \"conn\",0,0\r\n";
        session.Tick();
        Expect(CountCmd(port, "AT+MQTTSUB=", base) == 1 && CountCmd(port, "AT+MQTTDISC=", base) == 0,
               "state 255 then 0 resubscribes");
    }
    {
        FakePort port;
        port.on_write = ReplyFor;
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "up before 255 timeout");
        const int base  = static_cast<int>(port.writes.size());
        const int start = port.clock;
        port.rx += "+MQTTURC: \"conn\",0,255\r\n";
        bool saw = false;
        for (int i = 0; i < 6000 && !saw; ++i) {
            session.Tick();
            saw = CountCmd(port, "AT+MQTTDISC=", base) > 0;
        }
        Expect(saw && port.clock - start >= 90000, "90s in state 255 triggers MQTTDISC");
    }
    for (int state : {7, 254}) {
        FakePort port;
        port.on_write = ReplyFor;
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "up before ignored conn state");
        const int base  = static_cast<int>(port.writes.size());
        const int start = port.clock;
        port.rx += "+MQTTURC: \"conn\",0," + std::to_string(state) + "\r\n";
        for (int i = 0; i < 6000 && port.clock - start < 90000; ++i)
            session.Tick();
        Expect(port.clock - start >= 90000 && CountCmd(port, "AT+MQTTDISC=", base) == 0 &&
                   CountCmd(port, "AT+MQTTSUB=", base) == 0,
               "conn 7-254 does not reconnect");
    }
    {
        FakePort port;
        port.on_write = ReplyFor;
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "up before 2 then 0");
        const int base = static_cast<int>(port.writes.size());
        port.rx += "+MQTTURC: \"conn\",0,2\r\n+MQTTURC: \"conn\",0,0\r\n";
        session.Tick();
        Expect(CountCmd(port, "AT+MQTTDISC=", base) == 0 && CountCmd(port, "AT+MQTTSUB=", base) == 1,
               "2 then 0 only resubscribes");
    }
    {
        FakePort port;
        port.on_write = ReplyFor;
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "up before 0 then 2");
        const int base = static_cast<int>(port.writes.size());
        port.rx += "+MQTTURC: \"conn\",0,0\r\n+MQTTURC: \"conn\",0,2\r\n";
        session.Tick();
        Expect(CountCmd(port, "AT+MQTTDISC=", base) == 1 && CountCmd(port, "AT+MQTTCONN=", base) == 1 &&
                   CountCmd(port, "AT+MQTTSUB=", base) == 1,
               "0 then 2 reconnects");
    }
    auto run_states = [](FakePort* self, const std::string& data, bool* flip, const std::vector<int>& script, int* n) {
        if (*flip && data.find("AT+MQTTSTATE=") == 0) {
            const int v = *n < static_cast<int>(script.size()) ? script[(*n)++] : 2;
            self->rx += "+MQTTSTATE: " + std::to_string(v) + "\r\n";
            return;
        }
        ReplyFor(self, data);
    };
    {
        FakePort port;
        bool     flip = false;
        int      n    = 0;
        const std::vector<int> script = {3, 2};
        port.on_write = [&](FakePort* self, const std::string& data) { run_states(self, data, &flip, script, &n); };
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "up before one mqttstate 3");
        flip = true;
        const int base = static_cast<int>(port.writes.size());
        for (int i = 0; i < 2500 && CountCmd(port, "AT+MQTTSTATE=", base) < 2; ++i)
            session.Tick();
        Expect(CountCmd(port, "AT+MQTTSTATE=", base) >= 2 && CountCmd(port, "AT+MQTTDISC=", base) == 0,
               "one MQTTSTATE 3 does not reconnect");
    }
    {
        FakePort port;
        bool     flip = false;
        int      n    = 0;
        const std::vector<int> script = {3, 3, 2};
        port.on_write = [&](FakePort* self, const std::string& data) { run_states(self, data, &flip, script, &n); };
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "up before two mqttstate 3");
        flip = true;
        const int base = static_cast<int>(port.writes.size());
        bool      saw_single = false;
        bool      saw_disc   = false;
        for (int i = 0; i < 4000 && !saw_disc; ++i) {
            session.Tick();
            const int queries = CountCmd(port, "AT+MQTTSTATE=", base);
            const int disc    = CountCmd(port, "AT+MQTTDISC=", base);
            if (queries >= 1 && disc == 0)
                saw_single = true;
            if (disc > 0)
                saw_disc = true;
        }
        Expect(saw_single && saw_disc && CountCmd(port, "AT+MQTTSUB=", base) == 1,
               "two MQTTSTATE 3 replies reconnect");
    }
    {
        FakePort port;
        bool     flip = false;
        int      n    = 0;
        const std::vector<int> script = {3, 2, 3, 2};
        port.on_write = [&](FakePort* self, const std::string& data) { run_states(self, data, &flip, script, &n); };
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "up before broken mqttstate 3 run");
        flip = true;
        const int base = static_cast<int>(port.writes.size());
        int       disc_at_three = -1;
        for (int i = 0; i < 5000 && CountCmd(port, "AT+MQTTSTATE=", base) < 4; ++i) {
            session.Tick();
            const int queries = CountCmd(port, "AT+MQTTSTATE=", base);
            if (queries >= 3 && disc_at_three < 0)
                disc_at_three = CountCmd(port, "AT+MQTTDISC=", base);
        }
        Expect(disc_at_three == 0 && CountCmd(port, "AT+MQTTDISC=", base) == 0,
               "3 then non-3 then 3 does not reconnect");
    }
    {
        FakePort port;
        port.on_write = ReplyFor;
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "up before reject");
        const int base = static_cast<int>(port.writes.size());
        port.rx += "+MQTTURC: \"conn\",0,3\r\n";
        for (int i = 0; i < 20; ++i)
            session.Tick();
        Expect(session.rejected() && CountCmd(port, "AT+MQTTDISC=", base) == 0 &&
                   CountCmd(port, "AT+MQTTCONN=", base) == 0,
               "state 3 does not reconnect");
    }
    (void)cfg;
}

void TestShortPieceDoesNotSwallowNextBenchSeq()
{
    auto payload = [](int seq, int n) {
        std::string s = "B," + std::to_string(seq) + ",1791943885893,";
        if (static_cast<int>(s.size()) > n)
            s.resize(static_cast<std::size_t>(n));
        else
            s.append(static_cast<std::size_t>(n - static_cast<int>(s.size())), 'x');
        return s;
    };
    auto urc = [&](int seq, int total, int plen) {
        return "+MQTTURC: \"publish\",0,0,\"t\"," + std::to_string(total) + "," + std::to_string(plen) + "," +
               payload(seq, plen) + "\r\n";
    };
    const std::string torn =
        "MQTTTURC: \"publish\",0,0,\"t\",256,108," + std::string(108, 'x') + "\r\n";
    AtParser p;
    p.Feed(urc(222, 256, 148) + torn + "\r\n" + urc(223, 256, 256) + "\r\n" + urc(224, 256, 256));
    PublishMsg msg;
    Expect(p.NextPublish(&msg) && msg.payload.compare(0, 6, "B,222,") == 0, "short piece still yields its own seq");
    Expect(p.NextPublish(&msg) && msg.payload.compare(0, 6, "B,223,") == 0, "next bench seq is not joined onto the short piece");
    Expect(p.NextPublish(&msg) && msg.payload.compare(0, 6, "B,224,") == 0, "following seq stays separate");

    auto exact = [](const std::string& body, int total, int plen) {
        return "+MQTTURC: \"publish\",0,0,\"t\"," + std::to_string(total) + "," + std::to_string(plen) + "," + body +
               "\r\n";
    };
    const std::string bad = "B,,952,1791944542899,xxxx";
    AtParser comma;
    comma.Feed(exact(bad, 256, static_cast<int>(bad.size())) + "\r\n" + urc(953, 256, 256));
    Expect(comma.NextPublish(&msg) && msg.payload.compare(0, 6, "B,,952") == 0, "extra comma stays on its own piece");
    Expect(comma.NextPublish(&msg) && msg.payload.compare(0, 6, "B,953,") == 0,
           "next seq is not joined onto the extra-comma piece");
}

void TestConnStateWithoutUrc()
{
    FakePort port;
    port.on_write = [](FakePort* self, const std::string& data) {
        if (data.find("AT+MQTTCONN=") == 0)
            return;
        if (data.find("AT+MQTTSTATE=") == 0) {
            self->rx += "+MQTTSTATE: 2\r\n";
            return;
        }
        ReplyFor(self, data);
    };
    AtClient client(port, [&]() { return port.clock; });
    MqttSession session(client);
    AtStatus st = session.Connect(TestCfg(), 1000);
    Expect(st.ok && session.connected(), "mqttstate 2 counts as connected when the conn urc is missed");
    Expect(CountCmd(port, "AT+MQTTSTATE=", 0) == 1, "one state query after the urc wait");
}

void TestConn3And5()
{
    FakePort port;
    int      conn_n = 0;
    port.on_write   = [&](FakePort* self, const std::string& data) {
        if (data.find("AT+MQTTCONN=") != 0)
            return;
        ++conn_n;
        if (conn_n == 1)
            self->rx += "+MQTTURC: \"conn\",0,3\r\n";
    };
    AtClient client(port, [&]() { return port.clock; });
    MqttSession session(client);
    MqttAccount cfg = TestCfg();
    AtStatus st = session.Connect(cfg);
    Expect(!st.ok && session.rejected(), "conn 3 rejects");
    Expect(st.detail.find("3") != std::string::npos, "conn 3 detail");
    const int writes_after = static_cast<int>(port.writes.size());
    st = session.Connect(cfg);
    Expect(!st.ok && static_cast<int>(port.writes.size()) == writes_after, "conn 3 does not retry");

    FakePort port5;
    int      n5 = 0;
    port5.on_write = [&](FakePort* self, const std::string& data) {
        if (data.find("AT+MQTTCONN=") != 0)
            return;
        ++n5;
        if (n5 == 1)
            self->rx += "+MQTTURC: \"conn\",0,5\r\n";
        else
            self->rx += "+MQTTURC: \"conn\",0,0\r\n";
    };
    AtClient client5(port5, [&]() { return port5.clock; });
    MqttSession session5(client5);
    st = session5.Connect(cfg);
    Expect(!st.ok && !session5.rejected() && st.detail.find("5") != std::string::npos, "conn 5 is ping timeout");
    st = session5.Connect(cfg);
    Expect(st.ok && session5.connected() && !session5.rejected(), "conn 5 may connect again");
}

void TestRetryAndResub()
{
    FakePort port;
    int      cpin_n = 0;
    port.on_write   = [&](FakePort* self, const std::string& data) {
        if (data.find("AT+CPIN?") == 0) {
            ++cpin_n;
            if (cpin_n < 3)
                self->rx += "+CME ERROR: 10\r\n";
            else
                self->rx += "+CPIN: READY\r\n";
            return;
        }
        ReplyFor(self, data);
    };
    AtClient client(port, [&]() { return port.clock; });
    MqttSession session(client);
    AtStatus st = session.BringUp(TestCfg());
    Expect(st.ok && cpin_n == 3, "cpin retries then succeeds");

    port.rx += "+MQTTURC: \"conn\",0,4\r\n+MQTTURC: \"conn\",0,0\r\n";
    const int subs_before = static_cast<int>(port.writes.size());
    session.Tick();
    int subs = 0;
    for (std::size_t i = static_cast<std::size_t>(subs_before); i < port.writes.size(); ++i) {
        if (port.writes[i].find("AT+MQTTSUB=") == 0)
            ++subs;
    }
    Expect(subs == 1 && session.subscribed() && CountCmd(port, "AT+MQTTDISC=", subs_before) == 0,
           "state 4 then 0 only resubscribes");
}

void TestMipcallAlreadyUp()
{
    FakePort port;
    port.on_write = [](FakePort* self, const std::string& data) {
        if (data.find("AT+MIPCALL?") == 0)
            self->rx += "+MIPCALL: 1,1,\"10.9.9.9\"\r\n";
        else if (data.find("AT+MIPCALL=") == 0)
            self->rx += "+CME ERROR: 50\r\n";
        else
            ReplyFor(self, data);
    };
    AtClient client(port, [&]() { return port.clock; });
    MqttSession session(client);
    Expect(session.BringUp(TestCfg()).ok, "already-up PDP still brings MQTT up");
    int dials   = 0;
    int queries = 0;
    for (const auto& w : port.writes) {
        if (w.find("AT+MIPCALL?") == 0)
            ++queries;
        else if (w.find("AT+MIPCALL=") == 0)
            ++dials;
    }
    Expect(dials == 0 && queries == 1, "existing IP skips the dial");
}

void TestMipcallQueryFallback()
{
    FakePort port;
    int      queries = 0;
    port.on_write    = [&](FakePort* self, const std::string& data) {
        if (data.find("AT+MIPCALL?") == 0) {
            ++queries;
            if (queries == 1)
                self->rx += "OK\r\n";
            else
                self->rx += "+MIPCALL: 1,1,\"10.9.9.9\"\r\n";
            return;
        }
        if (data.find("AT+MIPCALL=") == 0) {
            self->rx += "+CME ERROR: 50\r\n";
            return;
        }
        ReplyFor(self, data);
    };
    AtClient client(port, [&]() { return port.clock; });
    MqttSession session(client);
    Expect(session.BringUp(TestCfg()).ok, "later query sees IP and skips the dial");
    int dials = 0;
    for (const auto& w : port.writes) {
        if (w.find("AT+MIPCALL=") == 0)
            ++dials;
    }
    Expect(dials == 0 && queries == 2, "second query sees IP and skips the dial");
}

void TestMipcallDialThenQuery()
{
    FakePort port;
    int      queries = 0;
    port.on_write    = [&](FakePort* self, const std::string& data) {
        if (data.find("AT+MIPCALL?") == 0) {
            ++queries;
            if (queries < 4)
                self->rx += "OK\r\n";
            else
                self->rx += "+MIPCALL: 1,1,\"10.9.9.9\"\r\n";
            return;
        }
        if (data.find("AT+MIPCALL=") == 0) {
            self->rx += "+CME ERROR: 50\r\n";
            return;
        }
        ReplyFor(self, data);
    };
    AtClient client(port, [&]() { return port.clock; });
    MqttSession session(client);
    Expect(session.BringUp(TestCfg()).ok, "CME 50 dial still falls back to a later query");
    int dials = 0;
    for (const auto& w : port.writes) {
        if (w.find("AT+MIPCALL=") == 0)
            ++dials;
    }
    Expect(dials == 3 && queries == 4, "three empty queries, three CME 50 dials, then IP");
}

void TestReuseAndFresh()
{
    {
        FakePort port;
        port.on_write = [](FakePort* self, const std::string& data) {
            if (data.find("AT+MQTTSTATE=") == 0)
                self->rx += "+MQTTSTATE: 2\r\n";
            else
                ReplyFor(self, data);
        };
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "state 2 reuses the link");
        Expect(CountCmd(port, "AT+MQTTCONN=", 0) == 0 && CountCmd(port, "AT+MQTTDISC=", 0) == 0 &&
                   CountCmd(port, "AT+MQTTSUB=", 0) == 1,
               "state 2 skips CONN and still subscribes");
    }
    for (int cme : {607, 604}) {
        FakePort port;
        int      conn_n = 0;
        port.on_write   = [&](FakePort* self, const std::string& data) {
            if (data.find("AT+MQTTCONN=") == 0) {
                ++conn_n;
                if (conn_n == 1)
                    self->rx += "+CME ERROR: " + std::to_string(cme) + "\r\n";
                else
                    ReplyFor(self, data);
                return;
            }
            ReplyFor(self, data);
        };
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        Expect(session.BringUp(TestCfg()).ok, "busy connect disconnects once and connects");
        Expect(conn_n == 2 && CountCmd(port, "AT+MQTTDISC=", 0) == 2 && CountCmd(port, "AT+MQTTSUB=", 0) == 1,
               "607 or 604 does one DISC+CONN retry");
    }
    {
        FakePort port;
        port.on_write = [](FakePort* self, const std::string& data) {
            if (data.find("AT+MQTTSTATE=") == 0)
                self->rx += "+MQTTSTATE: 2\r\n";
            else
                ReplyFor(self, data);
        };
        AtClient client(port, [&]() { return port.clock; });
        MqttSession session(client);
        MqttBringUp cfg = TestCfg();
        cfg.fresh       = true;
        Expect(session.BringUp(cfg).ok, "fresh connect despite state 2");
        Expect(CountCmd(port, "AT+MQTTDISC=", 0) == 1 && CountCmd(port, "AT+MQTTCONN=", 0) == 1 &&
                   CountCmd(port, "AT+MQTTSUB=", 0) == 1,
               "mqtt-fresh forces DISC then CONN");
    }
}

void TestRecoverOnce()
{
    FakePort port;
    port.on_write = ReplyFor;
    AtClient client(port, [&]() { return port.clock; });
    MqttSession session(client);
    Expect(session.BringUp(TestCfg()).ok, "up before recover");
    const int base = static_cast<int>(port.writes.size());
    AtStatus  st   = session.Recover();
    Expect(st.ok && session.connected() && session.subscribed(), "recover brings the session back");
    Expect(CountCmd(port, "AT+MQTTDISC=", base) == 1, "recover sends one MQTTDISC");
    Expect(CountCmd(port, "AT+MQTTCONN=", base) == 1, "recover sends one MQTTCONN");
    Expect(CountCmd(port, "AT+MQTTSUB=", base) == 1, "recover sends one MQTTSUB");
}

void TestCsqNotBlocking()
{
    FakePort port;
    port.on_write = ReplyFor;
    AtClient client(port, [&]() { return port.clock; });
    MqttSession session(client);
    Expect(session.BringUp(TestCfg()).ok, "bring-up before csq");
    const int start = port.clock;
    bool      saw   = false;
    for (int i = 0; i < 800 && !saw; ++i) {
        session.Tick();
        if (!port.writes.empty() && port.writes.back().find("AT+CSQ") == 0)
            saw = true;
    }
    Expect(saw && port.clock - start >= 10000, "csq after 10s");
}

// 模组在发一条正文的半路复位：后面的 +MATREADY、OK 不能永远被这半条吞掉。
void TestTruncatedHttpDropped()
{
    AtParser p;
    p.Feed("+MHTTPURC: \"content\",0,100,10,80,abc\r\n+MATREADY\r\n\r\nOK\r\n");
    std::string line;
    Expect(p.HttpPending() && !p.NextLine(&line), "truncated content urc holds back the lines after it");
    p.DropPendingHttp();
    Expect(!p.HttpPending(), "drop clears the pending urc");
    bool ready = false;
    bool ok    = false;
    while (p.NextLine(&line)) {
        ready = ready || line == "+MATREADY";
        ok    = ok || line == "OK";
    }
    Expect(ready && ok, "lines after the dropped urc come out");
}

void TestClientDropsStuckHttp()
{
    FakePort port;
    AtClient at(port, [&] { return port.clock; });
    port.rx = "+MHTTPURC: \"content\",0,100,10,80,abc\r\n+MATREADY\r\n";
    at.PumpWait(10);
    Expect(at.MatReadyCount() == 0, "matready is held behind the truncated urc");
    for (int i = 0; i < 100 && at.MatReadyCount() == 0; ++i)
        at.PumpWait(50);
    Expect(at.MatReadyCount() == 1, "2 s with no new bytes drops the truncated urc");
    Expect(port.clock < 2600, "dropped soon after 2 s");
}

// 正常下载时每次拉到的末尾几乎总是半条，只要字节还在来就不能丢。
void TestClientKeepsSlowHttp()
{
    FakePort port;
    AtClient at(port, [&] { return port.clock; });
    std::string got;
    at.OnHttp([&](const HttpMsg& m) { got += m.data; });
    port.rx = "+MHTTPURC: \"content\",0,60,60,60,";
    at.PumpWait(10);
    for (int i = 0; i < 6; ++i) {
        port.rx = std::string(10, static_cast<char>('a' + i));
        at.PumpWait(1500);
    }
    Expect(got.size() == 60, "a slow but moving urc is kept whole");
}

void TestResetParser()
{
    FakePort port;
    AtClient at(port, [&] { return port.clock; });
    port.rx = "+MHTTPURC: \"content\",0,100,10,80,abc";
    at.PumpWait(1);
    at.ResetParser();
    port.rx           = "\r\nOK\r\n";
    const AtStatus st = at.WaitLine(100, [](const std::string& l) { return l == "OK"; });
    Expect(st.ok, "after ResetParser the next reply is seen");
}

}  // namespace

int main()
{
    TestPromptBytes();
    TestLinesAndPublish();
    TestPublishResync();
    TestExplicitCfg();
    TestBringUpAndPub();
    TestPubCmeFailsFast();
    TestReconnect();
    TestRecoverOnce();
    TestShortPieceDoesNotSwallowNextBenchSeq();
    TestConnStateWithoutUrc();
    TestConn3And5();
    TestRetryAndResub();
    TestMipcallAlreadyUp();
    TestMipcallQueryFallback();
    TestMipcallDialThenQuery();
    TestReuseAndFresh();
    TestCsqNotBlocking();
    TestTruncatedHttpDropped();
    TestClientDropsStuckHttp();
    TestClientKeepsSlowHttp();
    TestResetParser();
    if (g_fails) {
        std::fprintf(stderr, "%d failed\n", g_fails);
        return 1;
    }
    std::printf("ac658 at tests ok\n");
    return 0;
}
