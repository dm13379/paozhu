#include "tests/test_framework.hpp"
#include "client_context.h"
#include "func.h"
#include "rpc_parse.h"
#include "server_localvar.h"

#include <filesystem>
#include <fstream>
#include <future>
#include <thread>

namespace
{
using asio::ip::tcp;
using http::rpc_client;
using namespace std::string_literals;
using namespace std::string_view_literals;

std::string plain, tls;
constexpr auto body = "A\0B\n"sv;
constexpr auto request = "rpc /test_rpc_binary_echo?x=q\nHOST \0\x09" "127.0.0.1\n"
                         "tag \0\x03one\nsize \0\x02\0\x04\n\nA\0B\n"sv;
constexpr auto fixed = "rpc 201 ok\ntag \0\0\nsize \0\x02\0\x04\n\nA\0B\n"sv;
constexpr auto chunked = "rpc 201 ok\nchunk \0\x04plan\n\n\0\x02" "A\0\0\x02" "B\n\0\0"sv;

const unsigned char *bytes(std::string_view s)
{
    return reinterpret_cast<const unsigned char *>(s.data());
}

TEST_CASE(request_boundaries)
{
    // 每个切点都把下一帧前缀粘在尾部，验证本帧不会多吃一个字节。
    const std::string packet = std::string(request) + "rp";
    for (unsigned int cut = 1; cut < request.size(); ++cut)
    {
        http::rpc_parse parser;
        auto peer   = std::make_shared<http::httppeer>();
        parser.peer = peer;
        parser.process(bytes(packet), cut);
        REQUIRE(!parser.isfinish && !parser.iserror);
        parser.process_append(bytes(packet) + cut, static_cast<unsigned int>(packet.size()) - cut);
        REQUIRE(parser.isfinish && !parser.iserror);
        REQUIRE(parser.offsetnum + cut == request.size());
        REQUIRE(peer->urlpath == "/test_rpc_binary_echo");
        REQUIRE(peer->get["x"].to_string() == "q");
        REQUIRE(peer->post["tag"].to_string() == "one");
        REQUIRE(peer->rawcontent == body);
    }
}

TEST_CASE(response_boundaries)
{
    for (auto frame : {fixed, chunked})
    {
        for (unsigned int cut = 1; cut < frame.size(); ++cut)
        {
            auto client = std::make_shared<rpc_client>();
            std::string observed;
            client->chunk_process = [&](const auto &c) { observed = c->page.content; };
            client->process(bytes(frame), cut);
            REQUIRE(!client->isfinish && !client->iserror);
            client->process_append(bytes(frame) + cut, static_cast<unsigned int>(frame.size()) - cut);
            REQUIRE(client->isfinish && !client->iserror);
            REQUIRE(client->page.status_code == 201 && client->page.status_msg == "ok");
            REQUIRE(client->page.content == body && client->page.content_length == body.size());
            REQUIRE(client->page.ischunked == (frame == chunked));
            if (frame == chunked)
                REQUIRE(observed == body);
            else
                REQUIRE(client->page.header.size() == 1 && client->page.header.front().value.empty());
        }
    }
}

TEST_CASE(invalid_value_delimiter)
{
    auto client = std::make_shared<rpc_client>();
    constexpr auto header = "rpc 200 \nsize \0\x02\0\x04"sv;
    constexpr auto tail   = "!\nA\0B\n"sv;
    client->process(bytes(header), static_cast<unsigned int>(header.size()));
    REQUIRE(!client->iserror && !client->isfinish);
    client->process_append(bytes(tail), static_cast<unsigned int>(tail.size()));
    REQUIRE(client->iserror && !client->isfinish);
}

TEST_CASE(server_pipelined_frames)
{
    asio::io_context io;
    tcp::socket socket(io);
    tcp::resolver resolver(io);
    asio::connect(socket, resolver.resolve("127.0.0.1", plain.substr(plain.rfind(':') + 1)));
    const auto first = "rpc /test_rpc_binary\nHOST \0\x09" "127.0.0.1\n\n"s;
    const auto first_reply = "rpc 200 \nsize \0\x02\0\x07\ntype \0\x18" "application/octet-stream\n"
                             "x-trace-id \0\x07" "bin-001\n\n\0\x01\x02\x03\x04\x05\xff"s;
    const auto echo = "rpc 200 \nsize \0\x02\0\x04\ntype \0\x18" "application/octet-stream\n\nA\0B\n"s;
    const auto batch = first + std::string(request) + "rp";
    asio::write(socket, asio::buffer(batch));
    std::string replies(first_reply.size() + echo.size(), '\0');
    asio::read(socket, asio::buffer(replies));
    REQUIRE(replies == first_reply + echo);
    asio::write(socket, asio::buffer(request.substr(2)));
    replies.resize(echo.size());
    asio::read(socket, asio::buffer(replies));
    REQUIRE(replies == echo);
}

void send(const std::shared_ptr<rpc_client> &client, bool async)
{
    if (async)
        asio::co_spawn(client->strand_, client->async_send(), asio::use_future).get();
    else
        client->send();
}

void sequential(const std::string &origin, bool async)
{
    auto client = std::make_shared<rpc_client>();
    client->set_url(origin + "/test_rpc_binary");
    send(client, async);
    REQUIRE(client->isfinish && !client->iserror);
    if (client->iserror || !client->isfinish)
        return;
    REQUIRE(client->page.content == "\0\x01\x02\x03\x04\x05\xff"sv);
    REQUIRE(client->page.header.size() == 1 && client->page.header.front().name == "x-trace-id");
    auto local_port = [&]() {
        return client->isssl ? client->sslsock->lowest_layer().local_endpoint().port()
                             : client->sock->local_endpoint().port();
    };
    const auto port = local_port();
    client->set_url(origin + "/test_rpc_binary_echo");
    for (auto data : {body, ""sv, "next"sv})
    {
        client->content = data;
        send(client, async);
        REQUIRE(client->isfinish && !client->iserror && client->page.status_code == 200);
        REQUIRE(client->page.content == data && client->page.content_length == data.size());
        REQUIRE(client->page.header.empty());
        if (client->iserror || !client->isfinish)
            return;
        REQUIRE(local_port() == port);
    }
}

TEST_CASE(plain_sync) { sequential(plain, false); }
TEST_CASE(plain_async) { sequential(plain, true); }
TEST_CASE(tls_sync) { sequential(tls, false); }
TEST_CASE(tls_async) { sequential(tls, true); }

TEST_CASE(connect_does_not_send)
{
    const auto url = plain + "/test_rpc_binary_echo";
    for (bool async : {false, true})
    {
        auto client = std::make_shared<rpc_client>();
        client->content = "before";
        const bool opened = async ? asio::co_spawn(client->strand_, client->async_connect(url), asio::use_future).get()
                                  : client->connect(url);
        REQUIRE(opened);
        if (!opened)
            continue;
        const auto port = client->sock->local_endpoint().port();
        client->content = "after";
        send(client, async);
        REQUIRE(client->isfinish && !client->iserror && client->page.content == "after");
        REQUIRE(client->sock && client->sock->local_endpoint().port() == port);
    }
}

TEST_CASE(change_transport)
{
    auto client = std::make_shared<rpc_client>();
    for (const auto &origin : {tls, plain, tls})
    {
        client->set_url(origin + "/test_rpc_binary_echo");
        client->content = origin;
        send(client, true);
        REQUIRE(client->isfinish && !client->iserror && client->page.content == origin);
        REQUIRE(client->isssl == (origin == tls));
    }
}

void check_file(const http::rpc_page_info_t &page, std::string_view expected)
{
    REQUIRE(page.isfile && page.content.empty());
    REQUIRE(page.content_length == expected.size());
    if (!page.isfile)
        return;
    std::ifstream file(page.tempfile, std::ios::binary);
    std::string readback(expected.size(), '\0');
    file.read(readback.data(), static_cast<std::streamsize>(readback.size()));
    REQUIRE(file && readback == expected && file.peek() == EOF);
    file.close();
    REQUIRE(std::filesystem::remove(page.tempfile));
}

TEST_CASE(chunked_spill)
{
    auto client = std::make_shared<rpc_client>();
    constexpr auto head = "rpc 200 \nchunk \0\x04plan\n\n"sv;
    client->process(bytes(head), static_cast<unsigned int>(head.size()));
    auto packet = "\x80\0"s + std::string(32768, 'v');
    for (int i = 0; i < 512; ++i)
        client->process_append(bytes(packet), static_cast<unsigned int>(packet.size()));
    constexpr auto last = "\0\x04" "A\0B\n\0\0"sv;
    client->process_append(bytes(last), static_cast<unsigned int>(last.size()));
    REQUIRE(client->isfinish && !client->iserror);
    check_file(client->page, std::string(16 * 1024 * 1024, 'v') + std::string(body));
}

TEST_CASE(file_then_memory)
{
    auto client = std::make_shared<rpc_client>();
    client->set_url(plain + "/rpc_bench_echo");
    client->content.resize(16 * 1024 * 1024 + 1);
    for (std::size_t i = 0; i < client->content.size(); ++i)
        client->content[i] = static_cast<char>(i % 251);
    send(client, true);
    REQUIRE(client->isfinish && !client->iserror && client->page.status_code == 200);
    check_file(client->page, client->content);
    client->content = body;
    send(client, true);
    REQUIRE(client->isfinish && !client->iserror);
    REQUIRE(!client->page.isfile && client->page.tempfile.empty() && client->page.content == body);
}

// 真实 TCP 对端按字节记录业务请求。第一条只回半帧，第二条应当是调用方显式发送的新内容。
asio::awaitable<std::string> receive_requests(tcp::acceptor listener, bool stall)
{
    std::string captured;
    for (int i = 0; i < 2; ++i)
    {
        auto socket = co_await listener.async_accept(asio::use_awaitable);
        std::string wire("rpc /pay\nHOST \0\x09" "127.0.0.1\nsize \0\x02\0\x01\ntype \0\x09text/html\n\nX"s);
        std::string input(wire.size(), '\0');
        co_await asio::async_read(socket, asio::buffer(input), asio::use_awaitable);
        wire.back() = input.back();
        if (input != wire)
            throw std::runtime_error("unexpected RPC request bytes");
        captured += input.back();
        if (i == 0)
        {
            constexpr auto truncated_file = "rpc 200 \nsize \0\x04\x01\0\0\x01\n\nAB"sv;
            auto partial = stall ? fixed.substr(0, fixed.size() - 1) : truncated_file;
            co_await asio::async_write(socket, asio::buffer(partial), asio::use_awaitable);
            if (stall)
            {
                // 不主动断开，等共享超时扫描关闭客户端。
                asio::error_code ec;
                char byte;
                co_await socket.async_read_some(asio::buffer(&byte, 1), asio::redirect_error(asio::use_awaitable, ec));
                if (!ec)
                    throw std::runtime_error("request on incomplete stream");
            }
        }
        else
            co_await asio::async_write(socket, asio::buffer(chunked), asio::use_awaitable);
    }
    co_return captured;
}

void recovery(bool stall)
{
    auto &io = *http::get_client_context_obj().ioc;
    tcp::acceptor listener(io, {asio::ip::address_v4::loopback(), 0});
    auto client = std::make_shared<rpc_client>();
    client->set_url("http://127.0.0.1:" + std::to_string(listener.local_endpoint().port()) + "/pay");
    client->timeout(1);
    auto captured = asio::co_spawn(io, receive_requests(std::move(listener), stall), asio::use_future);
    client->content = "A";
    send(client, true);
    REQUIRE(client->iserror && !client->isfinish);
    REQUIRE(std::filesystem::is_empty(http::get_server_global_var().temp_path));
    client->content = "B";
    send(client, true);
    REQUIRE(client->isfinish && !client->iserror && client->page.ischunked && client->page.content == body);
    if (client->isfinish && !client->iserror)
        REQUIRE(captured.get() == "AB");
}

TEST_CASE(disconnect_no_replay) { recovery(false); }
TEST_CASE(timeout_no_replay) { recovery(true); }
} // namespace

int main(int argc, char **argv)
{
    if (argc != 3)
    {
        std::cerr << "usage: rpc_regression http://127.0.0.1:port https://127.0.0.1:port\n";
        return 2;
    }
    plain = argv[1];
    tls   = argv[2];
    const auto scratch = http::make_http_temp_raw_name();
    if (!std::filesystem::create_directory(scratch))
        throw std::runtime_error("cannot create RPC scratch directory");
    http::get_server_global_var().temp_path = scratch + "/";
    auto io = std::make_shared<asio::io_context>();
    http::get_client_context_obj(io);
    auto work = asio::make_work_guard(*io);
    std::jthread worker([&] { io->run(); });
    const int failures = test::Registry::instance().run_all();
    io->stop();
    std::filesystem::remove_all(scratch);
    std::cout << "\n" << (failures ? "FAIL" : "PASS") << " — " << test::pass_count
              << " passed, " << failures << " failed\n";
    return failures ? 1 : 0;
}
