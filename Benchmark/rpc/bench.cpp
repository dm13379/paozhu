// 原生 RPC 开环压测。生产线程按绝对时间投递，连接协程只消费，不调节到达率。
#include "client_context.h"
#include "http_rpcclient.h"
#include <asio/experimental/concurrent_channel.hpp>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace
{
using clock_type = std::chrono::steady_clock;
using namespace std::chrono;
struct options
{
    std::string_view url, mode;
    unsigned bytes, concurrency, rate, count, warmup;
};

unsigned number(std::string_view s)
{
    unsigned value;
    const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), value);
    if (error != std::errc{} || end != s.data() + s.size())
        throw std::invalid_argument("expected an unsigned integer");
    return value;
}

struct lane
{
    std::shared_ptr<http::rpc_client> client;
    unsigned short port = 0;
};

struct arrival
{
    std::uint64_t id;
    clock_type::time_point due;
};

struct results
{
    unsigned errors = 0, connections = 0, peak_inflight = 0;
    double elapsed = 0;
    std::vector<double> total, queue, service, dispatch;
};

bool matches(const http::rpc_page_info_t &page, std::string_view expected)
{
    if (!page.isfile)
        return page.content == expected;

    std::ifstream in(page.tempfile, std::ios::binary);
    char block[65536];
    while (!expected.empty())
    {
        const auto n = std::min(expected.size(), sizeof(block));
        if (!in.read(block, static_cast<std::streamsize>(n)) || std::memcmp(block, expected.data(), n) != 0)
            return false;
        expected.remove_prefix(n);
    }
    return in.peek() == std::char_traits<char>::eof() && !in.bad();
}

results measure(asio::io_context &io, const options &cfg, std::vector<lane> &lanes, const std::string &body,
                unsigned count, std::uint64_t first)
{
    results out;
    if (!count)
        return out;

    io.restart();
    out.total.reserve(count);
    out.queue.reserve(count);
    out.service.reserve(count);
    out.dispatch.reserve(count);
    // fresh/reuse 按序号轮转。pool 共享一条 FIFO，哪个连接先空闲就接下一条。
    using fifo = asio::experimental::concurrent_channel<void(asio::error_code, arrival)>;
    std::deque<fifo> queues;
    const auto queue_count = cfg.mode == "pool" ? 1u : cfg.concurrency;
    for (unsigned i = 0; i < queue_count; ++i)
        queues.emplace_back(io, static_cast<std::size_t>(count) + lanes.size());

    unsigned inflight = 0;
    auto consume = [&](lane &slot, fifo &pending) -> asio::awaitable<void>
    {
        auto &client = slot.client;
        for (;;)
        {
            const auto request = co_await pending.async_receive(asio::use_awaitable);
            if (!request.id)
                co_return;

            const auto start = clock_type::now();
            out.peak_inflight = std::max(out.peak_inflight, ++inflight);
            if (!client)
            {
                client = std::make_shared<http::rpc_client>();
                client->set_url(cfg.url);
                client->content_type = "application/octet-stream";
            }
            // 逐条验证唯一序号和全部二进制净荷，不能把前一条遗留的 page 算成成功。
            client->content = body;
            std::memcpy(client->content.data(), &request.id, sizeof(request.id));
            co_await client->async_send();

            asio::error_code ec;
            unsigned short port = 0;
            if (client->sslsock)
                port = client->sslsock->lowest_layer().local_endpoint(ec).port();
            else if (client->sock)
                port = client->sock->local_endpoint(ec).port();
            if (!ec && port && port != slot.port)
            {
                slot.port = port;
                ++out.connections;
            }

            const auto &page = client->page;
            bool ok = !client->iserror && client->isfinish && page.status_code == 200 &&
                      page.page_size == cfg.bytes && page.content_type == "application/octet-stream" &&
                      matches(page, client->content);
            if (page.isfile && !page.tempfile.empty() && std::remove(page.tempfile.c_str()) != 0)
                ok = false;
            if (!ok && out.errors++ == 0)
                std::cerr << "RPC " << request.id << " failed: status=" << page.status_code
                          << " size=" << page.page_size << " " << client->error_msg << '\n';
            if (cfg.mode == "fresh" || !ok)
            {
                client.reset();
                slot.port = 0;
            }
            const auto finish = clock_type::now();
            --inflight;
            if (ok)
            {
                out.total.push_back(duration<double, std::micro>(finish - request.due).count());
                out.queue.push_back(duration<double, std::micro>(start - request.due).count());
                out.service.push_back(duration<double, std::micro>(finish - start).count());
            }
        }
    };

    std::exception_ptr failure;
    for (unsigned i = 0; i < cfg.concurrency; ++i)
        asio::co_spawn(io, consume(lanes[i], queues[i % queue_count]), [&](std::exception_ptr e)
                       { if (e) failure = e; });

#if defined(_WIN32) && defined(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)
    std::unique_ptr<void, decltype(&CloseHandle)> timer(
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                               TIMER_MODIFY_STATE | SYNCHRONIZE), CloseHandle);
#endif
    std::jthread network([&] { io.run(); });
    const auto begin = clock_type::now();
    try
    {
        for (unsigned i = 0; i < count; ++i)
        {
            const auto due = begin + duration_cast<clock_type::duration>(nanoseconds(1000000000LL * i / cfg.rate));
#if defined(_WIN32) && defined(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)
            if (timer)
            {
                const auto ns = duration_cast<nanoseconds>(due - clock_type::now()).count();
                if (ns > 0)
                {
                    LARGE_INTEGER relative;
                    relative.QuadPart = -((ns + 99) / 100);
                    if (!SetWaitableTimer(timer.get(), &relative, 0, nullptr, nullptr, FALSE) ||
                        WaitForSingleObject(timer.get(), INFINITE) != WAIT_OBJECT_0)
                        throw std::system_error(GetLastError(), std::system_category());
                }
            }
            else
#endif
                std::this_thread::sleep_until(due);
            out.dispatch.push_back(duration<double, std::micro>(clock_type::now() - due).count());
            if (!queues[i % queue_count].try_send(asio::error_code{}, arrival{first + i, due}))
                throw std::runtime_error("arrival queue full");
        }
        // 每个消费者恰好收到一个结束标记，排空后才结束计时。
        for (unsigned i = 0; i < cfg.concurrency; ++i)
            if (!queues[i % queue_count].try_send(asio::error_code{}, arrival{}))
                throw std::runtime_error("cannot finish arrival queue");
    }
    catch (...)
    {
        io.stop();
        throw;
    }
    network.join();
    if (failure)
        std::rethrow_exception(failure);
    if (out.total.size() + out.errors != count)
        throw std::runtime_error("incomplete measurement");
    // 低负载最后一条通常先于窗口末尾完成。过载时计入窗口后排空积压的时间。
    out.elapsed = std::max(double(count) / cfg.rate, duration<double>(clock_type::now() - begin).count());
    return out;
}

