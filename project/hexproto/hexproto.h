#ifndef __HEXPROTO_H__
#define __HEXPROTO_H__

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <numeric>
#include <thread>
#include <vector>

namespace HexProto {
    constexpr std::array<uint8_t, 2> HEAD = {0xAA, 0x55};

    using Len      = uint8_t;
    using Id       = uint8_t;
    using Checksum = uint8_t;
    enum class Type : uint8_t
    {
        query            = 0x01,
        query_response   = 0x81,
        command          = 0x02,
        command_response = 0x82,
        transparent      = 0x03,
        transparent_rsp  = 0x83,
        active_report    = query_response,
        unknown          = 0xFF,
    };

    enum class Cmd : uint8_t
    {
        identify  = 0x00,
        reset_cnt = 0x01,
        heartbeat = 0x02,
    };

    using Raw  = std::vector<uint8_t>;
    using Pack = Raw;

    inline constexpr std::size_t FixSize()
    {
        return HEAD.size() + sizeof(Type) + sizeof(Id) + sizeof(Len) + sizeof(Checksum);
    }

    inline std::string Dump(const Raw& raw)
    {
        std::stringstream ss;
        ss << "{ ";
        for (auto& byte : raw)
            ss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(byte) << " ";
        ss << "}";
        return ss.str();
    }

    template <typename _Iter>
    constexpr Checksum ChecksumGenerate(_Iter first, _Iter end)
    {
        return std::accumulate(first, end, 0);
    }

    class Processor
    {
    public:
        using OnQuery       = std::function<Raw(const Raw& data)>;
        using OnCommand     = std::function<Raw(const Raw& data)>;
        using OnTransparent = std::function<Raw(const Raw& data)>;
        using Sender        = std::function<void(const Raw& data)>;

    public:
        Processor(Id id, Sender sender, OnQuery on_query, OnCommand on_command)
            : m_id(id)
            , m_sender(sender)
            , m_on_query(on_query)
            , m_on_command(on_command)
        {
        }

        void Process(const Raw& raw)
        {
            for (auto& pack : m_stream.Parse(raw)) {
                if (!IdMatch(pack, m_id)) {
                    std::cout << "HexProto Process id not match" << std::endl;
                    continue;
                }

                switch (ParseType(pack)) {
                    case Type::query:
                        if (m_on_query) {
                            auto resp = m_on_query(ParseData(pack));
                            m_sender(Generate(m_id, Type::query_response, resp));
                        }
                        break;
                    case Type::command:
                        if (m_on_command) {
                            auto resp = m_on_command(ParseData(pack));
                            m_sender(Generate(m_id, Type::command_response, resp));
                        }
                        break;
                    case Type::transparent:
                        if (m_on_transparent) {
                            auto resp = m_on_transparent(ParseData(pack));
                            if (!resp.empty())
                                m_sender(Generate(m_id, Type::transparent_rsp, resp));
                        }
                        else
                            std::cout << "HexProto transparent no handler" << std::endl;
                        break;
                    default: std::cout << "HexProto unknown type" << std::endl; break;
                }
            }
        }

        void Report(const Raw& raw) { m_sender(Generate(m_id, Type::active_report, raw)); }

        void Transparent(const Raw& raw) { m_sender(Generate(m_id, Type::transparent, raw)); }

        void SetOnTransparent(OnTransparent cb) { m_on_transparent = std::move(cb); }

        void SetId(Id id) { m_id = id; }

    private:
        static Id   ParseId(const Pack& raw) { return raw[2]; }
        static Type ParseType(const Pack& raw) { return static_cast<Type>(raw[4]); }
        static bool IdMatch(const Pack& pack, Id id) { return ParseId(pack) == id; }
        static Raw  ParseData(const Pack& raw) { return {raw.begin() + 5, raw.end() - 1}; }

        static Pack Generate(Id id, Type type, const Raw& raw)
        {
            std::size_t len = raw.size() + FixSize();

            Pack pack;
            pack.assign(HEAD.begin(), HEAD.end());
            pack.emplace_back(static_cast<uint8_t>(id));
            pack.emplace_back(len);
            pack.emplace_back(static_cast<uint8_t>(type));
            std::copy(raw.begin(), raw.end(), std::back_inserter(pack));
            pack.emplace_back(static_cast<uint8_t>(ChecksumGenerate(pack.begin(), pack.end())));
            return pack;
        }

    private:
        class Stream
        {
            using Clock = std::chrono::steady_clock;
            using Tp    = Clock::time_point;
            using Ms    = std::chrono::milliseconds;

        public:
            static constexpr Ms TIMEOUT_INTERVAL = Ms(200);

            std::vector<Pack> Parse(const Raw& raw)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                Push(raw);
                return DoParse();
            }

        private:
            void Push(const Raw& raw)
            {
                if (std::chrono::duration_cast<Ms>(Clock::now() - m_last_time) > TIMEOUT_INTERVAL)
                    m_raw = raw;
                else
                    m_raw.insert(m_raw.end(), raw.begin(), raw.end());
                m_last_time = Clock::now();
            }

            std::vector<Pack> DoParse()
            {
                std::vector<Pack> ret;
                while (!m_raw.empty()) {
                    Raw::iterator iter = m_raw.begin();
                    Raw::iterator end  = m_raw.end();
                    while (iter != end && *iter != HEAD.front()) {
                        std::cout << "iter " << (int)*iter << " head " << (int)HEAD.front() << std::endl;
                        ++iter;
                    }

                    size_t remaining = distance(iter, end);
                    if (remaining < FixSize()) {
                        std::cout << "HexProto remaining not enough " << Dump({iter, end}) << std::endl;
                        return ret;
                    }

                    if (*(iter + 1) != HEAD.back()) {
                        m_raw.erase(m_raw.begin(), iter + 2);
                        std::cout << "HexProto HEAD not match" << std::endl;
                        continue;
                    }

                    size_t len = *(iter + 3);
                    if (len < FixSize()) {
                        m_raw.erase(m_raw.begin(), iter + 2);
                        std::cout << "HexProto invalid len" << std::endl;
                        continue;
                    }
                    if (remaining < len) {
                        std::cout << "HexProto remaining not enough" << std::endl;
                        return ret;
                    }

                    if (ChecksumGenerate(iter, iter + len - 1) != *(iter + len - 1)) {
                        m_raw.erase(m_raw.begin(), iter + 2);
                        std::cout << "HexProto Checksum not match" << std::endl;
                        continue;
                    }

                    ret.emplace_back(iter, iter + len);
                    m_raw.erase(m_raw.begin(), iter + len);
                }
                return ret;
            }

        private:
            Tp         m_last_time;
            Raw        m_raw;
            std::mutex m_mutex;
        };

    private:
        std::atomic<Id> m_id;
        Stream          m_stream;
        Sender          m_sender;
        OnQuery         m_on_query;
        OnCommand       m_on_command;
        OnTransparent   m_on_transparent;
    };
}  // namespace HexProto

#endif