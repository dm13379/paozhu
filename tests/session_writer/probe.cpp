#include "httppeer.h"
#include <chrono>
#include <iostream>
#include <stdexcept>

using asio::ip::tcp;
void require(bool ok)
{
    if (!ok) throw std::runtime_error("writer contract");
}

asio::awaitable<void> check(asio::io_context &io)
{
    auto session = std::make_shared<http::client_session>(io, 0);
    session->socket = std::make_unique<tcp::socket>(io);
    tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    tcp::socket receiver(io);
    session->socket->connect(acceptor.local_endpoint());
    acceptor.accept(receiver);
    session->socket->set_option(tcp::no_delay(true));
    std::string body = "old";
    auto deferred = session->async_send_writer(body);
    body = std::string(4096, 'z');
    body[10] = 0;
    require(co_await std::move(deferred) == body.size());
    std::string received(body.size(), ' ');
    asio::read(receiver, asio::buffer(received));
    require(received == body);
    require(co_await session->async_send_writer(std::string_view{}) == 0);

    for (unsigned int pass = 0; pass < 5; ++pass)
    {
        auto start = std::chrono::steady_clock::now();
        for (unsigned i=0; i<3000; ++i)
        {
            unsigned int n;
            switch(i%3)
            {
            case 0: n = co_await session->async_send_writer(body); break;
            case 1: n = co_await session->async_send_writer(std::string_view(body)); break;
            default: n = co_await session->async_send_writer(reinterpret_cast<const unsigned char *>(body.data()), static_cast<unsigned int>(body.size())); break;
            }
            require(n == body.size());
            asio::read(receiver, asio::buffer(received));
            require(received == body);
        }
        std::cout << std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-start).count() << " ";
    }
    session->httpv = 2;
    auto peer = std::make_shared<http::httppeer>();
    peer->stream_id = 1;
    const std::string headers("\0\0\1\1\4\0\0\0\1\x88",10);
    require(co_await session->async_send_writer(headers, peer) == headers.size());
    require(session->http2_send_control_frame_list.size() == 1);
    auto &frame = session->http2_send_control_frame_list.front().content;
    require(frame.size()==headers.size() && std::memcmp(frame.data(),headers.data(),frame.size())==0);
    session->httpv = 1;
    session->socket->close();
    require(co_await session->async_send_writer(body)==0 && session->isclose && !session->iserror);
    std::cout << "OK\n";
}

int main()
{
    asio::io_context io;
    auto done=asio::co_spawn(io, check(io), asio::use_future);
    io.run();
    done.get();
}
