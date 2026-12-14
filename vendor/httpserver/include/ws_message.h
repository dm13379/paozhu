#pragma once
#include <cstdio>
#include <string>
#include <utility>

namespace http
{
struct websockets_data_list_t
{
    bool isfile        = false;
    bool isdeflate     = false;
    // 入站消息的 opcode 类型：binary 帧必须原样以 binary 回帧（RFC 6455 / validate-ws.py）。
    // Inbound message kind: a binary frame must be echoed as binary, not text.
    bool is_binary     = false;
    unsigned int seqid = 0;
    std::string value;
};

}

namespace http::ws
{
inline void remove_spill(const websockets_data_list_t &msg)
{
    if (msg.isfile && !msg.value.empty())
        std::remove(msg.value.c_str());
}

// Ownership follows the coroutine frame until push succeeds or the hook takes over.
class pending_message
{
  public:
    explicit pending_message(websockets_data_list_t &&msg) noexcept : message(std::move(msg)) {}
    pending_message(pending_message &&other) noexcept
        : message(std::move(other.message)), owned(std::exchange(other.owned, false)) {}
    ~pending_message()
    {
        if (owned)
            remove_spill(message);
    }
    void release() noexcept { owned = false; }

    websockets_data_list_t message;

  private:
    bool owned = true;
};
}
