#pragma once

#include <exception>
#include <stdexcept>
#include <utility>

namespace orm
{
template <class Model>
class [[nodiscard]] connection_scope
{
  public:
    explicit connection_scope(Model &model) : model_(model)
    {
        if (model_.islock_conn)
            throw std::logic_error("model already has a bound connection");
        model_.lock_conn();
    }

    connection_scope(Model &model, decltype(Model::edit_conn) transaction) : model_(model)
    {
        if (!transaction)
            throw std::invalid_argument("missing transaction connection");
        if (model_.islock_conn)
            throw std::logic_error("model already has a bound connection");
        model_.lock_conn(std::move(transaction));
    }

    connection_scope(const connection_scope &)            = delete;
    connection_scope &operator=(const connection_scope &) = delete;

    ~connection_scope()
    {
        // An interrupted query can leave unread data. Only its owner may discard the connection.
        if (!model_.is_txn_conn && std::uncaught_exceptions() > exceptions_)
        {
            model_.select_conn.reset();
            model_.edit_conn.reset();
        }
        model_.unlock_conn();
    }

  private:
    Model &model_;
    int exceptions_ = std::uncaught_exceptions();
};
}
