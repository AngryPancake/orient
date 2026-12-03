#include "watch_db.hpp"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <memory>
#include <system_error>
#include <unordered_map>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

namespace orie {
namespace {
namespace fs = std::filesystem;
using clock_type = std::chrono::steady_clock;
using namespace std::chrono_literals;

[[noreturn]] void fail(const std::string& context) {
    throw std::system_error(errno, std::generic_category(), context);
}

class descriptor {
public:
    const int fd;
    explicit descriptor(int value) : fd(value) {
        if (fd < 0) fail("Opening descriptor");
    }
    descriptor(const descriptor&) = delete;
    ~descriptor() { close(fd); }
};

volatile std::sig_atomic_t stopped = 0;
void stop(int) { stopped = 1; }

std::string database_path(const std::string& path) {
    return fs::weakly_canonical(fs::absolute(path)).string();
}


struct staging_directory {
    std::string path;
    explicit staging_directory(const std::string& db) : path(db + ".stage.XXXXXX") {
        if (!mkdtemp(path.data())) fail("Creating staging directory for " + db);
    }
    ~staging_directory() {
        std::error_code error;
        if (!path.empty()) fs::remove_all(path, error);
    }
};

void rebuild(app& application, const std::string& db, cli_db_lock& lock) {
    staging_directory staging(db);
    const auto staged = staging.path + "/db";
    application.build_staged_db(staged, staging.path);
    if (chmod(staged.c_str(), 0600) || chmod((staged + "_inv").c_str(), 0600))
        fail("Restricting staged database permissions");
    lock.open(db, true);
    try {
        fs::create_hard_link(db, staging.path + "/previous");
        fs::rename(staged, db);
        try {
            fs::rename(staged + "_inv", db + "_inv");
        } catch (...) {
            if (::rename((staging.path + "/previous").c_str(), db.c_str()) != 0) {
                std::cerr << "Previous database retained at " << staging.path << "/previous\n";
                staging.path.clear();
            }
            throw;
        }
    } catch (...) {
        lock.release();
        throw;
    }
    lock.release();
}

class watch_limit : public std::runtime_error {
public:
    explicit watch_limit(const std::string& path)
        : std::runtime_error("inotify watch limit reached at " + path) {}
};

class watches {
    app& application;
    const std::string& db;
    const std::vector<str_t> roots;
    std::unordered_map<int, std::string> directories;

    bool internal(const std::string& path) const {
        return path == db || path == db + "_inv" || path == db + ".lock" ||
            path == db + ".watch.lock" || path.compare(0, db.size() + 7, db + ".stage.") == 0;
    }

    void subscribe(const std::string& path, bool root) {
        if (stopped || internal(path) || (!root && application.is_pruned(path)))
            return;
        constexpr auto mask = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
            IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR | IN_DONT_FOLLOW;
        const int watch = inotify_add_watch(source.fd, path.c_str(), mask);
        if (watch < 0) {
            if (errno == ENOSPC) throw watch_limit(path);
            if (!root && (errno == ENOENT || errno == ENOTDIR || errno == EACCES))
                return;
            fail("Watching " + path);
        }
        directories.emplace(watch, path);
        std::error_code error;
        fs::directory_iterator children(path, error), end;
        for (; !error && children != end; children.increment(error)) {
            auto status = children->symlink_status(error);
            if (error == std::errc::no_such_file_or_directory) {
                error.clear();
                continue;
            }
            if (!error && fs::is_directory(status)) subscribe(children->path().string(), false);
        }
        if (error && (root || (error != std::errc::permission_denied &&
                               error != std::errc::no_such_file_or_directory)))
            throw fs::filesystem_error("Reading watched directory", path, error);
    }

public:
    descriptor source{inotify_init1(IN_NONBLOCK | IN_CLOEXEC)};
    watches(app& owner, const std::string& path) : application(owner), db(path),
        roots(owner.scan_roots()) {
        for (const auto& root : roots) subscribe(root, true);
    }

