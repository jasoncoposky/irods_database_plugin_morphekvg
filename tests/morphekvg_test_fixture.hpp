#pragma once

#include <morphekvg/remote_client.hpp>

#ifndef MORPHEKVG_SERVER_PROCESS_ONLY
#include <gtest/gtest.h>
#endif

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <netinet/in.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#if defined(MORPHEKVG_ENABLE_PLUGIN_FIXTURE) && defined(MORPHEKVG_PLUGIN_SO)
#include "irods/irods_database_constants.hpp"
#include "irods/irods_database_plugin.hpp"
#endif

#ifndef MORPHEKVG_SERVER_BIN
#define MORPHEKVG_SERVER_BIN "./morphekvg_server"
#endif

namespace irods::morphekvg_test {

/// Probe and return an ephemeral available localhost TCP port.
[[nodiscard]] inline uint16_t pick_free_tcp_port() {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        throw std::runtime_error(std::string("socket() failed: ") + std::strerror(errno));
    }
    int opt = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        const int err = errno;
        ::close(fd);
        throw std::runtime_error(std::string("bind(127.0.0.1:0) failed: ") + std::strerror(err));
    }

    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        const int err = errno;
        ::close(fd);
        throw std::runtime_error(std::string("getsockname() failed: ") + std::strerror(err));
    }

    const uint16_t port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

/// Manages a real ephemeral `morphekvg_server` subprocess with isolated temp DB directory.
class MorphekvgServerProcess {
public:
    MorphekvgServerProcess() = default;

    ~MorphekvgServerProcess() {
        stop();
    }

    MorphekvgServerProcess(const MorphekvgServerProcess&) = delete;
    MorphekvgServerProcess& operator=(const MorphekvgServerProcess&) = delete;

    MorphekvgServerProcess(MorphekvgServerProcess&& other) noexcept
        : pid_(other.pid_),
          port_(other.port_),
          cluster_id_(other.cluster_id_),
          endpoint_(std::move(other.endpoint_)),
          db_dir_(std::move(other.db_dir_)),
          log_path_(std::move(other.log_path_)) {
        other.pid_ = -1;
        other.port_ = 0;
        other.endpoint_.clear();
        other.db_dir_.clear();
        other.log_path_.clear();
    }

    MorphekvgServerProcess& operator=(MorphekvgServerProcess&& other) noexcept {
        if (this != &other) {
            stop();
            pid_ = other.pid_;
            port_ = other.port_;
            cluster_id_ = other.cluster_id_;
            endpoint_ = std::move(other.endpoint_);
            db_dir_ = std::move(other.db_dir_);
            log_path_ = std::move(other.log_path_);
            other.pid_ = -1;
            other.port_ = 0;
            other.endpoint_.clear();
            other.db_dir_.clear();
            other.log_path_.clear();
        }
        return *this;
    }

