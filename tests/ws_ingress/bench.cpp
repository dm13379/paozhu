#include "ws_parser.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <new>
static size_t allocs;
void *operator new(std::size_t n)
{
    ++allocs;
    if (void *p = std::malloc(n ? n : 1))
        return p;
    throw std::bad_alloc();
}

void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
#include <string>

int main()
{
    using namespace http::ws;
    std::printf("sizeof parser %zu\n", sizeof(ws_parser));
    const std::string one{"\x82\x84\x11\x22\x33\x44\x70\x40\x50\x20", 10};
    for (unsigned count : {1u, 16u, 256u})
    {
        std::string bytes;
        for (unsigned i = 0; i < count; ++i)
            bytes += one;
        for (int run = 0; run < 5; ++run)
        {
            allocs = 0;
            ws_parser parser;
            unsigned n = 0;
            const auto start = std::chrono::steady_clock::now();
            while (n < 262144)
            {
                if (!parser.feed(reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size()))
                    return 1;
                for (unsigned i = 0; i < count; ++i)
                {
                    if (!parser.has_message())
                        return 2;
                    auto msg = parser.pop_message();
                    if (msg.value != "abcd" || msg.seqid != n++ || !msg.is_binary)
                        return 3;
                }
            }
            const auto elapsed = std::chrono::steady_clock::now() - start;
            std::printf("%u frames %zu allocations %.2f ns/frame\n", count, allocs, std::chrono::duration<double, std::nano>(elapsed).count() / n);
        }
    }
}

