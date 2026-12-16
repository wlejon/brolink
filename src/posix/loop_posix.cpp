// POSIX event loop: poll() over a Unix-socket listener, its connections and
// a self-pipe for wake(). A `<socket>.lock` file held with flock() decides
// which server owns the address, so a stale socket left by a crashed server
// is reclaimed and two servers never fight over one. A server removes both
// files when it goes; a crashed one leaves them for the next to reclaim, and
// any server binding in the same directory sweeps the files of every dead
// one there (a killed server with a one-off name is never bound again).
#include "brolink/loop.h"
#include "posix_util.h"

#include <dirent.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/un.h>

#include <atomic>
#include <chrono>
#include <climits>
#include <unordered_map>
#include <vector>

namespace brolink {

namespace {

constexpr size_t kReadSize = 64u << 10;
constexpr size_t kReadPerTurn = 1u << 20;  // per connection per turn
constexpr auto kFlushTimeout = std::chrono::seconds(2);

// Every `<x>.sock.lock` in `dir` whose lock can be taken belongs to a server
// that is gone (a live one holds it for as long as it serves): its socket and
// lock file go. The lock is held while they are removed, and taken only on
// the file still at the path, so a server starting at that address meanwhile
// either owns it already (the lock fails) or retries on a fresh file (its own
// inode check in listen()). A socket with no lock file beside it predates
// the locks (every brolink server takes its lock before it binds): it goes
// when nothing answers on it.
void sweep_dead_servers(const std::string& dir, const std::string& except_lock) {
    DIR* d = ::opendir(dir.c_str());
    if (!d) return;
    auto ends_with = [](const std::string& s, const char* suffix) {
        const size_t n = std::strlen(suffix);
        return s.size() > n && s.compare(s.size() - n, n, suffix) == 0;
    };
    std::vector<std::string> locks, socks;
    while (dirent* e = ::readdir(d)) {
        const std::string n = e->d_name;
        if (ends_with(n, ".sock.lock")) locks.push_back(dir + "/" + n);
        else if (ends_with(n, ".sock")) socks.push_back(dir + "/" + n);
    }
    ::closedir(d);
    for (const std::string& sock : socks) {
        struct stat st{};
        if (::lstat((sock + ".lock").c_str(), &st) == 0) continue;
        if (::lstat(sock.c_str(), &st) != 0 || !S_ISSOCK(st.st_mode)) continue;
        sockaddr_un sa{};
        if (sock.size() >= sizeof sa.sun_path) continue;
        sa.sun_family = AF_UNIX;
        std::memcpy(sa.sun_path, sock.c_str(), sock.size() + 1);
        const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) continue;
        const bool refused = ::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 && errno == ECONNREFUSED;
        ::close(fd);
        if (refused) ::unlink(sock.c_str());
    }
    for (const std::string& lock : locks) {
        if (lock == except_lock) continue;
        const int fd = ::open(lock.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) continue;
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
            struct stat held{}, named{};
            if (::fstat(fd, &held) == 0 && ::stat(lock.c_str(), &named) == 0 && held.st_dev == named.st_dev &&
                held.st_ino == named.st_ino) {
                ::unlink(lock.substr(0, lock.size() - 5).c_str());  // the socket
                ::unlink(lock.c_str());
            }
        }
        ::close(fd);
    }
}

class PosixLoop final : public EventLoop {
public:
    explicit PosixLoop(LoopHandler& h) : handler_(h) {
        int p[2];
#if defined(__linux__)
        if (::pipe2(p, O_CLOEXEC | O_NONBLOCK) == 0) {
            wake_r_ = p[0];
            wake_w_ = p[1];
        }
#else
        if (::pipe(p) == 0) {
            wake_r_ = p[0];
            wake_w_ = p[1];
            for (int fd : p) {
                posix::set_cloexec(fd);
                posix::set_nonblocking(fd);
            }
        }
#endif
        buf_.resize(kReadSize);
    }

    ~PosixLoop() override {
        close_listener();
        for (auto& [id, c] : conns_) ::close(c->fd);
        conns_.clear();
        release_lock();
        if (wake_r_ >= 0) ::close(wake_r_);
        if (wake_w_ >= 0) ::close(wake_w_);
    }

