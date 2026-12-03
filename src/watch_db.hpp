#pragma once

#ifdef __linux__
#include <orient/app.hpp>

namespace orie {

class cli_db_lock {
    int fd = -1;
public:
    cli_db_lock() = default;
    cli_db_lock(const cli_db_lock&) = delete;
    ~cli_db_lock();
    void open(const str_t& path, bool exclusive);
    void release();
};

void watch_db(app& application, cli_db_lock& lock);

}
#endif
