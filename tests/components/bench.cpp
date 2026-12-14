#include "svg_chart.h"
#include <pzzip.h>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <new>
#include <string>
#include <utility>
#include <vector>
#include <stdexcept>

static std::size_t allocations, requested;

void *operator new(std::size_t n)
{
    if (void *p = std::malloc(n ? n : 1))
    {
        ++allocations;
        requested += n;
        return p;
    }
    throw std::bad_alloc();
}

void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }

template<class F>
void measure(const char *name, int loops, F run)
{
    run();
    for (int pass = 0; pass < 5; ++pass)
    {
        allocations = requested = 0;
        auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < loops; ++i)
            run();
        auto elapsed = std::chrono::steady_clock::now() - start;
        const auto count = allocations, bytes = requested;
        std::cout << name << " allocations=" << count << " bytes=" << bytes
                  << " us=" << std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count() << '\n';
    }
}

int main()
{
    pz::SvgLineChart chart;
    chart.setXLabels({"Mon","Tue","Wed","Thu","Fri","Sat","Sun"});
    chart.addSeries({150,230,224,218,135,147,260}, "Visits");
    const auto svg = chart.render();
    if (svg.empty()) throw std::runtime_error("empty SVG");

    std::ofstream file("line.svg", std::ios::binary);
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file << svg;
    file.close();
    measure("chart", 1000, [&] {
        if (chart.render() != svg) throw std::runtime_error("inconsistent SVG");
    });
    for (const char *name : {"docs/ww.docx", "docs/tt.xlsx"})
    {
        pz::zip archive;
        if (!archive.open_zipfile(name)) throw std::runtime_error(archive.error_msg());
        std::vector<std::pair<std::string,std::string>> xml;
        for (const auto &path : archive.files_list())
        {
            if (!path.ends_with(".xml")) continue;
            std::vector<unsigned char> data;
            if (!archive.read_file_to_vector(path, data)) throw std::runtime_error(archive.error_msg());
            xml.emplace_back(path, std::string(data.begin(), data.end()));
        }
        if (xml.empty()) throw std::runtime_error("missing XML");
        std::string out;
        measure(name, 100, [&] {
            for (const auto &[path, expected] : xml)
                if (!archive.read_file_to_string(path, out) || out != expected)
                    throw std::runtime_error("XML mismatch at " + path);
        });
        auto before = out;
        archive.set_max_uncompressed_size(1);
        if (archive.read_file_to_string(xml.front().first, out) || out != before)
            throw std::runtime_error("read failure changed output");
    }

    std::ifstream source("docs/ww.docx", std::ios::binary);
    source.exceptions(std::ios::failbit | std::ios::badbit);
    const std::string expected(std::istreambuf_iterator<char>{source}, {});
    pz::zip writer;
    if (!writer.create_zipfile("roundtrip.zip") ||
        !writer.add_file("docs/ww.docx", "buffered.docx", false) ||
        !writer.add_file("docs/ww.docx", "streamed.docx", true))
        throw std::runtime_error(writer.error_msg());
    writer.close();
    if (!writer.error_msg().empty()) throw std::runtime_error(writer.error_msg());

    pz::zip reader;
    if (!reader.open_zipfile("roundtrip.zip")) throw std::runtime_error(reader.error_msg());
    for (const std::string entry : {"buffered.docx", "streamed.docx"})
    {
        std::string actual;
        if (!reader.read_file_to_string(entry, actual)) throw std::runtime_error(reader.error_msg());
        if (actual != expected) throw std::runtime_error("ZIP round trip failed for " + entry);
    }
}
