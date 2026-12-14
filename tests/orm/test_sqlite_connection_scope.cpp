#include "orm_connection_scope.h"
#include "orm/lite/include/fortune_opsql.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>

namespace
{
class Fortune : public orm::lite::fortune_opsql<Fortune, orm::lite::fortune_base>
{
  public:
    Fortune() { mod = this; }
};

void require(bool ok, const std::string &message)
{
    if (!ok)
        throw std::runtime_error(message);
}

void read_row(Fortune &model, std::string_view expected)
{
    require(model.fetch_one() == 1 && model.data.message == expected, "read failed: " + model.error_msg);
}

void read_and_return(Fortune &model)
{
    orm::connection_scope scope(model);
    read_row(model, "original");
}

asio::awaitable<void> async_batch()
{
    Fortune model;
    {
        orm::connection_scope scope(model);
        auto count = co_await model.async_fetch_one();
        require(count == 1 && model.data.message == "original", "async fetch failed");
        auto *first = model.select_conn.get();
        co_await asio::post(asio::use_awaitable);
        count = co_await model.async_fetch_one();
        require(count == 1 && first && first == model.select_conn.get(), "lost binding after suspension");
    }
    require(!model.select_conn, "connection retained after async batch");
}

template <bool Scoped>
long long measure()
{
    Fortune model;
    auto start = std::chrono::steady_clock::now();
    for (int batch = 0; batch < 100; ++batch)
    {
        auto queries = [&] {
            for (int row = 0; row < 10; ++row)
                read_row(model, "original");
        };
        if constexpr (Scoped)
        {
            orm::connection_scope scope(model);
            queries();
        }
        else
        {
            model.lock_conn();
            queries();
            model.unlock_conn();
        }
    }
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
}

void run(asio::io_context &io)
{
    auto pool = orm::get_orm_conn_pool_obj().at("lite");
    auto edit = pool->get_sqlite_edit_conn();
    require(edit && !edit->is_closed(), "cannot open SQLite fixture");
    edit->exec_dml("CREATE TABLE fortune(id INTEGER PRIMARY KEY, message TEXT)");
    require(edit->exec_dml("INSERT INTO fortune VALUES(1, 'original')") == 1, edit->error_msg);

    Fortune model;
    read_and_return(model);
    require(!model.select_conn, "connection retained after return");
    try
    {
        orm::connection_scope scope(model);
        read_row(model, "original");
        throw std::runtime_error("interrupted");
    }
    catch (const std::runtime_error &error)
    {
        if (std::string_view(error.what()) != "interrupted")
            throw;
    }
    require(!model.select_conn, "connection retained after exception");

    require(edit->begin_transaction(), edit->error_msg);
    require(edit->exec_dml("UPDATE fortune SET message='pending'") == 1, edit->error_msg);
    {
        orm::connection_scope scope(model, edit);
        read_row(model, "pending");
    }
    require(!model.select_conn && !model.edit_conn, "transaction alias retained");
    require(edit->rollback_transaction(), edit->error_msg);
    read_row(model, "original");

    auto done = asio::co_spawn(io, async_batch(), asio::use_future);
    io.run();
    done.get();

    for (int i = 0; i < 6; ++i)
    {
        auto first = i % 2 ? measure<true>() : measure<false>();
        auto second = i % 2 ? measure<false>() : measure<true>();
        std::cout << "100 x 10 queries (us) manual=" << (i % 2 ? second : first)
                  << " scoped=" << (i % 2 ? first : second) << '\n';
    }
}
}

int main()
{
    namespace fs = std::filesystem;
    const auto dir = fs::path("temp") / ("orm_scope_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    require(fs::create_directories(dir), "cannot create fixture");
    int result = 0;
    try
    {
        auto io = std::make_shared<asio::io_context>();
        auto config = dir / "orm.conf";
        std::ofstream out(config);
        out << "[lite]\n";
        for (auto role : {"main", "second"})
            out << "type = " << role << "\nhost = " << (dir / "lite.db").generic_string()
                << "\ndbname = lite\nminpool = 1\nmaxpool = 1\ndbtype = sqlite\ncharset = utf8mb4\n";
        out.close();
        std::cout << orm::init_orm_conn_pool(io, config.string());
        run(*io);
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        result = 1;
    }
    orm::get_orm_conn_pool_obj().clear();
    fs::remove_all(dir);
    return result;
}
