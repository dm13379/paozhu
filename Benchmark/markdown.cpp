// Compare the allocation cost of rendering a Markdown file into an HTTP response.
// Build with MARKDOWN_BASELINE for the original controller's ownership pattern.
#include "markdown2html.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <new>

namespace
{
std::size_t allocations, bytes;
}

void *operator new(std::size_t size)
{
    ++allocations;
    bytes += size;
    if (void *p = std::malloc(size ? size : 1))
        return p;
    throw std::bad_alloc();
}

void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }

int main(int argc, char **argv)
{
    if (argc != 3)
    {
        std::cerr << "usage: markdown input.md output.html\n";
        return 1;
    }
    const std::string file = argv[1];
    std::ofstream out(argv[2], std::ios::binary);
    constexpr int repetitions = 200;
    for (int round = 0; round < 7; ++round)
    {
        allocations = bytes = 0;
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < repetitions; ++i)
        {
#ifdef MARKDOWN_BASELINE
            auto md = std::make_unique<http::markdown2html>();
            md->parserfile(file);
            const auto html = md->get_htmlcontent();
#else
            http::markdown2html md;
            md.parserfile(file);
            const auto &html = md.htmlcontent;
#endif
            if (html.empty())
                return 2;
            std::string response("<p>markdown to html</p>");
            response.append(html);
            if (!i && !round)
                out << response;
        }
        const auto elapsed = std::chrono::steady_clock::now() - start;
        std::printf("%lldus %zu allocations/render %zu bytes/render\n",
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()),
                    allocations / repetitions, bytes / repetitions);
    }
    out.close();
    return out ? 0 : 3;
}
