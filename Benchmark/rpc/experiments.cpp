#include "client_context.h"
#include "clientdatacache.h"
#include "func.h"
#include "rpc_parse.h"
#include "server_localvar.h"

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <string_view>

namespace
{
using asio::ip::tcp;
using Clock = std::chrono::steady_clock;
using namespace std::string_view_literals;
const auto loopback = asio::ip::address_v4::loopback();

double elapsed(Clock::time_point start)
{
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

void check(bool ok, const char *why)
{
    if (!ok)
        throw std::runtime_error(why);
}

std::string payload(unsigned n)
{
    std::string data(n, '\0');
    for (unsigned i = 0; i < n; ++i)
        data[i] = static_cast<char>(i);
    return data;
}

std::string response(const std::string &body)
{
    http::rpc_parse rpc;
    rpc.peer = std::make_shared<http::httppeer>();
    rpc.peer->status(200);
    rpc.peer->type("application/octet-stream");
    rpc.peer->output = body;
    rpc.build_header();
    check(!rpc.iserror, "response encoding failed");
    return rpc.send_content + body;
}

// Each run changes either the writer or the consumer. No pipelined bytes are
// lost: the last read on every frame is capped by its exact remaining size.
template <typename Stream>
void transfer(Stream tx, Stream incoming, unsigned round, const std::string &body, std::string_view mode, unsigned block)
{
    auto packet = response(body);
    auto head   = std::string_view(packet).substr(0, packet.size() - body.size());
    unsigned count = body.size() < 1024 ? 4000 : 800;
    std::string buf(block ? block : packet.size(), '\0');
    size_t calls = 0, staging = 0;
    auto worker = std::async(std::launch::async, [&](Stream rx) {
        std::string retained;
        for (unsigned i = 0; i < count; ++i)
        {
            if (!block)
            {
                asio::read(rx, asio::buffer(buf));
                check(buf == packet, "write changed bytes");
                continue;
            }
            auto rpc = std::make_shared<http::rpc_client>();
            if (mode == "reserve")
                rpc->page.content.reserve(body.size());
            if (mode == "retain")
                rpc->page.content.swap(retained);
            size_t pos = 0;
            while (pos < packet.size())
            {
                const auto n = rx.read_some(asio::buffer(buf.data(), std::min(buf.size(), packet.size() - pos)));
                ++calls;
                auto bytes = reinterpret_cast<const unsigned char *>(buf.data());
                rpc->offsetnum = 0;
                if (!pos)
                    rpc->process(bytes, static_cast<unsigned>(n));
                else
                    rpc->process_append(bytes, static_cast<unsigned>(n));
                check(!rpc->iserror, "read parser rejected frame");
                pos += n;
            }
            check(rpc->isfinish && rpc->page.content == body, "read changed body");
            staging = buf.size() + rpc->page.content.capacity();
            if (mode == "retain")
            {
                retained.swap(rpc->page.content);
                retained.clear();
            }
        }
    }, std::move(incoming));
    auto socket = std::move(tx); // close before waiting on worker if a write throws
    std::array<asio::const_buffer, 2> parts{asio::buffer(head), asio::buffer(body)};
    std::string retained;
    auto start = Clock::now();
    for (unsigned i = 0; i < count; ++i)
    {
        if (block)
            asio::write(socket, asio::buffer(packet));
        else if (mode == "gather")
            asio::write(socket, parts);
        else if (mode == "split")
        {
            asio::write(socket, parts[0]);
            asio::write(socket, parts[1]);
        }
        else
        {
            std::string fresh;
            auto &out = mode == "retain" ? retained : fresh;
            out.clear();
            if (mode == "reserve")
                out.reserve(packet.size());
            out.append(head);
            out.append(body);
            staging = out.capacity();
            asio::write(socket, asio::buffer(out));
        }
    }
    worker.get();
    constexpr bool tls = !std::is_same_v<Stream, tcp::socket>;
    std::cout << (tls ? "tls_" : "") << (block ? "read" : "write") << ',' << mode << ',' << body.size() << ',' << round << ',' << count
              << ",1," << elapsed(start) / count << ',' << block << ',' << double(calls) / count << ',' << staging
              << ',' << (!block && staging ? packet.size() : 0) << ",0,,,,,\n";
}

void compare(asio::io_context &io, const std::filesystem::path &certs, unsigned round, const std::string &body,
             std::string_view mode, unsigned block = 0)
{
    namespace ssl = asio::ssl;
    tcp::acceptor listener(io, {loopback, 0});
    auto connect = [&] {
        tcp::socket socket(io);
        socket.connect(listener.local_endpoint());
        socket.set_option(tcp::no_delay(true));
        return socket;
    };
    auto plain = connect();
    transfer(std::move(plain), listener.accept(), round, body, mode, block);
    if (certs.empty())
        return;

    ssl::context client(ssl::context::tls_client), server(ssl::context::tls_server);
    client.load_verify_file((certs / "ca.pem").string());
    client.set_verify_mode(ssl::verify_peer);
    client.set_verify_callback(ssl::host_name_verification("localhost"));
    server.use_certificate_chain_file((certs / "server.pem").string());
    server.use_private_key_file((certs / "server.key").string(), ssl::context::pem);
    auto ready = std::async(std::launch::async, [&](tcp::socket socket) {
        ssl::stream<tcp::socket> tx(std::move(socket), server);
        tx.handshake(ssl::stream_base::server);
        return tx;
    }, connect());
    ssl::stream<tcp::socket> rx(listener.accept(), client);
    rx.handshake(ssl::stream_base::client);
    transfer(ready.get(), std::move(rx), round, body, mode, block);
}

void verify_file(const std::string &path, const std::string &expected)
{
    std::ifstream input(path, std::ios::binary);
    std::string bytes(expected.size(), '\0');
    input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    bool valid = input && input.peek() == std::char_traits<char>::eof() && bytes == expected;
    input.close();
    check(std::filesystem::remove(path), "cannot remove RPC spill file");
    check(valid, "spill file mismatch");
}

// Isolate storage from the decoder. All sinks consume the same server-sized
// slices. staging_B counts explicit allocations, excluding the C runtime.
void spill(unsigned round, unsigned bytes, std::string_view mode)
{
    const auto body = payload(bytes);
    constexpr size_t block = CACHE_DATA_LENGTH;
    constexpr size_t buffering = 65536;
    const unsigned count = bytes == 65536 ? 64 : 16;
    size_t staging = 0;
    double total = 0, verify = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        auto start = Clock::now();
        if (mode == "memory")
        {
            std::string memory;
            memory.reserve(body.size());
            for (size_t pos = 0; pos < body.size(); pos += block)
                memory.append(body, pos, block);
            total += elapsed(start);
            staging = memory.capacity();
            auto read = Clock::now();
            check(memory == body, "memory storage mismatch");
            verify += elapsed(read);
        }
        else
        {
            std::unique_ptr<char[]> buffer;
            if (mode == "buffered")
            {
                buffer = std::make_unique_for_overwrite<char[]>(buffering);
                staging = buffering;
            }
            auto path = http::get_server_global_var().temp_path + http::make_http_temp_raw_name();
            auto file = std::fopen(path.c_str(), "wbx");
            check(file != nullptr, "cannot create spill file");
            bool ok = !buffer || std::setvbuf(file, buffer.get(), _IOFBF, buffering) == 0;
            for (size_t pos = 0; ok && pos < body.size(); pos += block)
                ok = std::fwrite(body.data() + pos, std::min(block, body.size() - pos), 1, file) == 1;
            if (std::fclose(file) != 0 || !ok)
            {
                std::filesystem::remove(path);
                throw std::runtime_error("spill write failed");
            }
            total += elapsed(start);
            auto read = Clock::now();
            verify_file(path, body);
            verify += elapsed(read);
        }
    }
    std::cout << "spill," << mode << ',' << bytes << ',' << round << ',' << count << ",0," << total / count << ','
              << block << ",," << staging << ",," << (mode == "memory" ? 0 : bytes) << ',' << verify / count << ",,,,\n";
}

// Feed the production decoders the same binary frame, varying only the size
// of the slices. File creation, writes and close are timed, verification is not.
void storage(unsigned round, unsigned bytes, unsigned block, bool request)
{
    const auto body = payload(bytes);
    std::string packet;
    if (request)
    {
        packet = "rpc /rpc_bench_echo\nHOST \0\t127.0.0.1\nsize \0\004"sv;
        for (int shift : {24, 16, 8, 0})
            packet.push_back(static_cast<char>(bytes >> shift));
        packet += "\n\n";
        packet += body;
    }
    else
        packet = response(body);
    const bool file = bytes > (request ? 16384u : 16u * 1024 * 1024);
    const unsigned count = bytes > 1024 * 1024 ? 2 : bytes > 16384 ? 20 : 100;
    double total = 0, verify = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        auto feed = [&](auto &parser) {
            auto start = Clock::now();
            for (size_t pos = 0; pos < packet.size(); pos += block)
            {
                auto ptr = reinterpret_cast<const unsigned char *>(packet.data() + pos);
                auto n = static_cast<unsigned>(std::min<size_t>(block, packet.size() - pos));
                parser.offsetnum = 0;
                if (pos == 0)
                    parser.process(ptr, n);
                else
                    parser.process_append(ptr, n);
            }
            total += elapsed(start);
            check(parser.isfinish && !parser.iserror, "storage frame failed");
        };
        if (request)
        {
            http::rpc_parse rpc;
            rpc.peer = std::make_shared<http::httppeer>();
            feed(rpc);
            auto start = Clock::now();
            if (file)
                verify_file(rpc.peer->files["tempraw"]["tempfile"].to_string(), body);
            else
                check(rpc.peer->rawcontent == body, "raw body mismatch");
            verify += elapsed(start);
        }
        else
        {
            auto rpc = std::make_shared<http::rpc_client>();
            feed(*rpc);
            auto start = Clock::now();
            check(rpc->page.isfile == file, "response storage mismatch");
            if (file)
                verify_file(rpc->page.tempfile, body);
            else
                check(rpc->page.content == body, "response mismatch");
            verify += elapsed(start);
        }
    }
    std::cout << "storage," << (request ? "request" : "response") << ',' << bytes << ',' << round << ',' << count
              << ",0," << total / count << ',' << block << ",,,," << (file ? bytes : 0) << ',' << verify / count << ",,,,\n";
}