void percentiles(std::string_view prefix, std::vector<double> &values)
{
    std::sort(values.begin(), values.end());
    for (unsigned p : {50, 95, 99})
    {
        std::cout << ",\"" << prefix << 'p' << p << "_us\":";
        if (values.empty())
            std::cout << "null";
        else
            std::cout << values[(p * values.size() + 99) / 100 - 1];
    }
}
}// namespace

int main(int argc, char **argv)
try
{
    if (argc != 7 && argc != 8)
        throw std::invalid_argument("rpc_bench URL fresh|reuse|pool BYTES CONCURRENCY RATE COUNT [WARMUP]");
    const options cfg{argv[1], argv[2], number(argv[3]), number(argv[4]), number(argv[5]), number(argv[6]),
                      argc == 8 ? number(argv[7]) : 0};
    if (cfg.mode != "fresh" && cfg.mode != "reuse" && cfg.mode != "pool")
        throw std::invalid_argument("mode must be fresh, reuse or pool");
    if (cfg.bytes < sizeof(std::uint64_t) || !cfg.concurrency || !cfg.rate || !cfg.count)
        throw std::invalid_argument("need at least 8 bytes for request id and positive concurrency, rate and count");

    auto &io = http::get_client_context_obj(std::make_shared<asio::io_context>()).get_ctx();
    std::vector<lane> lanes(cfg.concurrency);
    std::string body(cfg.bytes, '\0');
    for (std::size_t i = 0; i < body.size(); ++i)
        body[i] = static_cast<char>(i & 255);

    auto warm = measure(io, cfg, lanes, body, cfg.warmup, 1);
    const auto retained = std::count_if(lanes.begin(), lanes.end(), [](const lane &l) { return l.port != 0; });
    const char *sync = std::getenv("RPC_BENCH_SYNC");
    const bool handshake = sync && std::string_view(sync) == "1";
    std::string line;
    if (handshake)
    {
        std::cout << "ready" << std::endl;
        if (!std::getline(std::cin, line))
            throw std::runtime_error("no sampling start signal");
    }
    auto run = measure(io, cfg, lanes, body, cfg.count, 1ULL + cfg.warmup);
    std::cout << std::setprecision(10)
              << "{\"mode\":\"" << cfg.mode << "\",\"bytes\":" << cfg.bytes
              << ",\"concurrency\":" << cfg.concurrency << ",\"rate\":" << cfg.rate
              << ",\"count\":" << cfg.count << ",\"warmup\":" << cfg.warmup
              << ",\"warmup_errors\":" << warm.errors << ",\"warmup_connections\":" << warm.connections
              << ",\"connections_at_start\":" << retained << ",\"connections\":" << run.connections
              << ",\"peak_inflight\":" << run.peak_inflight << ",\"success\":" << run.total.size()
              << ",\"errors\":" << run.errors << ",\"error_rate\":" << double(run.errors) / cfg.count
              << ",\"elapsed_s\":" << run.elapsed << ",\"success_rps\":" << run.total.size() / run.elapsed;
    percentiles("", run.total);
    percentiles("queue_", run.queue);
    percentiles("service_", run.service);
    percentiles("dispatch_", run.dispatch);
    std::cout << "}" << std::endl;
    if (handshake && !std::getline(std::cin, line))
        throw std::runtime_error("no sampling end signal");
    return run.errors || warm.errors ? 2 : 0;
}
catch (const std::exception &e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
