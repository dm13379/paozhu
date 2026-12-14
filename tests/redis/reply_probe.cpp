#include "redis_reply.h"
#include <chrono>
#include <cstdio>
#include <iterator>
#include <string_view>

using namespace pz::redis;
using namespace std::string_view_literals;

int main()
{
    reply_parser_t parser;
    auto feed = [&](std::string_view frame, std::size_t &offset, reply_t &reply) {
        return parser.feed(reinterpret_cast<const unsigned char *>(frame.data()), frame.size(), offset, reply);
    };

    constexpr std::string_view frames[] = {
        "+OK\r\n"sv,
        "$3\r\na\0b\r\n"sv,
        "*4\r\n$2\r\nf1\r\n$2\r\nv1\r\n$2\r\nf2\r\n$2\r\nv2\r\n"sv,
        "*3\r\n$9\r\nsubscribe\r\n$4\r\nnews\r\n:1\r\n"sv,
        "-WRONGTYPE Operation against a key holding the wrong kind of value\r\n"sv};
    for (int run = 0; run < 5; ++run)
    {
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 100000; ++i)
        {
            for (auto frame : frames)
            {
                reply_t reply;
                std::size_t offset = 0;
                if (feed(frame, offset, reply) != parse_status::ok || offset != frame.size())
                    return 1;
            }
        }
        const auto elapsed = std::chrono::steady_clock::now() - start;
        std::printf("500000 replies: %.3f ms\n", std::chrono::duration<double, std::milli>(elapsed).count());
    }

    reply_t results[std::size(frames)];
    std::size_t index = 0;
    for (auto frame : frames)
    {
        std::size_t offset = 0;
        if (feed(frame, offset, results[index++]) != parse_status::ok)
            return 1;
    }
    const auto &[ok, get, hash, sub, err] = results;
    const auto &fields = hash.array_value;
    const auto &ack = sub.array_value;
    if (!ok.is_ok() || get.type != reply_type::bulk_string || get.str_value != "a\0b"sv ||
        hash.type != reply_type::array || fields.size() != 4 ||
        fields[0].str_value != "f1" || fields[1].str_value != "v1" ||
        fields[2].str_value != "f2" || fields[3].str_value != "v2" ||
        sub.type != reply_type::array || ack.size() != 3 || ack[0].str_value != "subscribe" ||
        ack[1].str_value != "news" || ack[2].type != reply_type::integer || ack[2].int_value != 1 ||
        err.type != reply_type::error || err.str_value != "WRONGTYPE Operation against a key holding the wrong kind of value")
        return 2;

    constexpr auto prefix = "+OK\r\n"sv;
    auto rolled_back = [&](std::string_view frame, parse_status expected) {
        reply_t reply;
        auto offset = prefix.size();
        return feed(frame, offset, reply) == expected && offset == prefix.size();
    };
    bool passed = true;
    for (auto frame : {"+OK\r\n$3\r\nabc\r\n"sv, "+OK\r\n*1\r\n*1\r\n:1\r\n"sv,
                       "+OK\r\n!3\r\nERR\r\n"sv, "+OK\r\n=5\r\ntxt:a\r\n"sv,
                       "+OK\r\n>2\r\n+message\r\n$1\r\na\r\n"sv})
    {
        for (auto n = prefix.size() + 1; n < frame.size(); ++n)
        {
            if (!rolled_back(frame.substr(0, n), parse_status::need_more))
            {
                std::fprintf(stderr, "%c: incomplete frame failed at byte %zu\n", frame[prefix.size()], n);
                passed = false;
                break;
            }
        }
    }
    for (auto frame : {"+OK\r\n$1\r\naXX"sv, "+OK\r\n*1\r\n*1\r\n?\r\n"sv,
                       "+OK\r\n!x\r\n"sv, "+OK\r\n=x\r\n"sv, "+OK\r\n>1\r\n?\r\n"sv})
    {
        if (!rolled_back(frame, parse_status::error))
        {
            std::fprintf(stderr, "%c: malformed frame failed\n", frame[prefix.size()]);
            passed = false;
        }
    }
    return passed ? 0 : 3;
}