std::string hex(std::string_view s)
{
    constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (unsigned char c : s)
    {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

struct Exchange
{
    std::string request;
    std::string reply;
};

// Transparent, single-exchange relay. Capture both directions before timing
// so the pipeline uses the actual client's encoding and server's response.
Exchange capture(asio::io_context &io, tcp::endpoint endpoint, const std::string &body)
{
    tcp::acceptor relay(io, {loopback, 0});
    auto rpc = std::make_shared<http::rpc_client>();
    rpc->set_url("http://127.0.0.1:" + std::to_string(relay.local_endpoint().port()) + "/rpc_bench_echo");
    rpc->content = body;
    auto client = std::async(std::launch::async, [&] { rpc->send(); });
    auto incoming = relay.accept();
    tcp::socket server(io);
    server.connect(endpoint);
    auto receive = [](tcp::socket &socket, auto &parser) {
        std::string wire;
        std::array<unsigned char, 16384> buf;
        while (!parser.isfinish)
        {
            auto n = asio::read(socket, asio::buffer(buf), asio::transfer_at_least(wire.empty() ? 9 : 1));
            parser.offsetnum = 0;
            if (wire.empty())
                parser.process(buf.data(), static_cast<unsigned>(n));
            else
                parser.process_append(buf.data(), static_cast<unsigned>(n));
            check(!parser.iserror, "invalid wire frame");
            wire.append(reinterpret_cast<const char *>(buf.data()), n);
        }
        return wire;
    };
    http::rpc_parse input;
    input.peer = std::make_shared<http::httppeer>();
    Exchange exchange;
    exchange.request = receive(incoming, input);
    if (body.size() > 16384)
        verify_file(input.peer->files["tempraw"]["tempfile"].to_string(), body);
    else
        check(input.peer->rawcontent == body, "request mismatch");
    asio::write(server, asio::buffer(exchange.request));
    auto decoded = std::make_shared<http::rpc_client>();
    exchange.reply = receive(server, *decoded);
    asio::write(incoming, asio::buffer(exchange.reply));
    client.get();
    check(rpc->isfinish && !rpc->iserror && rpc->page.status_code == 200 && rpc->page.content == body,
          "server echo mismatch");
    return exchange;
}

void pipeline(asio::io_context &io, tcp::endpoint endpoint, unsigned round, std::string_view mode,
              const Exchange &first, unsigned bytes, const Exchange &second)
{
    tcp::socket a(io), b(io);
    a.connect(endpoint);
    a.set_option(tcp::no_delay(true));
    if (mode == "two")
    {
        b.connect(endpoint);
        b.set_option(tcp::no_delay(true));
    }
    auto &small = b.is_open() ? b : a;
    std::string buf(std::max(first.reply.size(), second.reply.size()), '\0');
    auto read = [&](tcp::socket &socket, const Exchange &frame) {
        asio::read(socket, asio::buffer(buf.data(), frame.reply.size()));
        check(std::string_view(buf.data(), frame.reply.size()) == frame.reply, "out-of-order or incorrect response");
    };
    unsigned count = bytes > 16384 ? 20 : 300;
    double delay = 0, from_arrival = 0;
    auto start = Clock::now();
    for (unsigned i = 0; i < count; ++i)
    {
        auto arrival = Clock::now(); // both requests become ready together
        asio::write(a, asio::buffer(first.request));
        if (mode == "serial")
            read(a, first);
        auto sent = Clock::now();
        asio::write(small, asio::buffer(second.request));
        if (mode == "pipeline")
            read(a, first);
        read(small, second);
        auto received = Clock::now();
        delay += std::chrono::duration<double, std::micro>(received - sent).count();
        from_arrival += std::chrono::duration<double, std::micro>(received - arrival).count();
        if (mode == "two")
            read(a, first);
    }
    std::cout << "pipeline," << mode << ',' << bytes << ',' << round << ',' << count << ',' << (b.is_open() ? 2 : 1)
              << ',' << elapsed(start) / count << ",,,,,,," << delay / count << ',' << from_arrival / count << ",,\n";
}
} // namespace

int main(int argc, char **argv)
try
{
    unsigned port = argc > 1 ? std::stoul(argv[1]) : 0;
    std::string_view mode = argc > 2 ? argv[2] : "all";
    unsigned repeats = argc > 3 ? std::stoul(argv[3]) : 3;
    std::filesystem::path certs = argc > 4 ? argv[4] : "";
    check(port <= 65535 && repeats && (mode == "all" || mode == "write" || mode == "read" || mode == "storage" || mode == "spill" ||
          (port && (mode == "pipeline" || mode == "wire"))),
          "usage: rpc_experiments [PORT [all|write|read|storage|spill|pipeline|wire [REPEATS [CERT_DIR]]]]");
#ifndef _WIN32
    ::umask(0077);
#endif
    auto io = std::make_shared<asio::io_context>();
    http::get_client_context_obj(io);
    http::get_server_global_var().temp_path = "./";
    std::cout << "test,mode,body_B,round,count,connections,mean_us,block_B,reads,staging_B,concat_B,file_B,verify_us,second_us,second_total_us,request_hex,response_hex\n";
    for (unsigned r = 1; r <= repeats; ++r)
    {
        if (mode == "spill")
        {
            constexpr std::string_view sinks[] = {"memory", "file", "buffered"};
            for (unsigned bytes : {65536, 1048576})
                for (unsigned i = 0; i < std::size(sinks); ++i)
                    spill(r, bytes, sinks[(i + r - 1) % std::size(sinks)]);
            continue;
        }
        for (unsigned bytes : {64, 16384, 65536})
        {
            auto body = payload(bytes);
            if (mode == "all" || mode == "write")
            {
                constexpr std::string_view variants[] = {"append", "reserve", "retain", "gather", "split"};
                for (unsigned i = 0; i < std::size(variants); ++i)
                    compare(*io, certs, r, body, variants[(i + r - 1) % std::size(variants)]);
            }
            if ((mode == "all" || mode == "read") && bytes > 64)
            {
                for (unsigned block : {2048, 16384, 65536})
                    compare(*io, certs, r, body, "append", block);
                compare(*io, certs, r, body, "reserve", 16384);
                compare(*io, certs, r, body, "retain", 16384);
            }
        }
        if (mode == "all" || mode == "storage")
        {
            for (unsigned block : {2048, 16384, 65536})
            {
                for (unsigned bytes : {16384, 16385, 1048576})
                    storage(r, bytes, block, true);
                for (unsigned bytes : {16777216, 16777217})
                    storage(r, bytes, block, false);
            }
        }
    }
    if (port && (mode == "all" || mode == "wire" || mode == "pipeline"))
    {
        tcp::endpoint endpoint(loopback, static_cast<unsigned short>(port));
        auto small = capture(*io, endpoint, payload(16));
        std::cout << "wire,echo,16,1,1,2,,,,,,,,,," << hex(small.request) << ',' << hex(small.reply) << '\n';
        if (mode != "wire")
        {
            for (unsigned bytes : {64, 1048576})
            {
                auto first = capture(*io, endpoint, payload(bytes));
                for (unsigned r = 1; r <= repeats; ++r)
                    for (auto variant : {"serial", "pipeline", "two"})
                        pipeline(*io, endpoint, r, variant, first, bytes, small);
            }
        }
    }
    return 0;
}
catch (const std::exception &error)
{
    std::cerr << "rpc_experiments: " << error.what() << '\n';
    return 1;
}
