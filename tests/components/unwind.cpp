#include <pzzip.h>
#include "pzpng.h"
#include <new>
#include <cstdlib>
#include <iostream>

static int active;
static bool interrupt;

extern "C" void *zcalloc(void *, unsigned items, unsigned size)
{
    void *p = std::calloc(items, size);
    if (p) ++active;
    return p;
}

extern "C" void zcfree(void *, void *p)
{
    if (p) --active;
    std::free(p);
}

void *operator new(std::size_t n)
{
    if (interrupt && active)
    {
        interrupt = false;
        throw std::bad_alloc();
    }
    if (void *p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}

void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }

int main(int argc, char **argv)
{
    interrupt = true;
    try
    {
        if (argc == 1)
        {
            pz::zip writer;
            writer.create_zipbuffer();
            writer.add_file("docs/ww.docx", "ww.docx", true);
        }
        else
        {
            image::png image;
            image.read(argv[1]);
        }
    }
    catch (const std::bad_alloc &)
    {
        if (interrupt) return 2;
        std::cout << active << " live zlib allocations after exception\n";
        return active ? 1 : 0;
    }
    return 2;
}