    // 1 marks index changes, 2 marks topology changes, 4 marks lost events.
    int changes() {
        alignas(inotify_event) char buffer[64 * 1024];
        int result = 0;
        // Bound work per wakeup so continuous writes cannot postpone a rebuild.
        for (int batch = 0; batch < 16; ++batch) {
            const auto bytes = read(source.fd, buffer, sizeof buffer);
            if (bytes < 0) {
                if (errno == EAGAIN || errno == EINTR) break;
                fail("Reading inotify");
            }
            if (bytes == 0) break;
            for (ssize_t pos = 0; pos < bytes;) {
                const auto& event = *reinterpret_cast<const inotify_event*>(buffer + pos);
                pos += sizeof(event) + event.len;
                if (event.mask & (IN_Q_OVERFLOW | IN_IGNORED | IN_UNMOUNT |
                                  IN_DELETE_SELF | IN_MOVE_SELF))
                    return 4;
                auto directory = directories.find(event.wd);
                if (directory == directories.end() || !event.len) continue;
                const auto path = (fs::path(directory->second) / event.name).string();
                if (internal(path) || ((event.mask & IN_ISDIR) && application.is_pruned(path)))
                    continue;
                result |= (event.mask & IN_ISDIR) ? 3 : 1;
            }
        }
        return result;
    }
};

void wait_for(int fd, int ms) {
    pollfd input{fd, POLLIN, 0};
    if (poll(&input, 1, ms) < 0 && errno != EINTR) fail("Waiting for inotify");
}
}

cli_db_lock::~cli_db_lock() { release(); }

void cli_db_lock::release() {
    if (fd >= 0) close(fd);
    fd = -1;
}

void cli_db_lock::open(const str_t& path, bool exclusive) {
    release();
    const auto db = database_path(path);
    const auto name = db + ".lock";
    fd = ::open(name.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0 || flock(fd, exclusive ? LOCK_EX : LOCK_SH) < 0)
        fail("Locking " + name);
    // Opening a missing database creates its initial files.
    if (!exclusive && !fs::exists(db) && flock(fd, LOCK_EX) < 0)
        fail("Locking database initialization for " + db);
}

void watch_db(app& application, cli_db_lock& lock) {
    const auto db = database_path(application.db_path());
    descriptor instance(::open((db + ".watch.lock").c_str(),
                               O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (flock(instance.fd, LOCK_EX | LOCK_NB) < 0)
        fail("Acquiring watcher lock for " + db);
    lock.release();
    std::signal(SIGINT, stop);
    std::signal(SIGTERM, stop);
    bool periodic = false;
    while (!stopped) {
        try {
            std::unique_ptr<watches> observer;
            try {
                observer = std::make_unique<watches>(application, db);
            } catch (const watch_limit& error) {
                if (!periodic)
                    std::cerr << "watchdb: " << error.what()
                              << ". Rebuilding every 5 minutes until watches are available.\n";
                periodic = true;
            }
            if (stopped) break;
            rebuild(application, db, lock);
            if (!observer) {
                for (int seconds = 0; seconds < 300 && !stopped; ++seconds)
                    wait_for(-1, 1000);
                continue;
            }
            if (periodic) {
                std::cerr << "watchdb: inotify monitoring resumed.\n";
                periodic = false;
            }
            auto first = clock_type::time_point::max();
            auto deadline = first;
            bool topology_changed = false;
            while (!stopped) {
                const int changes = observer->changes();
                const auto now = clock_type::now();
                if (changes & 4) break;
                topology_changed |= (changes & 2) != 0;
                if (changes) {
                    first = std::min(first, now);
                    deadline = std::min(first + 5s, now + 1s);
                }
                if (now >= deadline) {
                    if (topology_changed) break;
                    rebuild(application, db, lock);
                    first = deadline = clock_type::time_point::max();
                    continue;
                }
                const int timeout = deadline == clock_type::time_point::max() ? -1 :
                    static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count());
                wait_for(observer->source.fd, timeout);
            }
        } catch (const std::exception& error) {
            std::cerr << "watchdb: " << error.what() << '\n';
            for (int i = 0; i < 100 && !stopped; ++i) wait_for(-1, 100);
        }
    }
}
}
