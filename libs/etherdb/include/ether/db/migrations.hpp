#pragma once

#include <span>
#include <string>
#include <vector>

namespace ether::db {

struct migration {
    std::string name;
    std::string sql;
};

// Schema migrations embedded at build time from db/migrations/*.sql,
// sorted by filename; applied by pool::migrate in order.
std::span<const migration> embedded_migrations();

} // namespace ether::db
