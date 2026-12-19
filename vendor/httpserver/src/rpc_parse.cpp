/**
 *  @copyright copyright 2026, huang ziquan  All rights reserved.
 *  @author huang ziquan
 *  @author 黄自权
 *  @file rpc_parse.cpp
 *  @date 2026-05-06
 *
 *  http rpc parse file
 *
 *
 */
#include "rpc_parse.h"
#include "rpc_wire.h"
#include <cstdio>

namespace http
{

namespace
{
// KV 行以 0x0A 分隔：键或值里带 CR/LF 就是在响应帧里多写一行头
bool is_one_line(const std::string &s)
{
    for (unsigned char c : s)
    {
        if (c == 0x0A || c == 0x0D)
        {
            return false;
        }
    }
    return true;
}

// 请求行/查询串不允许 NUL 与控制字符（日志、SQL、文件路径注入面）。
// 不做 %XX 解码：保住现有 RPC 客户端把 %XX 原样传参的语义。
bool is_clean_kv(const std::string &s)
{
    for (unsigned char c : s)
    {
        if (c < 0x20 || c == 0x7f)
        {
            return false;
        }
    }
    return true;
}

// 临时观测（N4-b 评估用）：只认「% + 两位合法 hex」，不把 100% / %zz 算进去。
// 确认业务流量里有没有真正的 percent-encoding 之后，连同调用处的日志一起删除。
int hexval(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

bool is_pct_encoded(std::string_view s)
{
    for (size_t i = 0; i + 2 < s.size(); ++i)
    {
        if (s[i] == '%' &&
            hexval(static_cast<unsigned char>(s[i + 1])) >= 0 &&
            hexval(static_cast<unsigned char>(s[i + 2])) >= 0)
        {
            return true;
        }
    }
    return false;
}
}// namespace

rpc_parse::rpc_parse() : uprawfile(nullptr, std::fclose) { iserror = false; }
rpc_parse::~rpc_parse()
{
    discard_temp_file();
}
void rpc_parse::discard_temp_file()
{
    if (uprawfile)
    {
        uprawfile.reset();
        std::remove(read_temp_file.c_str());
    }
    read_temp_file.clear();
}
void rpc_parse::set_chunk(bool c)
{
    ischunked = c;
}
void rpc_parse::reset()
{
    isfinish         = false;
    isbegin          = false;
    isbody           = false;
    iserror          = false;
    cur_process_type = 0;
    offsetnum        = 0;
    val_size         = 0;
    body_size        = 0;
    content_size     = 0;
    body_sub         = 0;
    line_bytes       = 0;
    kv_num           = 0;
    kv_bytes         = 0;
    has_host         = false;
    has_size         = false;
    ischunked        = false;
    is_send          = false;

    read_key.clear();
    read_value.clear();
    raw_target.clear();
    discard_temp_file();
    status_msg.clear();
    send_content.clear();
    // 保留容量给 keep-alive 的下一次响应；只在超大响应后按阈值回收
    if (send_content.capacity() > CONST_PEER_BUFFER_SHRINK_SIZE)
    {
        send_content.shrink_to_fit();
    }
}
void rpc_parse::process_headkv()
{
    kv_num++;
    kv_bytes += read_key.size() + read_value.size();
    if (kv_num > CONST_RPC_KV_MAX_ITEMS || kv_bytes > CONST_RPC_KV_MAX_BYTES)
    {
        // KV 段条数/总字节超限：按协议错误处理
        iserror = true;
        return;
    }

    // 除 size 外（其值是 body 长度的大端二进制），其余头的 value 必须是文本
    if (!(read_key.size() == 4 && read_key == "size"))
    {
        for (unsigned int i = 0; i < read_value.size(); i++)
        {
            unsigned char c = read_value[i];
            if (c != 0x09 && (c < 0x20 || c > 0x7E))
            {
                iserror = true;
                return;
            }
        }
    }

    if (read_key.size() == 4 && read_key == "HOST")
    {
        if (has_host)
        {
            // 保留字重复：按协议错误处理
            iserror = true;
            return;
        }
        // 严格域名白名单：host 值后续可能被拼进文件路径，
        // 跟 HTTP/1 getheaderhost / HTTP/2 header_host_process 保持同一口径，
        // 只允许 [0-9a-zA-Z.-]，非法字符直接按协议错误断连。
        for (unsigned int i = 0; i < read_value.size(); i++)
        {
            unsigned char c = read_value[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') || c == '.' || c == '-'))
            {
                iserror = true;
                return;
            }
        }
        has_host   = true;
        peer->host = read_value;
    }
    else if (read_key.size() == 6 && read_key == "cookie")
    {
        read_key.clear();
        unsigned int i = 0;
        for (; i < read_value.size(); i++)
        {
            if (read_value[i] == '=')
            {
                break;
            }
            read_key.push_back(read_value[i]);
        }

        if (read_key.empty())
        {
            //ignore
            return;
        }

        if (i < read_value.size() && read_value[i] == '=')
        {
            i++;
            if (i < read_value.size())
            {
                peer->cookie[read_key] = read_value.substr(i);
            }
            else
            {
                //empty
                peer->cookie[read_key] = "";
            }
        }
    }
    else if (read_key.size() == 4 && read_key == "size")
    {
        if (has_size)
        {
            // 保留字重复：按协议错误处理
            iserror = true;
            return;
        }
        has_size = true;
        unsigned long long v = 0;
        if (!rpc_wire::read_size(read_value, v))
        {
            iserror = true;
            return;
        }
        body_size    = static_cast<long long>(v);
        content_size = body_size;
        body_sub     = body_size;
    }
    else
    {
        peer->post[read_key] = read_value;
    }
}
void rpc_parse::process_value(const unsigned char *buffer, unsigned int readnum)
{
    rpc_wire::process_value(*this, buffer, readnum);
}

void rpc_parse::process_parameter(const unsigned char *buffer, unsigned int readnum)
{
    rpc_wire::process_parameter(*this, buffer, readnum, /*request=*/true);
}

void rpc_parse::process(const unsigned char *buffer, unsigned int readnum)
{
    isbegin = true;
    peer->querystring = {};
    peer->pathinfos.clear();
    peer->url.clear();
    peer->urlpath.clear();
    peer->sendfilename.clear();
    read_key.clear();
    read_value.clear();
    raw_target.clear();
    line_bytes       = 0;
    kv_num           = 0;
    kv_bytes         = 0;
    has_host         = false;
    has_size         = false;
    cur_process_type = 19;

    process_append(buffer, readnum);
}

// 请求行跨段解析：'rpc ' 之后、0x0A 之前的字节逐字节处理，跨段时状态与临时串保留，
// 下一段由 process_append 分发回来续传。
// 20=路径段中，21=查询 key 中，22=查询 value 中；查询串按 & 分字段，字段没有 '=' 就整段丢弃。
void rpc_parse::process_line(const unsigned char *buffer, unsigned int readnum)
{
    for (; offsetnum < readnum; offsetnum++)
    {
        unsigned char c = buffer[offsetnum];

        if (c == 0x0A)
        {
            if (cur_process_type == 22 && !read_key.empty())
            {
                // "?x=" 空值也是合法参数（RFC 3986 §3.4），与 '&' 分隔处的落法一致
                if (!is_clean_kv(read_key) || !is_clean_kv(read_value))
                {
                    iserror = true;
                    return;
                }
                peer->get[read_key] = read_value;
                read_key.clear();
            }
            else if (cur_process_type == 20)
            {
                read_key.clear();
            }
            else if (!read_key.empty())
            {
                // 21 态行尾悬空 key（"?x" 无 '=' 形态）：keyless 字段，直接丢弃；
                // 不再落进 pathinfos，避免污染 sendfilename 与路由前缀匹配
                read_key.clear();
            }
            read_value.clear();

            const std::size_t query_pos = raw_target.find('?');
            const std::size_t path_size = query_pos == std::string::npos ? raw_target.size() : query_pos;
            const std::string_view raw_path(raw_target.data(), path_size);
            if (!build_urlpath(raw_path, peer->urlpath, peer->pathinfos))
            {
                iserror = true;
                return;
            }
            peer->url = raw_target;
            if (query_pos != std::string::npos)
            {
                peer->querystring = std::string_view(peer->url).substr(query_pos + 1);
            }
            peer->isfile = !peer->pathinfos.empty() &&
                           peer->pathinfos.back().find('.') != std::string::npos;

            // 临时观测：统计业务流量里是否出现合法 %XX，确认完删除。
            // 会打印原始 query，仅用于测试环境（含敏感参数时注意脱敏）。
            if (is_pct_encoded(peer->querystring))
            {
                std::fprintf(stderr, "rpc pct query: %s?%.*s\n",
                             peer->urlpath.c_str(),
                             (int)peer->querystring.size(), peer->querystring.data());
            }

            offsetnum++;
            cur_process_type = 0;
            after_line(buffer, readnum);
            return;
        }

        raw_target.push_back(static_cast<char>(c));
        if (++line_bytes > CONST_RPC_LINE_MAX)
        {
            iserror = true;
            return;
        }

        if (cur_process_type == 22)
        {
            if (c == '&')
            {
                if (!read_key.empty())
                {
                    if (!is_clean_kv(read_key) || !is_clean_kv(read_value))
                    {
                        iserror = true;
                        return;
                    }
                    peer->get[read_key] = read_value;
                }
                read_value.clear();
                read_key.clear();
                cur_process_type = 21;
                continue;
            }
            read_value.push_back(c);
            continue;
        }

        if (cur_process_type == 20)
        {
            if (c == '?')
            {
                read_key.clear();
                cur_process_type = 21;
                continue;
            }
            if (c == '/')
            {
                read_key.clear();
                continue;
            }
            read_key.push_back(c);
            continue;
        }

        // 21：查询 key（'&' 是字段分隔符：此刻还没 '='，本段是 keyless 字段，丢弃；
        // '=' 切到 value）
        if (c == '&')
        {
            read_key.clear();
            continue;
        }
        if (c == '=')
        {
            read_value.clear();
            cur_process_type = 22;
            continue;
        }
        read_key.push_back(c);
    }
    // 段耗尽：直接返回，状态保留
}

// 请求行收尾：拼 sendfilename，然后区分「空行（进 body）」与「KV 段」。
void rpc_parse::after_line(const unsigned char *buffer, unsigned int readnum)
{
    if (peer->pathinfos.size() > 0)
    {
        for (unsigned int j = 0; j < peer->pathinfos.size(); j++)
        {
            if (j > 0)
            {
                peer->sendfilename.push_back('/');
            }
            peer->sendfilename.append(peer->pathinfos[j]);
        }
    }

    process_parameter(buffer, readnum);
    if (!iserror && isbody)
    {
        process_body(buffer, readnum);
    }
}

void rpc_parse::process_append(const unsigned char *buffer, unsigned int readnum)
{
    if (isfinish)
    {
        return;
    }
    if (iserror)
    {
        return;
    }

    // 每个新缓冲区从偏移 0 开始；解析状态由 cur_process_type / isbody 保存
    offsetnum = 0;

    if (isbody)
    {
        process_body(buffer, readnum);
        return;
    }
    if (cur_process_type == 19)
    {
        // 后续请求的前缀也可能跨段。line_bytes 先记录前缀进度，请求行限额不含这 4 字节。
        constexpr std::string_view prefix = "rpc ";
        while (line_bytes < prefix.size())
        {
            if (offsetnum == readnum)
            {
                return;
            }
            if (buffer[offsetnum++] != prefix[line_bytes++])
            {
                iserror = true;
                return;
            }
        }
        line_bytes       = 0;
        cur_process_type = 20;
    }
    if (cur_process_type == 20 || cur_process_type == 21 || cur_process_type == 22)
    {
        process_line(buffer, readnum);
        return;
    }

    process_parameter(buffer, readnum);
    // 对齐 process()：若 process_parameter 读到了空行进入 body 阶段，
    // 需要继续消费当前缓冲区中剩余的 body 字节。
    if (!iserror && isbody)
    {
        process_body(buffer, readnum);
    }
}

void rpc_parse::process_body(const unsigned char *buffer, unsigned int readnum)
{
    if (isfinish)
    {
        return;
    }
    if (iserror)
    {
        return;
    }

    // 仅消费当前请求的正文。同段后缀由 client_rpc_loop 交给下一帧。
    const unsigned int take = static_cast<unsigned int>((std::min<long long>)(readnum - offsetnum, body_sub));
    if (take > 0)
    {
        if (body_size > 16384)
        {
            if (!uprawfile)
            {
                uprawfile.reset(rpc_wire::open_temp_file(read_temp_file));
            }
            if (!uprawfile || std::fwrite(buffer + offsetnum, 1, take, uprawfile.get()) != take)
            {
                discard_temp_file();
                iserror = true;
                return;
            }
        }
        else
        {
            peer->rawcontent.append(reinterpret_cast<const char *>(buffer + offsetnum), take);
        }
        offsetnum += take;
        body_sub -= take;
    }

    if (body_sub != 0)
    {
        return;
    }
    if (uprawfile)
    {
        // fclose 也可能报告延迟写错误。完整落盘后才交给业务，未消费的成品仍由 httpwatch 回收。
        if (std::fclose(uprawfile.release()) != 0)
        {
            std::remove(read_temp_file.c_str());
            read_temp_file.clear();
            iserror = true;
            return;
        }
        auto &file = peer->files["tempraw"];
        file.set_object();
        file["name"]     = "tempraw";
        file["filename"] = "";
        file["tempfile"] = read_temp_file;
        file["type"]     = "application/octet-stream";
        file["size"]     = body_size;
        file["error"]    = 0;
        read_temp_file.clear();
    }
    peer->content_length = content_size;
    isfinish = true;
}

void rpc_parse::async_send_error()
{
    send_content = "rpc 000 \n";
    rpc_wire::append_kv(send_content, "type", "text/html");
    rpc_wire::append_kv(send_content, "size", "\x11");
    send_content.append("\nrpc server error!");
}

void rpc_parse::build_header()
{
    send_content.clear();
    if (!is_one_line(status_msg))
    {
        iserror = true;
        return;
    }
    send_content.append("rpc");
    send_content.push_back(0x20);

    if (peer)
    {
        if (peer->status_code == 0)
        {
            send_content.append("200");
        }
        else if (peer->status_code < 1000 && peer->status_code > 99)
        {
            send_content.append(std::to_string(peer->status_code));
        }
        else if (peer->status_code < 100 && peer->status_code > 9)
        {
            send_content.push_back('0');
            send_content.append(std::to_string(peer->status_code));
        }
        else if (peer->status_code < 10 && peer->status_code > 0)
        {
            send_content.append("00");
            send_content.append(std::to_string(peer->status_code));
        }
        else
        {
            send_content.append("000");
        }
    }
    else
    {
        send_content.append("000");
    }

    send_content.push_back(0x20);
    send_content.append(status_msg);
    send_content.push_back(0x0A);
    if (!peer)
    {
        iserror = true;
        send_content.push_back(0x0A);
        return;
    }

    if (ischunked)
    {
        rpc_wire::append_kv(send_content, "chunk", "plan");
    }
    else if (!rpc_wire::append_size(send_content, peer->output.size()))
    {
        iserror = true;
        return;
    }

    const std::string_view type = peer->content_type.empty() ? std::string_view("text/html") : std::string_view(peer->content_type);
    if (!is_one_line(peer->content_type) || !rpc_wire::append_kv(send_content, "type", type))
    {
        iserror = true;
        return;
    }

    std::string temp_h;
    for (const auto &[map_k, map_value] : peer->send_header)
    {
        if (!is_one_line(map_k) || !is_one_line(map_value))
        {
            // CR/LF 会注入 KV 行。
            iserror = true;
            return;
        }

        temp_h = map_k;

        for (unsigned int i = 0; i < temp_h.size(); i++)
        {
            if (temp_h[i] >= 'A' && temp_h[i] <= 'Z')
            {
                temp_h[i] += 32;
            }
            else if (temp_h[i] == 0x20)
            {
                temp_h[i] = 0x5F;
            }
        }

        if (!rpc_wire::append_kv(send_content, temp_h, map_value))
        {
            iserror = true;
            return;
        }
    }
    send_content.push_back(0x0A);
}

}// namespace http