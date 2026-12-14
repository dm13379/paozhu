#pragma once

#include "orm_conn_pool.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

class sqlite_fixture
{
  public:
    sqlite_fixture()
    {
        if (!std::filesystem::create_directories(dir))
            throw std::runtime_error("cannot create SQLite fixture");
    }

    sqlite_fixture(const sqlite_fixture &)            = delete;
    sqlite_fixture &operator=(const sqlite_fixture &) = delete;

    void init()
    {
        const auto config = dir / "orm.conf";
        std::ofstream out(config);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        out << "[lite]\n";
        for (auto role : {"main", "second"})
            out << "type = " << role << "\nhost = " << (dir / "lite.db").generic_string()
                << "\ndbname = lite\nminpool = 1\nmaxpool = 1\ndbtype = sqlite\ncharset = utf8mb4\n";
        out.close();
        std::cout << orm::init_orm_conn_pool(io, config.string());
    }

    ~sqlite_fixture()
    {
        orm::get_orm_conn_pool_obj().erase("lite");
        std::error_code error;
        std::filesystem::remove_all(dir, error);
        if (error)
            std::cerr << "Cannot remove " << dir << ": " << error.message() << '\n';
    }

    const std::shared_ptr<asio::io_context> io = std::make_shared<asio::io_context>();

  private:
    const std::filesystem::path dir = std::filesystem::path("temp") /
                                      ("orm_sqlite_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
};
