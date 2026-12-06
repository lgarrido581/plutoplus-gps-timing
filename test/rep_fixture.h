// The test-only linker wrapper keeps the actual daemon main and libzmq REP
// socket, but lets libzmq reserve an available loopback port atomically.
#include <chrono>
#include <poll.h>
#include <sys/wait.h>

static int fixture_endpoint_fd = -1;
extern "C" int __real_zmq_bind(void *, const char *);
extern "C" int __wrap_zmq_bind(void *socket, const char *endpoint) {
    if (fixture_endpoint_fd < 0) return __real_zmq_bind(socket, endpoint);
    if (__real_zmq_bind(socket, "tcp://127.0.0.1:*") != 0) return -1;
    char address[256] = {};
    size_t size = sizeof address;
    if (zmq_getsockopt(socket, ZMQ_LAST_ENDPOINT, address, &size) != 0) return -1;
    // One small atomic write to a dedicated, empty pipe cannot fill the pipe.
    ssize_t sent;
    do { sent = write(fixture_endpoint_fd, address, sizeof address); }
    while (sent < 0 && errno == EINTR);
    close(fixture_endpoint_fd);
    fixture_endpoint_fd = -1;
    if (sent != static_cast<ssize_t>(sizeof address)) { errno = EIO; return -1; }
    return 0;
}

static std::string fixture_endpoint(int fd) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    char address[256] = {};
    size_t received = 0;
    while (received < sizeof address) {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) throw std::runtime_error("daemon endpoint startup timeout");
        struct pollfd ready = {fd, POLLIN, 0};
        int rc = poll(&ready, 1, static_cast<int>(remaining));
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) throw std::runtime_error("daemon endpoint startup timeout/error");
        ssize_t n = read(fd, address + received, sizeof address - received);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("daemon exited before reporting endpoint");
        received += static_cast<size_t>(n);
    }
    if (address[sizeof address - 1] != '\0' ||
        strncmp(address, "tcp://127.0.0.1:", 16) != 0)
        throw std::runtime_error("invalid daemon endpoint");
    return address;
}

static pid_t start_fixture(const std::string &serial, const std::string &idfile,
                           std::string &endpoint) {
    int channel[2];
    if (pipe(channel) != 0) throw std::runtime_error("endpoint pipe");
    pid_t child = fork();
    if (child < 0) {
        close(channel[0]); close(channel[1]);
        throw std::runtime_error("daemon fork");
    }
    if (child == 0) {
        close(channel[0]);
        fixture_endpoint_fd = channel[1];
        std::vector<std::string> args = {"fixture", "--bind", "127.0.0.1", "--port", "0",
            "--serial-file", serial, "--radio-id-file", idfile};
        std::vector<char *> argv;
        for (auto &arg : args) argv.push_back(&arg[0]);
        argv.push_back(nullptr);
        _exit(daemon_main(static_cast<int>(args.size()), argv.data()));
    }
    close(channel[1]);
    try { endpoint = fixture_endpoint(channel[0]); }
    catch (...) {
        close(channel[0]);
        kill(child, SIGKILL);
        int status;
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        throw;
    }
    close(channel[0]);
    return child;
}

// A signal can interrupt a libzmq worker rather than the REP thread. Wake the
// REP socket as well, and bound fixture cleanup even if startup failed.
static bool stop_fixture(pid_t child, void *ctx, const std::string &endpoint) {
    if (child <= 0) return false;
    kill(child, SIGTERM);
    void *wake = zmq_socket(ctx, ZMQ_REQ);
    int linger = 0;
    zmq_setsockopt(wake, ZMQ_LINGER, &linger, sizeof linger);
    zmq_connect(wake, endpoint.c_str());
    int status = 0;
    for (int i = 0; i < 200; ++i) {
        if (waitpid(child, &status, WNOHANG) == child) {
            zmq_close(wake);
            return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        }
        if (i == 5) zmq_send(wake, "ping", 4, ZMQ_DONTWAIT);
        usleep(10000);
    }
    zmq_close(wake);
    kill(child, SIGKILL);
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    return false;
}