    bool listen(const std::string& address, std::string& err, bool& in_use) override {
        in_use = false;
        close_listener();
        release_lock();
        sockaddr_un sa{};
        sa.sun_family = AF_UNIX;
        if (address.empty() || address.find('\0') != std::string::npos || address.size() >= sizeof sa.sun_path) {
            err = "invalid or overlong socket path: " + address;
            return false;
        }
        std::memcpy(sa.sun_path, address.c_str(), address.size() + 1);
        // Ownership of the address: whoever holds the lock. The owner removes
        // the lock file when it goes, so a lock taken on a file that has
        // since been unlinked (opened just before its owner removed it) owns
        // nothing: the lock only counts while it is on the file at the path.
        const std::string lock_path = address + ".lock";
        for (int attempt = 0;; ++attempt) {
            lock_fd_ = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
            if (lock_fd_ < 0) {
                err = "cannot open " + lock_path + ": " + posix::errno_text(errno);
                return false;
            }
            if (::flock(lock_fd_, LOCK_EX | LOCK_NB) != 0) {
                err = "another server owns " + address;
                in_use = true;
                ::close(lock_fd_);
                lock_fd_ = -1;
                return false;
            }
            struct stat held{}, named{};
            if (::fstat(lock_fd_, &held) == 0 && ::stat(lock_path.c_str(), &named) == 0 &&
                held.st_dev == named.st_dev && held.st_ino == named.st_ino) {
                break;
            }
            ::close(lock_fd_);
            lock_fd_ = -1;
            if (attempt == 16) {
                err = "cannot take " + lock_path + ": it keeps being replaced";
                return false;
            }
        }
        lock_path_ = lock_path;
        ::unlink(address.c_str());  // stale: its server is gone (it held the lock)
        if (const size_t slash = address.rfind('/'); slash != std::string::npos && slash > 0)
            sweep_dead_servers(address.substr(0, slash), lock_path);
#if defined(__linux__)
        int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
        int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
#endif
        if (fd < 0) {
            err = "socket: " + posix::errno_text(errno);
            release_lock();
            return false;
        }
#if !defined(__linux__)
        posix::set_cloexec(fd);
#endif
        if (::bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0) {
            err = "cannot bind " + address + ": " + posix::errno_text(errno);
            ::close(fd);
            release_lock();
            return false;
        }
        ::chmod(address.c_str(), 0600);
        if (::listen(fd, 64) != 0 || !posix::set_nonblocking(fd)) {
            err = "listen: " + posix::errno_text(errno);
            ::close(fd);
            ::unlink(address.c_str());
            release_lock();
            return false;
        }
        listen_fd_ = fd;
        path_ = address;
        return true;
    }

    void close_listener() override {
        if (listen_fd_ >= 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            ::unlink(path_.c_str());  // we hold the lock, so it is ours
        }
    }

    void write(ConnId id, std::string_view data) override {
        Conn* c = find(id);
        if (!c || c->dead || c->close_requested || data.empty()) return;
        if (c->out.size() == c->head) {
            // Nothing queued: try the socket directly.
            ssize_t r = ::send(c->fd, data.data(), data.size(), posix::send_flags());
            if (r < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    begin_close(*c);
                    return;
                }
                r = 0;
            }
            data.remove_prefix(size_t(r));
            if (data.empty()) return;
        }
        c->out.append(data.data(), data.size());
    }

    size_t pending_output(ConnId id) const override {
        auto it = conns_.find(id);
        return it == conns_.end() ? 0 : it->second->out.size() - it->second->head;
    }

    void close(ConnId id, bool flush_first) override {
        Conn* c = find(id);
        if (!c || c->dead) return;
        if (flush_first && c->out.size() > c->head) {
            if (!c->close_requested) {
                c->close_requested = true;
                c->close_deadline = std::chrono::steady_clock::now() + kFlushTimeout;
            }
            return;
        }
        begin_close(*c);
    }

    void wake() override {
        if (wake_w_ >= 0) {
            char b = 1;
            ssize_t r = ::write(wake_w_, &b, 1);
            (void)r;
        }
    }

    size_t connections() const override {
        size_t n = 0;
        for (auto& [id, c] : conns_) n += c->dead ? 0 : 1;
        return n;
    }

    uint64_t peer_pid(ConnId id) const override {
        auto it = conns_.find(id);
        return it == conns_.end() || it->second->dead ? 0 : it->second->peer_pid;
    }

    void run_once(int timeout_ms) override {
        notify_closed();
        fds_.clear();
        ids_.clear();
        fds_.push_back(pollfd{wake_r_, POLLIN, 0});
        ids_.push_back(0);
        if (listen_fd_ >= 0) {
            fds_.push_back(pollfd{listen_fd_, POLLIN, 0});
            ids_.push_back(0);
        }
        const size_t first_conn = fds_.size();
        bool has_deadline = false;
        std::chrono::steady_clock::time_point earliest_deadline{};
        for (auto& [id, c] : conns_) {
            if (c->dead) continue;
            short ev = POLLIN;
            if (c->out.size() > c->head) ev |= POLLOUT;
            fds_.push_back(pollfd{c->fd, ev, 0});
            ids_.push_back(id);
            if (c->close_requested && (!has_deadline || c->close_deadline < earliest_deadline)) {
                earliest_deadline = c->close_deadline;
                has_deadline = true;
            }
        }
        int poll_timeout = timeout_ms;
        if (has_deadline && poll_timeout != 0) {
            const auto now = std::chrono::steady_clock::now();
            int64_t rem_ms = 0;
            if (earliest_deadline > now) {
                rem_ms = std::chrono::ceil<std::chrono::milliseconds>(earliest_deadline - now).count();
            }
            const int clamped = rem_ms > INT_MAX ? INT_MAX : static_cast<int>(rem_ms);
            if (poll_timeout < 0 || clamped < poll_timeout) poll_timeout = clamped;
        }
        int r = ::poll(fds_.data(), nfds_t(fds_.size()), poll_timeout);
        if (r > 0) {
            if (fds_[0].revents) {
                char b[64];
                while (::read(wake_r_, b, sizeof b) > 0) {
                }
            }
            if (listen_fd_ >= 0 && first_conn == 2 && fds_[1].revents) accept_all();
            for (size_t i = first_conn; i < fds_.size(); ++i) {
                if (!fds_[i].revents) continue;
                Conn* c = find(ids_[i]);
                if (!c || c->dead) continue;
                if (fds_[i].revents & POLLOUT) flush(*c);
                if (!c->dead && (fds_[i].revents & (POLLIN | POLLHUP | POLLERR))) read_from(*c);
            }
        }
        expire_flushes();
        free_dead();
        notify_closed();
    }

