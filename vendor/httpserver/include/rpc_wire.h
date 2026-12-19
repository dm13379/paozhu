#pragma once

#include "func.h"
#include "pz_fileio.h"
#include "server_localvar.h"
#include "common/cost_define.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace http::rpc_wire
{
inline bool append_kv(std::string &out, std::string_view key, std::string_view value)
{
    if (value.size() > 0xFFFF)
    {
        return false;
    }
    out.append(key);
    out.push_back(' ');
    out.push_back(static_cast<char>(value.size() >> 8));
    out.push_back(static_cast<char>(value.size() & 0xFF));
    out.append(value);
    out.push_back('\n');
    return true;
}

// 发送方沿用 2/4/5 字节，而接收方也接受短编码和前导零。
inline bool append_size(std::string &out, std::uint64_t size)
{
    if (size > 0xFFFFFFFFFFULL)
    {
        return false;
    }
    const unsigned int width = size <= 0xFFFF ? 2 : size <= 0xFFFFFFFF ? 4 : 5;
    char bytes[5];
    for (unsigned int i = width; i > 0; --i)
    {
        bytes[i - 1] = static_cast<char>(size & 0xFF);
        size >>= 8;
    }
    return append_kv(out, "size", std::string_view(bytes, width));
}

inline bool read_size(std::string_view value, unsigned long long &size)
{
    if (value.size() > 8)
    {
        return false;
    }
    unsigned long long n = 0;
    for (unsigned char c : value)
    {
        n = (n << 8) | c;
    }
    if (n > 68719476735ULL)
    {
        return false;
    }
    size = n;
    return true;
}

enum kv_state : unsigned char
{
    key = 0,
    length_high = 2,
    length_low = 1,
    value_bytes = 10,
    line_end = 11
};

inline void process_value(auto &parser, const unsigned char *buffer, unsigned int readnum)
{
    if (parser.offsetnum < readnum && parser.val_size > 0)
    {
        const auto take = (std::min)(readnum - parser.offsetnum, static_cast<unsigned int>(parser.val_size));
        if (parser.read_value.size() + take > CONST_RPC_KV_MAX_BYTES)
        {
            parser.iserror = true;
            return;
        }
        parser.read_value.append(reinterpret_cast<const char *>(buffer + parser.offsetnum), take);
        parser.offsetnum += take;
        parser.val_size -= take;
    }
    if (parser.val_size == 0)
    {
        parser.cur_process_type = line_end;
    }
}

// 两端逐字段消费同一线格式。只在读完 LF 后交给各自的 process_headkv 处理保留字和配额。
inline void process_parameter(auto &parser, const unsigned char *buffer, unsigned int readnum, bool request)
{
    while (parser.offsetnum < readnum && !parser.iserror)
    {
        const unsigned char c = buffer[parser.offsetnum];
        switch (parser.cur_process_type)
        {
        case key:
            ++parser.offsetnum;
            if (c == '\n' && parser.read_key.empty())
            {
                parser.isbody = true;
                return;
            }
            if (c == ' ')
            {
                parser.cur_process_type = length_high;
                break;
            }
            if (parser.read_key.size() >= 128 || (request && (c < 0x21 || c > 0x7E)))
            {
                parser.iserror = true;
                return;
            }
            parser.read_key.push_back(static_cast<char>(c));
            break;
        case length_high:
            parser.val_size = c;
            ++parser.offsetnum;
            parser.cur_process_type = length_low;
            break;
        case length_low:
            parser.val_size = (parser.val_size << 8) | c;
            ++parser.offsetnum;
            parser.cur_process_type = parser.val_size == 0 ? line_end : value_bytes;
            break;
        case value_bytes:
            process_value(parser, buffer, readnum);
            break;
        case line_end:
            if (c != '\n')
            {
                parser.iserror = true;
                return;
            }
            ++parser.offsetnum;
            parser.process_headkv();
            parser.read_key.clear();
            parser.read_value.clear();
            parser.cur_process_type = key;
            break;
        default:
            parser.iserror = true;
            return;
        }
    }
}

// pzraw_ 前缀供 httpwatch 回收。独占创建，失败时不把未取得所有权的路径交给调用方。
inline std::FILE *open_temp_file(std::string &filename)
{
    std::string path = get_server_global_var().temp_path + make_http_temp_raw_name();
    int fd = pz_fd_open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | PZ_O_BINARY, 0600);
    if (fd < 0)
    {
        return nullptr;
    }
#ifdef _WIN32
    std::FILE *file = _fdopen(fd, "wb");
#else
    std::FILE *file = fdopen(fd, "wb");
#endif
    if (!file)
    {
        pz_fd_close(fd);
        std::remove(path.c_str());
        return nullptr;
    }
    filename.swap(path);
    return file;
}
}// namespace http::rpc_wire
