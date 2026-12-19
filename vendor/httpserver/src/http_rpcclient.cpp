/**
 *  @copyright copyright 2026, huang ziquan  All rights reserved.
 *  @author huang ziquan
 *  @author 黄自权
 *  @file http rpc client.cpp
 *  @date 2026-05-10
 *
 *  http rpc client file
 *
 *
 */
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include "server_localvar.h"
#include "http_rpcclient.h"
#include "client_context.h"
#include "rpc_wire.h"

namespace http
{
namespace
{
constexpr std::size_t rpc_read_size = 16 * 1024;

// 去掉 header name / value 里的 CR / LF，保持既有请求头语义。
std::string strip_crlf(std::string s)
{
    s.erase(std::remove_if(s.begin(), s.end(), [](unsigned char c) { return c == '\r' || c == '\n'; }), s.end());
    return s;
}

void discard_rpc_file(rpc_client &client);

class rpc_reader
{
  public:
    explicit rpc_reader(rpc_client &client) : lock(client.socket_read_lock)
    {
        if (lock.test_and_set())
            throw std::logic_error("RPC client already has a reader");
    }
    ~rpc_reader() { lock.clear(); }

  private:
    std::atomic_flag &lock;
};

// connect 只建连，也保留对线格式长度的拒绝，不再构造整条请求后丢弃。
void check_request_lengths(const rpc_client &client)
{
    if (client.host.size() > 0xFFFF || client.content_type.size() > 0xFFFF || client.content.size() > 0xFFFFFFFFFFULL ||
        std::any_of(client.parameter.begin(), client.parameter.end(), [](const auto &param) { return param.value.size() > 0xFFFF; }))
        throw std::length_error("RPC request field too large");
}

std::array<asio::const_buffer, 2> encode_request(const rpc_client &client, std::string &header,
                                               std::optional<std::string_view> request)
{
    if (request)
        return {asio::buffer(*request), asio::const_buffer{}};

    header.append("rpc ");
    header.append(client.url);
    header.push_back('\n');
    const std::string_view type = client.content_type.empty() ? std::string_view("text/html") : std::string_view(client.content_type);
    if (!rpc_wire::append_kv(header, "HOST", client.host) || !rpc_wire::append_size(header, client.content.size()) ||
        !rpc_wire::append_kv(header, "type", type))
        throw std::length_error("RPC request field too large");
    for (const auto &param : client.parameter)
    {
        if (!rpc_wire::append_kv(header, param.name, param.value))
            throw std::length_error("RPC request field too large");
    }
    header.push_back('\n');
    return {asio::buffer(header), asio::buffer(client.content)};
}
}// namespace

rpc_client::rpc_client() : uprawfile(nullptr, std::fclose), strand_(asio::make_strand(*(get_client_context_obj().ioc))) {}

rpc_client::~rpc_client()
{
    discard_rpc_file(*this);
    std::free(data);
}

void rpc_client::set_header(std::string_view name, std::string_view value)
{
    parameter.push_back({strip_crlf(std::string(name)), strip_crlf(std::string(value))});
}

void rpc_client::set_host(std::string_view name)
{
    host = name;
}

void rpc_client::set_url(std::string_view name)
{
    if (!name.starts_with("http://") && !name.starts_with("https://"))
    {
        url = name;
        return;
    }
    isssl = name.starts_with("https://");
    name.remove_prefix(isssl ? 8 : 7);
    const auto slash     = name.find('/');
    const auto authority = name.substr(0, slash);
    const auto colon     = authority.find(':');
    host                 = authority.substr(0, colon);
    port                 = 0;
    if (colon != std::string_view::npos)
    {
        const auto service = authority.substr(colon + 1);
        const auto end     = service.data() + service.size();
        const auto parsed  = std::from_chars(service.data(), end, port);
        if (parsed.ec != std::errc{} || parsed.ptr != end || port > 65535)
            host.clear();
    }
    url = slash == std::string_view::npos ? std::string_view("/") : name.substr(slash);
}

void rpc_client::arm_timeout()
{
    if (exptime == 0)
    {
        disarm_timeout();
        return;
    }

    reset_timeout();
    if (!deadline_socket_)
    {
        auto &context = get_client_context_obj();
        {
            std::lock_guard lock(deadline_mutex_);
            deadline_socket_ = isssl ? sslsock->next_layer().native_handle() : sock->native_handle();
        }
        context.add_timeout_list(context.rpc_timeout_lists, shared_from_this());
    }
}

void rpc_client::disarm_timeout()
{
    if (!deadline_socket_)
        return;
    {
        std::lock_guard lock(deadline_mutex_);
        timeout_end.store(0);
        deadline_socket_.reset();
    }
    auto &context = get_client_context_obj();
    context.remove_timeout_list(context.rpc_timeout_lists, weak_from_this().lock());
}

void rpc_client::expire_if_due(unsigned int now)
{
    // 共享扫描已释放列表锁。重查本次读的截止时间，避免把上一请求的到期事件
    // 用到新请求。只 shutdown 底层 TCP，收发方在同一把锁下摘掉句柄后才能 close。
    std::lock_guard lock(deadline_mutex_);
    const auto deadline = get_timeout();
    if (deadline_socket_ && deadline && deadline < now)
    {
        timed_out_ = true;
        timeout_end.store(0);
        ::shutdown(*deadline_socket_, asio::ip::tcp::socket::shutdown_both);
    }
}

void rpc_client::close_connect()
{
    disarm_timeout();
    asio::error_code ignored;
    if (sslsock)
        sslsock->next_layer().close(ignored);
    if (sock)
        sock->close(ignored);
    sslsock.reset();
    ssl_context.reset();
    sock.reset();
    connected_host_.clear();
    connected_port_ = 0;
    isclose         = true;
}

void rpc_client::reset()
{
    if (iserror || iswait_exit || timed_out_ || (isbody && !isfinish))
        close_connect();
    discard_rpc_file(*this);
    page             = {};
    iserror          = false;
    iswait_exit      = false;
    isclose          = false;
    isbody           = false;
    isfinish         = false;
    timed_out_       = false;
    has_size_        = false;
    chunk_head_high  = false;
    chunk_head_byte  = 0;
    cur_process_type = 0;
    offsetnum        = 0;
    val_size         = 0;
    content_size     = 0;
    kv_num           = 0;
    kv_bytes         = 0;
    read_key.clear();
    read_value.clear();
    error_msg.clear();
    ec.clear();
}

void rpc_client::fail(std::string message)
{
    close_connect();
    discard_rpc_file(*this);
    iserror     = true;
    isfinish    = false;
    iswait_exit = timed_out_;
    error_msg   = timed_out_ ? "RPC timeout" : std::move(message);
    page        = {};
}

void rpc_client::prepare()
{
    reset();
    timeout(exptime);
    if (!port)
        port = isssl ? 443 : 80;
    if (host.empty() || port > 65535)
        throw std::invalid_argument("invalid RPC endpoint");
}

bool rpc_client::reusable() const
{
    if (connected_host_ != host || connected_port_ != port || timed_out_)
        return false;
    return isssl ? sslsock && sslsock->next_layer().is_open() : sock && sock->is_open();
}

asio::ip::tcp::socket &rpc_client::new_socket()
{
    close_connect();
    isclose         = false;
    connected_host_ = host;
    connected_port_ = port;
    if (!isssl)
    {
        sock = std::make_shared<asio::ip::tcp::socket>(strand_);
        return *sock;
    }

    ssl_context = std::make_shared<asio::ssl::context>(asio::ssl::context::tls_client);
    ssl_context->set_default_verify_paths();
    ssl_context->set_verify_mode(asio::ssl::verify_peer);
    ssl_context->set_verify_callback(asio::ssl::host_name_verification(host));
    sslsock = std::make_shared<asio::ssl::stream<asio::ip::tcp::socket>>(strand_, *ssl_context);
    if (!SSL_set_tlsext_host_name(sslsock->native_handle(), host.c_str()))
        throw std::runtime_error("cannot set RPC TLS server name");
    return sslsock->next_layer();
}

void rpc_client::open()
{
    auto &socket = new_socket();
    asio::ip::tcp::resolver resolver(strand_);
    auto endpoints = resolver.resolve(host, std::to_string(port));
    asio::connect(socket, endpoints);
    arm_timeout();
    if (isssl)
    {
        socket.set_option(asio::ip::tcp::no_delay(true));
        sslsock->handshake(asio::ssl::stream_base::client);
    }
}

asio::awaitable<void> rpc_client::async_open()
{
    auto &socket = new_socket();
    asio::ip::tcp::resolver resolver(strand_);
    auto endpoints = co_await resolver.async_resolve(host, std::to_string(port), asio::use_awaitable);
    co_await asio::async_connect(socket, endpoints, asio::use_awaitable);
    arm_timeout();
    if (isssl)
    {
        socket.set_option(asio::ip::tcp::no_delay(true));
        co_await sslsock->async_handshake(asio::ssl::stream_base::client, asio::use_awaitable);
    }
}

bool rpc_client::connect(std::string_view rpcurl, unsigned int time_out_num)
{
    set_url(rpcurl);
    timeout(time_out_num);
    return connect();
}

bool rpc_client::connect()
{
    rpc_reader reader(*this);
    try
    {
        prepare();
        check_request_lengths(*this);
        open();
        return true;
    }
    catch (const std::exception &e)
    {
        fail(e.what());
        return false;
    }
}

asio::awaitable<bool> rpc_client::async_connect(std::string_view rpcurl, unsigned int time_out_num)
{
    set_url(rpcurl);
    timeout(time_out_num);
    return async_connect();
}

asio::awaitable<bool> rpc_client::async_connect()
{
    return async_start(shared_from_this());
}

asio::awaitable<bool> rpc_client::async_start(std::shared_ptr<rpc_client>)
{
    rpc_reader reader(*this);
    try
    {
        prepare();
        check_request_lengths(*this);
        co_await async_open();
        co_return true;
    }
    catch (const std::exception &e)
    {
        fail(e.what());
        co_return false;
    }
}

bool rpc_client::init_https_sock()
{
    isssl = true;
    return connect();
}

bool rpc_client::init_http_sock()
{
    isssl = false;
    return connect();
}

asio::awaitable<bool> rpc_client::async_init_https_sock()
{
    isssl = true;
    return async_connect();
}

asio::awaitable<bool> rpc_client::async_init_http_sock()
{
    isssl = false;
    return async_connect();
}

void rpc_client::send() { exchange(isssl, std::nullopt); }
void rpc_client::send_data(std::string_view frame) { exchange(false, frame); }
void rpc_client::ssl_send_data(std::string_view frame) { exchange(true, frame); }
asio::awaitable<void> rpc_client::async_send() { return async_exchange(shared_from_this(), isssl, std::nullopt); }
asio::awaitable<void> rpc_client::async_send_data(std::string_view frame) { return async_exchange(shared_from_this(), false, frame); }
asio::awaitable<void> rpc_client::async_ssl_send_data(std::string_view frame) { return async_exchange(shared_from_this(), true, frame); }

void rpc_client::consume(const unsigned char *buffer, unsigned int size, bool first)
{
    if (!size)
        throw std::runtime_error("incomplete RPC response");
    if (first)
        process(buffer, size);
    else
        process_append(buffer, size);
    if (iserror)
        throw std::runtime_error(error_msg.empty() ? "invalid RPC response" : error_msg);
    if (isfinish)
    {
        // 每条连接只有一条在途请求，响应之后多余的字节不能留给下一次调用。
        if (offsetnum != size)
        {
            isfinish = false;
            throw std::runtime_error("unexpected bytes after RPC response");
        }
        if (!(durtime && (dur_time_loop_fun || async_dur_time_loop_fun)))
            disarm_timeout();
        if (timed_out_)
        {
            isfinish = false;
            throw std::runtime_error("RPC timeout");
        }
    }
}

void rpc_client::exchange(bool tls, std::optional<std::string_view> request)
{
    rpc_reader reader(*this);
    try
    {
        isssl = tls;
        prepare();
        std::string header;
        const auto buffers = encode_request(*this, header, request);

        if (!reusable())
            open();
        arm_timeout();
        const auto sent = isssl ? asio::write(*sslsock, buffers) : asio::write(*sock, buffers);
        if (sent != asio::buffer_size(buffers))
            throw std::runtime_error("incomplete RPC write");

        unsigned char buffer[rpc_read_size];
        for (bool first = true; !isfinish; first = false)
        {
            if (exptime)
                reset_timeout();
            const auto n = isssl ? sslsock->read_some(asio::buffer(buffer)) : sock->read_some(asio::buffer(buffer));
            consume(buffer, static_cast<unsigned int>(n), first);
        }
    }
    catch (const std::exception &e)
    {
        fail(e.what());
    }
    catch (...)
    {
        fail("RPC response handler failed");
        throw;
    }
}

asio::awaitable<void> rpc_client::async_exchange(std::shared_ptr<rpc_client>, bool tls, std::optional<std::string_view> request)
{
    rpc_reader reader(*this);
    try
    {
        isssl = tls;
        prepare();
        // 头留在协程帧中，正文由协程持有的 rpc_client 拥有，直到整组 buffer 写完。
        std::string header;
        const auto buffers = encode_request(*this, header, request);

        if (!reusable())
            co_await async_open();
        arm_timeout();
        std::size_t sent;
        if (isssl)
            sent = co_await asio::async_write(*sslsock, buffers, asio::use_awaitable);
        else
            sent = co_await asio::async_write(*sock, buffers, asio::use_awaitable);
        if (sent != asio::buffer_size(buffers))
            throw std::runtime_error("incomplete RPC write");

        unsigned char buffer[rpc_read_size];
        for (bool first = true; !isfinish; first = false)
        {
            if (exptime)
                reset_timeout();
            std::size_t n;
            if (isssl)
                n = co_await sslsock->async_read_some(asio::buffer(buffer), asio::use_awaitable);
            else
                n = co_await sock->async_read_some(asio::buffer(buffer), asio::use_awaitable);
            consume(buffer, static_cast<unsigned int>(n), first);
        }
    }
    catch (const std::exception &e)
    {
        fail(e.what());
    }
    catch (...)
    {
        fail("RPC response handler failed");
        throw;
    }
}

namespace
{
// 0 是 KV 的起始状态，状态行可能在任意字节处分段。
constexpr unsigned char rpc_status_line = 20;

void discard_rpc_file(rpc_client &client)
{
    // 完成的文件归调用方；只有未完成的文件随请求失败或析构回收。
    if (!client.page.isfile || client.isfinish)
        return;
    client.uprawfile.reset();
    if (std::remove(client.page.tempfile.c_str()) != 0)
    {
        DEBUG_LOG("failed to remove incomplete RPC response file");
    }
    client.page.tempfile.clear();
    client.page.isfile = false;
}

void consume_rpc_body(rpc_client &client, const unsigned char *buffer, unsigned int readnum)
{
    auto &page = client.page;
    const unsigned int n = static_cast<unsigned int>(std::min<unsigned long long>(readnum - client.offsetnum, page.read_size));
    const auto *data = buffer + client.offsetnum;
    if (!page.isfile && page.page_size <= CONST_RPC_BODY_MEM_LIMIT && page.content.size() + n <= CONST_RPC_BODY_MEM_LIMIT)
    {
        page.content.append(reinterpret_cast<const char *>(data), n);
    }
    else
    {
        if (!client.uprawfile)
        {
            client.uprawfile.reset(rpc_wire::open_temp_file(page.tempfile));
            if (!client.uprawfile)
            {
                client.iserror   = true;
                client.error_msg = "cannot create RPC response file";
                return;
            }
            page.isfile = true;
        }
        // 分块响应跨过内存阈值时先写出已收到的前缀，再追加本段。
        auto *file = client.uprawfile.get();
        if ((!page.content.empty() && std::fwrite(page.content.data(), 1, page.content.size(), file) != page.content.size()) ||
            std::fwrite(data, 1, n, file) != n)
        {
            client.iserror   = true;
            client.error_msg = "cannot write RPC response file";
            discard_rpc_file(client);
            return;
        }
        page.content.clear();
    }
    client.offsetnum += n;
    page.read_size -= n;
    page.content_length += n;
}

void finish_rpc_body(rpc_client &client)
{
    // stdio 最后一批缓冲数据可能在 fclose 时才写出。
    if (client.uprawfile && std::fclose(client.uprawfile.release()) != 0)
    {
        client.iserror   = true;
        client.error_msg = "cannot close RPC response file";
        discard_rpc_file(client);
        return;
    }
    if (client.page.ischunked && !client.page.isfile)
        client.page.content_length = client.page.content.size();
    client.isfinish = true;
}
}// namespace

void rpc_client::process_headkv()
{
    ++kv_num;
    kv_bytes += read_key.size() + read_value.size();
    if (kv_num > CONST_RPC_KV_MAX_ITEMS || kv_bytes > CONST_RPC_KV_MAX_BYTES)
    {
        iserror = true;
        return;
    }
    if (read_key == "cookie")
    {
        const auto sep = read_value.find('=');
        if (sep != std::string::npos && sep != 0)
            page.cookie.push_back({read_value.substr(0, sep), read_value.substr(sep + 1)});
    }
    else if (read_key == "type")
    {
        page.content_type = read_value;
    }
    else if (read_key == "chunk")
    {
        const bool active = !read_value.empty() && read_value != "none";
        if (page.ischunked || (active && has_size_))
        {
            iserror = true;
            return;
        }
        page.ischunked = active;
    }
    else if (read_key == "encode")
    {
        page.encode_type = read_value;
    }
    else if (read_key == "size")
    {
        if (has_size_ || page.ischunked || !rpc_wire::read_size(read_value, page.page_size))
        {
            iserror = true;
            return;
        }
        has_size_      = true;
        content_size   = static_cast<long long>(page.page_size);
        page.read_size = page.page_size;
    }
    else
    {
        page.header.push_back({read_key, read_value});
    }
}

void rpc_client::process_value(const unsigned char *buffer, unsigned int readnum)
{
    rpc_wire::process_value(*this, buffer, readnum);
}

void rpc_client::process(const unsigned char *buffer, unsigned int readnum)
{
    cur_process_type = rpc_status_line;
    process_append(buffer, readnum);
}

void rpc_client::process_append(const unsigned char *buffer, unsigned int readnum)
{
    offsetnum = 0;
    if (iserror || isfinish)
        return;

    if (cur_process_type == rpc_status_line)
    {
        while (offsetnum < readnum)
        {
            const auto c   = buffer[offsetnum++];
            const auto pos = read_value.size();
            if ((pos < 4 && c != "rpc "[pos]) ||
                (pos >= 4 && pos < 7 && (c < '0' || c > '9')) ||
                (pos == 7 && c != ' '))
            {
                error_msg = "header info error";
                iserror   = true;
                return;
            }
            if (c == '\n')
            {
                page.status_code = 100 * (read_value[4] - '0') + 10 * (read_value[5] - '0') + (read_value[6] - '0');
                page.status_msg.assign(read_value, 8);
                read_value.clear();
                cur_process_type = 0;
                break;
            }
            if (pos >= CONST_RPC_LINE_MAX)
            {
                error_msg = "RPC status line too long";
                iserror   = true;
                return;
            }
            read_value.push_back(c);
        }
        if (cur_process_type == rpc_status_line)
            return;
    }
    if (!isbody)
        process_parameter(buffer, readnum);
    if (iserror || !isbody)
        return;
    if (page.ischunked)
        process_body_chunk(buffer, readnum);
    else
        process_body(buffer, readnum);
}

void rpc_client::process_parameter(const unsigned char *buffer, unsigned int readnum)
{
    rpc_wire::process_parameter(*this, buffer, readnum, /*request=*/false);
}

void rpc_client::process_body_chunk(const unsigned char *buffer, unsigned int readnum)
{
    while (!iserror && !isfinish && offsetnum < readnum)
    {
        if (page.read_size == 0)
        {
            if (!chunk_head_high)
            {
                chunk_head_byte = buffer[offsetnum++];
                chunk_head_high = true;
                if (offsetnum == readnum)
                    return;
            }
            page.read_size  = (static_cast<unsigned int>(chunk_head_byte) << 8) | buffer[offsetnum++];
            chunk_head_high = false;
            if (page.read_size == 0)
            {
                finish_rpc_body(*this);
                return;
            }
            if (offsetnum == readnum)
                return;
        }
        consume_rpc_body(*this, buffer, readnum);
        if (!iserror && chunk_process)
            chunk_process(shared_from_this());
    }
}

void rpc_client::process_body(const unsigned char *buffer, unsigned int readnum)
{
    if (iserror || isfinish)
        return;
    if (page.read_size > 0 && offsetnum < readnum)
        consume_rpc_body(*this, buffer, readnum);
    if (!iserror && page.read_size == 0)
        finish_rpc_body(*this);
}


// 使用低层 API 后，响应边界由调用方掌握。后续高层请求不能假定连接里已无残帧。
void rpc_client::check_raw_io()
{
    if (iserror || iswait_exit || isclose || timed_out_ ||
        (isssl ? !sslsock || !sslsock->next_layer().is_open() : !sock || !sock->is_open()))
        throw std::runtime_error("RPC socket is not connected");
    connected_port_ = 0;
    arm_timeout();
}

unsigned int rpc_client::write(unsigned char *buffer, unsigned int size)
{
    return write(std::string_view(reinterpret_cast<const char *>(buffer), size));
}

unsigned int rpc_client::write(std::string_view value)
{
    try
    {
        check_raw_io();
        const auto n = isssl ? asio::write(*sslsock, asio::buffer(value)) : asio::write(*sock, asio::buffer(value));
        if (n != value.size())
            throw std::runtime_error("incomplete RPC write");
        return static_cast<unsigned int>(n);
    }
    catch (const std::exception &e)
    {
        fail(e.what());
        return 0;
    }
}

asio::awaitable<unsigned int> rpc_client::async_write(unsigned char *buffer, unsigned int size)
{
    return async_write(std::string_view(reinterpret_cast<const char *>(buffer), size));
}

asio::awaitable<unsigned int> rpc_client::async_write(std::string_view value)
{
    return async_transmit(shared_from_this(), value);
}

asio::awaitable<unsigned int> rpc_client::async_transmit(std::shared_ptr<rpc_client>, std::string_view value)
{
    try
    {
        check_raw_io();
        std::size_t n;
        if (isssl)
            n = co_await asio::async_write(*sslsock, asio::buffer(value), asio::use_awaitable);
        else
            n = co_await asio::async_write(*sock, asio::buffer(value), asio::use_awaitable);
        if (n != value.size())
            throw std::runtime_error("incomplete RPC write");
        co_return static_cast<unsigned int>(n);
    }
    catch (const std::exception &e)
    {
        fail(e.what());
        co_return 0;
    }
}

unsigned int rpc_client::read(std::string &buffer)
{
    return read(reinterpret_cast<unsigned char *>(buffer.data()), static_cast<unsigned int>(buffer.size()));
}

unsigned int rpc_client::read(unsigned char *buffer, unsigned int size)
{
    rpc_reader reader(*this);
    try
    {
        check_raw_io();
        const auto n = isssl ? sslsock->read_some(asio::buffer(buffer, size)) : sock->read_some(asio::buffer(buffer, size));
        return static_cast<unsigned int>(n);
    }
    catch (const std::exception &e)
    {
        fail(e.what());
        return 0;
    }
}

asio::awaitable<unsigned int> rpc_client::async_read(std::string &buffer)
{
    return async_read(reinterpret_cast<unsigned char *>(buffer.data()), static_cast<unsigned int>(buffer.size()));
}

asio::awaitable<unsigned int> rpc_client::async_read(unsigned char *buffer, unsigned int size)
{
    return async_receive(shared_from_this(), buffer, size);
}

asio::awaitable<unsigned int> rpc_client::async_receive(std::shared_ptr<rpc_client>, unsigned char *buffer, unsigned int size)
{
    rpc_reader reader(*this);
    try
    {
        check_raw_io();
        std::size_t n;
        if (isssl)
            n = co_await sslsock->async_read_some(asio::buffer(buffer, size), asio::use_awaitable);
        else
            n = co_await sock->async_read_some(asio::buffer(buffer, size), asio::use_awaitable);
        co_return static_cast<unsigned int>(n);
    }
    catch (const std::exception &e)
    {
        fail(e.what());
        co_return 0;
    }
}

void rpc_client::run_loop()
{
    auto self = shared_from_this();
    if (!data)
        data = static_cast<unsigned char *>(std::malloc(512));
    if (!data)
    {
        fail("read buffer alloc failed");
        return;
    }
    try
    {
        while (!iserror && !isclose)
        {
            const auto n = read(data, 512);
            if (!n)
                return;
            if (run_loop_fun)
                run_loop_fun(self, n);
            else if (async_run_loop_fun)
                asio::co_spawn(strand_, [self, n]() { return self->async_run_loop_fun(self, n); }, asio::detached);
            else
                return;
        }
    }
    catch (const std::exception &e)
    {
        fail(e.what());
    }
}

asio::awaitable<void> rpc_client::async_run_loop()
{
    return async_loop(shared_from_this());
}

asio::awaitable<void> rpc_client::async_loop(std::shared_ptr<rpc_client> self)
{
    if (!data)
        data = static_cast<unsigned char *>(std::malloc(512));
    if (!data)
    {
        fail("read buffer alloc failed");
        co_return;
    }
    try
    {
        while (!iserror && !isclose)
        {
            const auto n = co_await async_read(data, 512);
            if (!n)
                co_return;
            if (run_loop_fun)
                run_loop_fun(self, n);
            else if (async_run_loop_fun)
                co_await async_run_loop_fun(self, n);
            else
                co_return;
        }
    }
    catch (const std::exception &e)
    {
        fail(e.what());
    }
}
}// namespace http
