// 仅复制到基准工作副本的 controller/src/，由 paozhu_codegen 注册。
#include "httppeer.h"
#include "rpc_bench_echo.h"
#include <cstdio>
#include <fstream>

namespace http
{
//@urlpath(null,rpc_bench_echo)
asio::awaitable<std::string> rpc_bench_echo(std::shared_ptr<httppeer> peer)
{
    peer->type("application/octet-stream");
    if (!peer->files.isset("tempraw"))
    {
        peer->output = std::move(peer->rawcontent);
        co_return "";
    }

    // 路径和长度来自 RPC 解析器。读完立即释放，避免后续轮次累计文件。
    const auto path = peer->files["tempraw"]["tempfile"].to_string();
    std::ifstream in(path, std::ios::binary);
    peer->output.resize(static_cast<std::size_t>(peer->content_length));
    const bool complete = in.read(peer->output.data(), static_cast<std::streamsize>(peer->output.size())) &&
                          in.peek() == std::char_traits<char>::eof() && !in.bad();
    in.close();
    if (std::remove(path.c_str()) != 0 || !complete)
    {
        peer->output.clear();
        peer->status(500);
    }
    co_return "";
}
}// namespace http