    /// Spawn `morphekvg_server` on a free localhost port and poll `health()` until ready (up to 5s).
    /// Retries port selection + spawn up to 5 times on early child exit (port TOCTOU under parallel ctest).
    void start(uint32_t cluster_id = 1,
               size_t threads = 4,
               std::string bin_path = MORPHEKVG_SERVER_BIN) {
        stop();

        constexpr int kMaxSpawnAttempts = 5;
        static std::atomic<uint64_t> s_seq{1};

        std::error_code tmp_ec;
        std::filesystem::path base_tmp = std::filesystem::temp_directory_path(tmp_ec);
        if (tmp_ec || base_tmp.empty()) {
            base_tmp = "/tmp";
        }

        cluster_id_ = cluster_id;
        const std::string cid_str = std::to_string(cluster_id_);
        const std::string threads_str = std::to_string(threads > 0 ? threads : 4);

        for (int attempt = 1; attempt <= kMaxSpawnAttempts; ++attempt) {
            const uint64_t seq = s_seq.fetch_add(1, std::memory_order_relaxed);
            const std::filesystem::path dir_path =
                base_tmp / ("morphekvg_plugin_test_" +
                            std::to_string(static_cast<long long>(::getpid())) + "_" +
                            std::to_string(seq));
            db_dir_ = dir_path.string();
            log_path_ = (dir_path / "server.log").string();

            std::error_code ec;
            std::filesystem::remove_all(db_dir_, ec);
            std::filesystem::create_directories(db_dir_, ec);
            if (ec) {
                const std::string failed_dir = db_dir_;
                db_dir_.clear();
                log_path_.clear();
                throw std::runtime_error("Failed to create temp DB dir " + failed_dir + ": " + ec.message());
            }

            port_ = pick_free_tcp_port();
            endpoint_ = "tcp://127.0.0.1:" + std::to_string(port_);
            const std::string data_dir = (dir_path / "db").string();

            const pid_t child = ::fork();
            if (child < 0) {
                const int err = errno;
                port_ = 0;
                endpoint_.clear();
                cleanup_temp_dir();
                throw std::runtime_error(std::string("fork() failed: ") + std::strerror(err));
            }

            if (child == 0) {
                const int devnull_fd = ::open("/dev/null", O_RDONLY);
                if (devnull_fd >= 0) {
                    while (::dup2(devnull_fd, STDIN_FILENO) < 0 && errno == EINTR) {}
                    if (devnull_fd > STDERR_FILENO) {
                        ::close(devnull_fd);
                    }
                }

                const int log_fd = ::open(log_path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
                if (log_fd >= 0) {
                    while (::dup2(log_fd, STDOUT_FILENO) < 0 && errno == EINTR) {}
                    while (::dup2(log_fd, STDERR_FILENO) < 0 && errno == EINTR) {}
                    if (log_fd > STDERR_FILENO) {
                        ::close(log_fd);
                    }
                }

                char* const argv[] = {
                    const_cast<char*>(bin_path.c_str()),
                    const_cast<char*>("--db"),
                    const_cast<char*>(data_dir.c_str()),
                    const_cast<char*>("--bind"),
                    const_cast<char*>(endpoint_.c_str()),
                    const_cast<char*>("--cluster-id"),
                    const_cast<char*>(cid_str.c_str()),
                    const_cast<char*>("--threads"),
                    const_cast<char*>(threads_str.c_str()),
                    nullptr,
                };
                ::execv(bin_path.c_str(), argv);
                ::_exit(127);
            }

            pid_ = child;

            // Poll RemoteClient::health(cluster_id) up to 5 seconds, failing fast on child exit.
            morphekvg::RemoteClient probe;
            probe.add_peer(cluster_id_, endpoint_);
            probe.set_timeout_ms(200);

            bool retry_spawn = false;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < deadline) {
                int status = 0;
                pid_t w = 0;
                do {
                    w = ::waitpid(pid_, &status, WNOHANG);
                } while (w < 0 && errno == EINTR);

                if (w == pid_) {
                    pid_ = -1;
                    const std::string log_tail = read_log_contents();
                    const std::string failed_endpoint = endpoint_;
                    port_ = 0;
                    endpoint_.clear();
                    cleanup_temp_dir();

                    const bool exec_failed = WIFEXITED(status) && (WEXITSTATUS(status) == 127);
                    if (!exec_failed && attempt < kMaxSpawnAttempts) {
                        retry_spawn = true;
                        break;
                    }

                    std::ostringstream oss;
                    oss << "morphekvg_server (" << bin_path << ") exited early on " << failed_endpoint
                        << " (attempt " << attempt << "/" << kMaxSpawnAttempts << ")";
                    if (WIFEXITED(status)) {
                        oss << " with exit code " << WEXITSTATUS(status);
                    } else if (WIFSIGNALED(status)) {
                        oss << " due to signal " << WTERMSIG(status);
                    }
                    if (!log_tail.empty()) {
                        oss << "\n--- server.log ---\n" << log_tail;
                    }
                    throw std::runtime_error(oss.str());
                }

                if (w < 0 && errno == ECHILD) {
                    pid_ = -1;
                    const std::string log_tail = read_log_contents();
                    const std::string failed_endpoint = endpoint_;
                    port_ = 0;
                    endpoint_.clear();
                    cleanup_temp_dir();

                    std::ostringstream oss;
                    oss << "morphekvg_server (" << bin_path << ") child lost (ECHILD) on " << failed_endpoint;
                    if (!log_tail.empty()) {
                        oss << "\n--- server.log ---\n" << log_tail;
                    }
                    throw std::runtime_error(oss.str());
                }

                if (probe.health(cluster_id_)) {
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }

            if (retry_spawn) {
                continue;
            }

            const std::string log_tail = read_log_contents();
            const std::string failed_endpoint = endpoint_;
            stop();
            std::ostringstream oss;
            oss << "Timed out waiting 5s for morphekvg_server health() on " << failed_endpoint;
            if (!log_tail.empty()) {
                oss << "\n--- server.log ---\n" << log_tail;
            }
            throw std::runtime_error(oss.str());
        }
    }

    /// Gracefully stop the server (SIGTERM -> 3s waitpid poll -> SIGKILL fallback) and delete temp dir.
    void stop() noexcept {
        if (pid_ > 0) {
            (void)::kill(pid_, SIGTERM);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            bool exited = false;
            int status = 0;
            while (std::chrono::steady_clock::now() < deadline) {
                pid_t r = 0;
                do {
                    r = ::waitpid(pid_, &status, WNOHANG);
                } while (r < 0 && errno == EINTR);
                if (r == pid_ || (r < 0 && errno == ECHILD)) {
                    exited = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (!exited) {
                (void)::kill(pid_, SIGKILL);
                while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {}
            }
            pid_ = -1;
        }
        port_ = 0;
        endpoint_.clear();
        cleanup_temp_dir();
    }

    [[nodiscard]] bool is_running() const noexcept { return pid_ > 0; }
    [[nodiscard]] pid_t pid() const noexcept { return pid_; }
    [[nodiscard]] uint16_t port() const noexcept { return port_; }
    [[nodiscard]] uint32_t cluster_id() const noexcept { return cluster_id_; }
    [[nodiscard]] const std::string& endpoint() const noexcept { return endpoint_; }
    [[nodiscard]] const std::string& db_dir() const noexcept { return db_dir_; }

private:
    [[nodiscard]] std::string read_log_contents() const noexcept {
        try {
            if (log_path_.empty()) return {};
            std::ifstream ifs(log_path_);
            if (!ifs.is_open()) return {};
            std::ostringstream oss;
            oss << ifs.rdbuf();
            return oss.str();
        } catch (...) {
            return {};
        }
    }

    void cleanup_temp_dir() noexcept {
        if (!db_dir_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(db_dir_, ec);
            db_dir_.clear();
            log_path_.clear();
        }
    }

    pid_t pid_ = -1;
    uint16_t port_ = 0;
    uint32_t cluster_id_ = 1;
    std::string endpoint_;
    std::string db_dir_;
    std::string log_path_;
};

#ifndef MORPHEKVG_SERVER_PROCESS_ONLY
/// GTest fixture owning a real ephemeral `morphekvg_server` + connected `morphekvg::RemoteClient`.
class MorphekvgCatalogFixture : public ::testing::Test {
protected:
    void SetUp() override {
        server_.start(cluster_id_);
        client_ = std::make_unique<morphekvg::RemoteClient>();
        client_->add_peer(cluster_id_, server_.endpoint());
        client_->set_timeout_ms(5000);
        ASSERT_TRUE(client_->health(cluster_id_))
            << "RemoteClient::health() failed against " << server_.endpoint();
    }

    void TearDown() override {
        client_.reset();
        server_.stop();
    }

    [[nodiscard]] morphekvg::RemoteClient& client() noexcept { return *client_; }
    [[nodiscard]] const MorphekvgServerProcess& server() const noexcept { return server_; }
    [[nodiscard]] uint32_t cluster_id() const noexcept { return cluster_id_; }

    uint32_t cluster_id_ = 1;
    MorphekvgServerProcess server_;
    std::unique_ptr<morphekvg::RemoteClient> client_;
};

#if defined(MORPHEKVG_ENABLE_PLUGIN_FIXTURE) && defined(MORPHEKVG_PLUGIN_SO)
/// GTest fixture owning a real ephemeral `morphekvg_server` + dlopen'd `libmorphekvg.so` plugin.
class MorphekvgPluginFixture : public ::testing::Test {
protected:
    virtual std::string plugin_so_path() const {
        return MORPHEKVG_PLUGIN_SO;
    }

    void SetUp() override {
        had_prev_endpoints_env_ = false;
        prev_endpoints_env_.clear();
        modified_endpoints_env_ = false;

        server_.start(cluster_id_);

        const char* prev = std::getenv("IRODS_MORPHEKVG_ENDPOINTS");
        if (prev != nullptr) {
            had_prev_endpoints_env_ = true;
            prev_endpoints_env_ = prev;
        }
        ASSERT_EQ(::setenv("IRODS_MORPHEKVG_ENDPOINTS", server_.endpoint().c_str(), 1), 0);
        modified_endpoints_env_ = true;

        const std::string so_path = plugin_so_path();
        (void)::dlerror();
        handle_ = ::dlopen(so_path.c_str(), RTLD_NOW | RTLD_GLOBAL);
        if (handle_ == nullptr) {
            const char* err = ::dlerror();
            FAIL() << "Failed to dlopen plugin '" << so_path << "': "
                   << (err != nullptr ? err : "unknown error");
        }

        using factory_t = irods::database* (*)(const std::string&, const std::string&);
        (void)::dlerror();
        void* sym = ::dlsym(handle_, "plugin_factory");
        const char* err = ::dlerror();
        ASSERT_TRUE(sym != nullptr && err == nullptr)
            << "Failed to locate plugin_factory in '" << so_path << "': "
            << (err != nullptr ? err : "unknown error");
        auto factory = reinterpret_cast<factory_t>(sym);

        plugin_ = factory("morphekvg_test_inst", "morphekvg_test_ctx");
        ASSERT_NE(plugin_, nullptr);
    }

    void TearDown() override {
        if (plugin_ != nullptr) {
            (void)plugin_->stop_operation();
            delete plugin_;
            plugin_ = nullptr;
        }
        if (handle_ != nullptr) {
            ::dlclose(handle_);
            handle_ = nullptr;
        }
        if (modified_endpoints_env_) {
            if (had_prev_endpoints_env_) {
                (void)::setenv("IRODS_MORPHEKVG_ENDPOINTS", prev_endpoints_env_.c_str(), 1);
            } else {
                (void)::unsetenv("IRODS_MORPHEKVG_ENDPOINTS");
            }
            modified_endpoints_env_ = false;
            had_prev_endpoints_env_ = false;
            prev_endpoints_env_.clear();
        }
        server_.stop();
    }

    uint32_t cluster_id_ = 1;
    MorphekvgServerProcess server_;
    void* handle_ = nullptr;
    irods::database* plugin_ = nullptr;
    bool had_prev_endpoints_env_ = false;
    bool modified_endpoints_env_ = false;
    std::string prev_endpoints_env_;
};
#endif
#endif // !MORPHEKVG_SERVER_PROCESS_ONLY

} // namespace irods::morphekvg_test
