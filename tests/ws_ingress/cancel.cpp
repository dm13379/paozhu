#include "ws_parser.h"
#include <asio.hpp>
#include <filesystem>
#include <iostream>

using namespace http;
asio::awaitable<void> waiting(ws::ws_parser &parser, std::string &path)
{
#ifdef GUARDED
    ws::pending_message pending(parser.pop_message());
    auto &msg = pending.message;
#else
    auto msg = parser.pop_message();
#endif
    path = msg.value;
    asio::steady_timer timer(co_await asio::this_coro::executor);
    timer.expires_at(asio::steady_timer::time_point::max());
    co_await timer.async_wait(asio::use_awaitable);
}

int main()
{
    const std::string bytes{"\x82\x84\x11\x22\x33\x44\x70\x40\x50\x20", 10};
    ws::ws_parser parser;
    parser.set_limits(16, 16, 2);
    for (unsigned i = 0; i < 10; ++i)
    {
        if (!parser.feed(reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size())) return 1;
        std::string path;
        {
            asio::io_context ctx;
            asio::co_spawn(ctx, waiting(parser, path), asio::detached);
            ctx.poll();
            if (!std::filesystem::exists(path)) return 2;
        }
        if (std::filesystem::exists(path)) {
            std::filesystem::remove(path);
            std::cout << "stranded file " << i << "\n";
#ifdef GUARDED
            return 3;
#endif
        }
#ifdef GUARDED
        if (!parser.feed(reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size())) return 4;
        websockets_data_list_t taken;
        {
            ws::pending_message pending(parser.pop_message());
            ws::pending_message moved(std::move(pending));
            taken = std::move(moved.message);
            moved.release();
        }
        if (!std::filesystem::remove(taken.value)) return 5;
#endif
    }
    std::cout << "done\n";
}