private:
    void release_lock() {
        if (lock_fd_ >= 0) {
            // Still holding the lock, so the file is ours to remove. One
            // opened by a server starting meanwhile is rejected there
            // (listen() checks the lock it takes is on the file at the path).
            if (!lock_path_.empty()) ::unlink(lock_path_.c_str());
            ::close(lock_fd_);
            lock_fd_ = -1;
            lock_path_.clear();
        }
    }
    struct Conn {
        ConnId id{0};
        int fd{-1};
        std::string out;
        size_t head{0};
        bool dead{false};
        bool close_requested{false};
        uint64_t peer_pid{0};
        std::chrono::steady_clock::time_point close_deadline{};
    };

    Conn* find(ConnId id) {
        auto it = conns_.find(id);
        return it == conns_.end() ? nullptr : it->second.get();
    }

    void accept_all() {
        for (;;) {
            if (listen_fd_ < 0) return;
#if defined(__linux__)
            int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
#else
            int fd = ::accept(listen_fd_, nullptr, nullptr);
#endif
            if (fd < 0) {
                if (errno == EINTR) continue;
                return;  // EAGAIN, or a transient error (EMFILE...): retry next turn
            }
#if !defined(__linux__)
            posix::set_cloexec(fd);
            if (!posix::set_nonblocking(fd)) {
                ::close(fd);
                continue;
            }
#endif
            if (!posix::peer_is_us(fd)) {
                ::close(fd);
                continue;
            }
            posix::no_sigpipe(fd);
            auto c = std::make_unique<Conn>();
            c->id = next_id_++;
            c->fd = fd;
            c->peer_pid = posix::peer_pid(fd);
            ConnId id = c->id;
            conns_.emplace(id, std::move(c));
            handler_.on_accept(id);
        }
    }

    void read_from(Conn& c) {
        size_t total = 0;
        while (total < kReadPerTurn && !c.dead) {
            ssize_t n = ::recv(c.fd, buf_.data(), buf_.size(), 0);
            if (n > 0) {
                total += size_t(n);
                if (!c.close_requested) handler_.on_data(c.id, buf_.data(), size_t(n));
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            begin_close(c);  // EOF or error
            return;
        }
    }

    void flush(Conn& c) {
        while (c.out.size() > c.head) {
            ssize_t r = ::send(c.fd, c.out.data() + c.head, c.out.size() - c.head, posix::send_flags());
            if (r < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                begin_close(c);
                return;
            }
            if (r == 0) break;
            c.head += size_t(r);
        }
        if (c.head == c.out.size()) {
            c.out.clear();
            c.head = 0;
            if (c.close_requested) begin_close(c);
        } else if (c.head > (1u << 20)) {
            c.out.erase(0, c.head);
            c.head = 0;
        }
    }

    void expire_flushes() {
        const auto now = std::chrono::steady_clock::now();
        for (auto& [id, c] : conns_)
            if (!c->dead && c->close_requested && now >= c->close_deadline) begin_close(*c);
    }

    void begin_close(Conn& c) {
        if (c.dead) return;
        c.dead = true;
        closed_.push_back(c.id);
    }

    void free_dead() {
        for (auto it = conns_.begin(); it != conns_.end();) {
            if (it->second->dead) {
                ::close(it->second->fd);
                it = conns_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void notify_closed() {
        while (!closed_.empty()) {
            std::vector<ConnId> ids;
            ids.swap(closed_);
            for (ConnId id : ids) handler_.on_closed(id);
        }
    }

    LoopHandler& handler_;
    int wake_r_{-1};
    int wake_w_{-1};
    std::atomic<bool> wake_pending_{false};
    int listen_fd_{-1};
    int lock_fd_{-1};
    std::string lock_path_;
    std::string path_;
    std::unordered_map<ConnId, std::unique_ptr<Conn>> conns_;
    std::vector<ConnId> closed_;
    ConnId next_id_{1};
    std::vector<pollfd> fds_;
    std::vector<ConnId> ids_;
    std::vector<char> buf_;
};

}  // namespace

std::unique_ptr<EventLoop> EventLoop::create(LoopHandler& handler) { return std::make_unique<PosixLoop>(handler); }

}  // namespace brolink
