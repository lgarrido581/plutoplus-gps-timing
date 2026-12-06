// pluto_ctld -- GPS-anchored capture-control daemon (ZMQ REP @ :5562) for the
// Pluto+ GPS-timing firmware. The WRITE counterpart to the read-only telemetry
// daemon (pluto_zmqd, :5560/:5561): it tunes the AD9361 and performs a PPS-gated,
// GPS-anchored IQ capture, returning a SigMF (meta + raw ci16_le IQ) pair.
//
// Contract: docs/PLUTO_ZMQ_CTL_ICD.md (api "dsn.pluto_zmq.ctl/1"). The capture core
// is capture_core.c (a refactor of the validated DSN/sdr-stack iq_capture.c).
//
// Ops on one REP socket (strict REQ/REP lockstep -- EXACTLY one reply each):
//   ping     -> 1 frame  {"pong":true,"api":"dsn.pluto_zmq.ctl/1",...,"caps":[...]}
//   capture  -> 2 frames [meta-json, iq-bytes] on success; 1 frame {"error":...} on failure
//   stream_start / stream_stop / stream_status -> 1 frame {"ok":...,"stream":{...}} or
//            {"error":...}: a continuous GPS-timed stream to a receiver (stream_core.c,
//            iqwire.h). While it runs the radio is the stream's, so capture is refused.
//   tx_load (+ ci16 frame) / tx_start / tx_stop / tx_status -> 1 frame {"ok":...,"tx":{...}}
//   tdd_status -> 1 frame {"ok":true,"tdd":{...}}: the axi_tdd gate (registers + latched)
// The client decides success purely by frame count, so on ANY failure send exactly
// one frame, and on success exactly two.
//
// Bind: all interfaces (0.0.0.0) by default; ZMQ_BIND overrides. WRITE interface --
// keep it on the trusted private LAN only (see the ICD security section).
//
// SPDX-License-Identifier: MIT
#include <zmq.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cerrno>
#include <cstring>
#include <map>
#include <string>

#include "capture_core.h"
#include "stream_core.h"
#include "tx_core.h"

// Fail-closed JSON subset for the additive stream_release preconditions only.
// Legacy operations retain their existing readers. Escapes/non-ASCII and arrays
// are deliberately unsupported: neither endpoint/token nor core status needs them.
namespace release_json {
typedef std::map<std::string, std::string> Fields;
class Reader {
    const std::string &s;
    size_t p;
    void ws() { while (p < s.size() && (s[p]==' ' || s[p]=='\t' || s[p]=='\r' || s[p]=='\n')) ++p; }
    bool take(char c) { ws(); if (p == s.size() || s[p] != c) return false; ++p; return true; }
    bool digit() const { return p < s.size() && s[p] >= '0' && s[p] <= '9'; }
    bool text(std::string &out) {
        if (!take('"')) return false;
        size_t begin = p;
        while (p < s.size() && s[p] != '"') {
            unsigned char c = s[p++];
            if (c < 0x20 || c >= 0x7f || c == '\\') return false;
        }
        if (p == s.size()) return false;
        out = s.substr(begin, p - begin); ++p; return true;
    }
    bool value(unsigned depth) {
        ws(); if (p == s.size()) return false;
        if (s[p] == '{') { Fields nested; return object(nested, depth + 1); }
        if (s[p] == '"') { std::string ignored; return text(ignored); }
        for (const char *word : {"true", "false", "null"}) {
            size_t n = std::char_traits<char>::length(word);
            if (s.compare(p, n, word) == 0) { p += n; return true; }
        }
        if (s[p] == '-') ++p;
        if (!digit()) return false;
        if (s[p] == '0') ++p;
        else while (digit()) ++p;
        if (p < s.size() && s[p] == '.') {
            ++p; if (!digit()) return false; while (digit()) ++p;
        }
        if (p < s.size() && (s[p] == 'e' || s[p] == 'E')) {
            ++p; if (p < s.size() && (s[p] == '+' || s[p] == '-')) ++p;
            if (!digit()) return false;
            while (digit()) ++p;
        }
        return true;
    }
    bool object(Fields &out, unsigned depth) {
        if (depth > 8 || !take('{')) return false;
        ws(); if (p < s.size() && s[p] == '}') { ++p; return true; }
        do {
            std::string key;
            if (!text(key) || out.count(key) || !take(':')) return false;
            ws(); size_t begin = p;
            if (!value(depth)) return false;
            out[key] = s.substr(begin, p - begin);
            ws(); if (p < s.size() && s[p] == '}') { ++p; return true; }
        } while (take(','));
        return false;
    }
public:
    explicit Reader(const std::string &input) : s(input), p(0) {}
    bool read(Fields &out) { out.clear(); if (!object(out, 0)) return false; ws(); return p == s.size(); }
};
inline bool read(const std::string &s, Fields &out) { return Reader(s).read(out); }
inline std::string string(const Fields &f, const char *key) {
    Fields::const_iterator i = f.find(key);
    if (i == f.end() || i->second.size() < 2 || i->second.front() != '"' || i->second.back() != '"') return "";
    return i->second.substr(1, i->second.size() - 2);
}
}

static volatile sig_atomic_t g_stop = 0;
static void on_term(int) { g_stop = 1; }

static const char *API = "dsn.pluto_zmq.ctl/1";

static double now_unix() {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

// ---- tiny flat-JSON readers (the request is one flat object from json.dumps) ----

// Index just past `"key":` (whitespace skipped), or std::string::npos.
static size_t jpos(const std::string &s, const char *key) {
    std::string pat = "\"";
    pat += key;
    pat += "\"";
    size_t p = s.find(pat);
    if (p == std::string::npos) return std::string::npos;
    p = s.find(':', p + pat.size());
    if (p == std::string::npos) return std::string::npos;
    p++;
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n')) p++;
    return p;
}

// Numeric token at `key`; returns true and sets *out if present & parseable.
static bool jnum(const std::string &s, const char *key, double *out) {
    size_t p = jpos(s, key);
    if (p == std::string::npos) return false;
    size_t q = p;
    while (q < s.size()) {
        char c = s[q];
        if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' ||
            c == 'e' || c == 'E') q++;
        else break;
    }
    if (q == p) return false;
    *out = atof(s.substr(p, q - p).c_str());
    return true;
}

static bool jbool(const std::string &s, const char *key, bool dflt) {
    size_t p = jpos(s, key);
    if (p == std::string::npos) return dflt;
    if (s.compare(p, 4, "true") == 0) return true;
    if (s.compare(p, 5, "false") == 0) return false;
    return dflt;
}

// String token at `key` (no escape handling needed for our fields).
static std::string jstr(const std::string &s, const char *key) {
    size_t p = jpos(s, key);
    if (p == std::string::npos || s[p] != '"') return "";
    size_t q = s.find('"', p + 1);
    if (q == std::string::npos) return "";
    return s.substr(p + 1, q - (p + 1));
}

static std::string json_escape(const std::string &s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if (c == '\n') o += "\\n";
        else if (c == '\r') o += "\\r";
        else if ((unsigned char)c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += c;
    }
    return o;
}

// ---- radio identity (ping "radio_id") -----------------------------------------

// Read once at startup (main); empty = identity unavailable, so ping omits radio_id.
static std::string g_radio_id;

// false = directory entry absent. Existing symlinks/special/unreadable files are
// unusable, never absent. O_NOFOLLOW and inode comparison also reject read races.
static bool read_small_file(const std::string &path, std::string &out) {
    out.clear();
    struct stat entry;
    if (lstat(path.c_str(), &entry) != 0) return errno != ENOENT;
    if (!S_ISREG(entry.st_mode)) return true;
    int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return true;
    struct stat st;
    char b[4097];
    size_t n = 0;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
        st.st_dev == entry.st_dev && st.st_ino == entry.st_ino) {
        while (n < sizeof b) {
            ssize_t r = read(fd, b + n, sizeof b - n);
            if (r < 0 && errno == EINTR) continue;
            if (r < 0) { n = sizeof b; break; }          // read error: unusable
            if (r == 0) break;
            n += (size_t)r;
        }
        if (n < sizeof b) out.assign(b, n);
    }
    close(fd);
    return true;
}

static std::string trim_ws(const std::string &s) {
    const char *ws = " \t\r\n\v\f";
    size_t b = s.find_first_not_of(ws);
    if (b == std::string::npos) return "";
    return s.substr(b, s.find_last_not_of(ws) - b + 1);
}

// 1..64 printable ASCII, no quote/backslash: safe in JSON and in any client UI.
static bool radio_id_ok(const std::string &id) {
    if (id.empty() || id.size() > 64) return false;
    for (size_t i = 0; i < id.size(); ++i) {
        unsigned char c = (unsigned char)id[i];
        if (c < 0x20 || c > 0x7e || c == '"' || c == '\\') return false;
    }
    return true;
}

static bool new_stream_generation(std::string &token);   // 128-bit /dev/urandom hex

// Publish a complete, fsynced inode with link(): unlike rename(), an existing
// final directory entry (including a dangling symlink) can never be replaced.
// 1 = created, 0 = another entry won (caller must re-read), -1 = I/O failure.
static int write_id_atomically(const std::string &dir, const std::string &path,
                               const std::string &id) {
    // The 128-bit random candidate id makes each attempt's staging name unique.
    // O_EXCL refuses every pre-existing object without opening it (even a FIFO).
    std::string tmp = path + ".tmp." + id;
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    std::string data = id + "\n";
    size_t n = 0;
    while (n < data.size()) {
        ssize_t w = write(fd, data.data() + n, data.size() - n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        n += (size_t)w;
    }
    bool ok = n == data.size() && fchmod(fd, 0644) == 0 && fsync(fd) == 0;
    if (close(fd) != 0) ok = false;
    if (!ok) { unlink(tmp.c_str()); return -1; }
    int published = link(tmp.c_str(), path.c_str());
    int error = errno;
    if (unlink(tmp.c_str()) != 0) return -1;
    if (published != 0) return error == EEXIST ? 0 : -1;
    int dfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dfd < 0) return -1;
    bool durable = fsync(dfd) == 0;
    if (close(dfd) != 0) durable = false;
    // Keep the complete published file on a durability failure, but report failure
    // so main logs identity unavailable and this lifetime's ping omits radio_id.
    return durable ? 1 : -1;
}

// Identity for ping (PROTOCOL.md section 5): serial_path if it holds a usable id, else
// id_path, created once with a random 128-bit hex id. "" = unavailable (ping omits it).
static std::string load_radio_id(const std::string &serial_path, const std::string &id_path) {
    std::string raw;
    if (read_small_file(serial_path, raw) && radio_id_ok(trim_ws(raw))) return trim_ws(raw);
    if (read_small_file(id_path, raw)) {
        // An existing but unusable radio-id is left alone (never silently re-identify).
        std::string id = trim_ws(raw);
        return radio_id_ok(id) ? id : "";
    }
    size_t slash = id_path.rfind('/');
    std::string dir = slash == std::string::npos ? "." : (slash == 0 ? "/" : id_path.substr(0, slash));
    if (mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) return "";
    std::string id;
    if (!new_stream_generation(id)) return "";
    int result = write_id_atomically(dir, id_path, id);
    if (result == 1) return id;
    if (result == 0 && read_small_file(id_path, raw)) {
        id = trim_ws(raw);
        if (radio_id_ok(id)) return id;
    }
    return "";
}

// ---- replies ---------------------------------------------------------------

static void send_one(void *sock, const std::string &s) {
    zmq_send(sock, s.data(), s.size(), 0);
}

static void send_error(void *sock, const std::string &msg) {
    std::string r = "{\"error\":\"";
    r += json_escape(msg);
    r += "\",\"api\":\"";
    r += API;
    r += "\"}";
    send_one(sock, r);
}

// caps: what this build's capture op can do, so a client can size and schedule captures
// (absent on older builds: ~0.65 s windows of 1.5x the capture, armed 0.35 s before t0).
//   held_arm     the PPS window is released only once the buffer is queued: a capture
//                fits in offset + samples + 10 ms + 4096 samples <= 1 s - 20 ms, and
//                t0_gps must lead by more than that window + 20 ms
//   zero_copy    the IQ frame is sent straight from the DMA buffer
//   start_check  ctl:start_check_ms / ctl:start_edge_latched in the meta
//   stream       stream_start / stream_stop / stream_status (iqwire.h blocks, ZMQ PUSH)
//   tx           tx_load (+ ci16 frame) / tx_start / tx_stop / tx_status: cyclic TX1, its
//                start marked in a running stream (iqwire TX_START / TX_HASH)
//   tdd_status   the axi_tdd gate's registers and what this daemon last latched
// max_block_size: the kernel's DMA block cap (bytes); samples x 4 must fit in it.
static void send_ping(void *sock) {
    char b[320];
    snprintf(b, sizeof b,
             "{\"pong\":true,\"api\":\"%s\",\"schema\":\"dsn.health/1\",\"t_unix\":%.3f,"
             "\"caps\":[\"held_arm\",\"zero_copy\",\"start_check\",\"stream\",\"tx\","
             "\"tdd_status\",\"stream_release\",\"radio_id\"],\"max_block_size\":%lld",
             API, now_unix(), capture_block_cap());
    std::string r = b;
    if (!g_radio_id.empty()) r += ",\"radio_id\":\"" + json_escape(g_radio_id) + "\"";
    r += "}";
    send_one(sock, r);
}

static void send_tdd_status(void *sock) {
    char st[1024];
    capture_tdd_status(st, sizeof st);
    std::string r = "{\"ok\":true,\"api\":\"";
    r += API;
    r += "\",\"tdd\":";
    r += st;
    r += "}";
    send_one(sock, r);
}

// ---- capture dispatch ------------------------------------------------------

// Coexistence lock with xo_correct.sh. While a capture holds the AD9361, the
// xo discipline daemon must NOT write `xo_correction` -- that re-derives the chip
// clocks and snaps the sample rate back to the default, which would reconfigure the
// data path under an in-flight DMA and wedge the capture (errno-110). pluto_ctld
// drops this file for the duration of capture_run(); xo_correct.sh skips its
// correction while a FRESH lock is present (it ignores a stale one via find -mmin,
// so a crashed daemon can't block discipline forever -- and /tmp is tmpfs, cleared
// on reboot). Best-effort: a missing file just means no extra protection.
static const char *CAP_LOCK_PATH = "/tmp/pluto_ctld.capturing";
static void cap_lock_acquire(void) {
    int fd = open(CAP_LOCK_PATH, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) return;
    char b[16];
    int n = snprintf(b, sizeof b, "%ld\n", (long)getpid());
    if (n > 0) { ssize_t w = write(fd, b, (size_t)n); (void)w; }
    close(fd);
}
static void cap_lock_release(void) { unlink(CAP_LOCK_PATH); }

// Zero-copy IQ frame. zmq calls this (on its I/O thread) once it no longer needs the
// bytes -- after they are written to the socket, or dropped with a vanished peer.
static void iq_sent(void *data, void *hint) {
    (void)data;
    char c = 1;
    ssize_t w = write((int)(intptr_t)hint, &c, 1);
    (void)w;
}
static const int IQ_SEND_TIMEOUT_MS = 30000;    // 118 MB goes out in ~2.5 s on GbE

// Wait up to wait_ms for zmq to let go of a reply's IQ, then free its DMA buffer.
static bool finish_send(capture_result_t *res, int pfd[2], int wait_ms) {
    struct pollfd p;
    p.fd = pfd[0]; p.events = POLLIN; p.revents = 0;
    if (poll(&p, 1, wait_ms) != 1) return false;
    char c;
    ssize_t r = read(pfd[0], &c, 1);
    (void)r;
    capture_release(res);
    close(pfd[0]);
    close(pfd[1]);
    return true;
}

// A reply zmq had not finished sending (stalled peer). Its buffer stays allocated, and
// the next capture would fail to create one, until zmq lets go of it.
static capture_result_t g_unsent;
static int g_unsent_fd[2] = {-1, -1};

static void handle_capture(void *sock, const std::string &body) {
    capture_req_t req;
    memset(&req, 0, sizeof req);

    if (stream_running()) {          // one radio owner: the stream has the AD9361
        send_error(sock, "radio is streaming (stream_stop first)");
        return;
    }

    if (g_unsent_fd[0] >= 0) {
        if (!finish_send(&g_unsent, g_unsent_fd, 5000)) {
            send_error(sock, "previous capture's IQ is still being sent");
            return;
        }
        g_unsent_fd[0] = g_unsent_fd[1] = -1;
    }

    double v;
    if (!jnum(body, "freq_hz", &v))        { send_error(sock, "missing freq_hz"); return; }
    req.freq_hz = (long long)v;
    if (!jnum(body, "sample_rate_hz", &v)) { send_error(sock, "missing sample_rate_hz"); return; }
    req.rate_hz = (long long)v;
    if (!jnum(body, "samples", &v))        { send_error(sock, "missing samples"); return; }
    req.samples = (size_t)v;

    req.require_gps = jbool(body, "require_gps", true);
    req.tdd_sync    = jbool(body, "tdd_sync", false);
    if (jnum(body, "gain_db", &v))        { req.gain_db = v; req.have_gain = 1; }
    if (jnum(body, "t0_gps", &v))         { req.t0_gps = v; req.have_t0 = 1; }
    if (jnum(body, "offset_samples", &v)) { req.offset_samples = (long long)v; }

    std::string node = jstr(body, "node_id");      // keep alive for req.node_id
    if (!node.empty()) req.node_id = node.c_str();

    double la, lo, al;
    if (jnum(body, "lat", &la) && jnum(body, "lon", &lo) && jnum(body, "alt", &al)) {
        req.lat = la; req.lon = lo; req.alt = al; req.have_pos = 1;
    }

    capture_result_t res;
    cap_lock_acquire();              /* pause xo_correct's rate-disturbing write */
    int rc = capture_run(&req, &res);
    cap_lock_release();
    if (rc != 0) {
        send_error(sock, res.err[0] ? res.err : "capture failed");
        return;
    }

    // success: exactly two frames [meta, iq]. The IQ goes out zero-copy from the DMA
    // buffer; release the buffer only after zmq is done with it.
    zmq_send(sock, res.meta_json, strlen(res.meta_json), ZMQ_SNDMORE);
    int pfd[2];
    if (pipe(pfd) != 0) {                       // no pipe: fall back to a copying send
        zmq_send(sock, res.iq, res.iq_len, 0);
        capture_release(&res);
        return;
    }
    zmq_msg_t m;
    zmq_msg_init_data(&m, res.iq, res.iq_len, iq_sent, (void *)(intptr_t)pfd[1]);
    if (zmq_msg_send(&m, sock, 0) < 0) zmq_msg_close(&m);   // close runs iq_sent
    if (!finish_send(&res, pfd, IQ_SEND_TIMEOUT_MS)) {
        // zmq still holds the bytes: never free memory it may still read. Park the
        // buffer; the next capture request finishes the release.
        fprintf(stderr, "pluto_ctld: IQ send not finished after %d s; buffer kept\n",
                IQ_SEND_TIMEOUT_MS / 1000);
        g_unsent = res;
        g_unsent_fd[0] = pfd[0];
        g_unsent_fd[1] = pfd[1];
    }
}

// ---- stream dispatch -------------------------------------------------------

// A receiver endpoint like tcp://192.168.50.20:5563 (kept to a safe character set).
static bool endpoint_ok(const std::string &e) {
    if (e.size() < 7 || e.size() >= sizeof(((stream_req_t *)0)->connect)) return false;
    for (size_t i = 0; i < e.size(); ++i) {
        char c = e[i];
        if (!(isalnum((unsigned char)c) || c == ':' || c == '/' || c == '.' || c == '-' ||
              c == '_' || c == '[' || c == ']')) return false;
    }
    return e.compare(0, 6, "tcp://") == 0;
}

// Owned only by the REP dispatch thread. A fresh random token prevents ABA both
// on same-receiver restarts and across daemon lifetimes. Empty before first start.
static std::string g_stream_generation;
static bool new_stream_generation(std::string &token) {
    unsigned char bytes[16];
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t n = 0;
    while (n < sizeof bytes) {
        ssize_t r = read(fd, bytes + n, sizeof bytes - n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { close(fd); return false; }
        n += (size_t)r;
    }
    close(fd);
    token.clear();
    const char *hex = "0123456789abcdef";
    for (size_t i = 0; i < sizeof bytes; ++i) {
        token += hex[bytes[i] >> 4]; token += hex[bytes[i] & 15];
    }
    return true;
}

static void send_stream(void *sock, bool ok, const char *status) {
    std::string r = ok ? "{\"ok\":true" : "{\"ok\":false";
    r += ",\"api\":\"";
    r += API;
    r += "\",\"stream\":";
    r += status;
    r += ",\"stream_generation\":\"" + g_stream_generation + "\"}";
    send_one(sock, r);
}

// This compiled stream_core exposes plain RX only. Accept its exact known status
// schema (optionally an explicit dechirp:false), never infer plain RX from an
// arbitrary status with the dechirp field missing. Future modes fail closed.
static bool plain_rx_status(const char *status, const std::string &receiver) {
    release_json::Fields f;
    if (!release_json::read(status, f)) return false;
    const char *keys[] = {"state", "connect", "sample_rate_hz", "center_freq_hz",
        "channels", "block_samples", "blocks_queued", "ticks_per_sample", "epoch",
        "epochs", "epoch_t0_s", "blocks", "seconds", "MBps", "lag_ms", "max_lag_ms",
        "xo_locked_at_start", "ensm_was", "ended", "error"};
    for (const char *key : keys) if (!f.count(key)) return false;
    if (f.count("dechirp") && f["dechirp"] != "false") return false;
    if (f.size() != sizeof keys / sizeof keys[0] + f.count("dechirp")) return false;
    std::string state = release_json::string(f, "state");
    if ((state != "streaming" && state != "arming") ||
        release_json::string(f, "connect") != receiver ||
        (f["channels"] != "1" && f["channels"] != "2")) return false;
    // Known core numeric fields must remain numeric, not null/string/bool/object.
    for (size_t i = 2; i < 16; ++i) {
        char c = f[keys[i]][0];
        if (!(c == '-' || (c >= '0' && c <= '9'))) return false;
    }
    if (f["xo_locked_at_start"] != "true" && f["xo_locked_at_start"] != "false") return false;
    if (f["ensm_was"][0] != '"' || f["error"][0] != '"') return false;
    release_json::Fields ended;
    if (!release_json::read(f["ended"], ended) || ended.size() != 6) return false;
    for (const char *key : {"overflow", "lag", "send", "refill", "arm", "no_edge"}) {
        if (!ended.count(key) || ended[key].empty() ||
            ended[key][0] < '0' || ended[key][0] > '9') return false;
    }
    return true;
}

static void send_stream_error(void *sock, const std::string &message) {
    send_one(sock, "{\"error\":\"" + json_escape(message) + "\",\"api\":\"" + API +
        "\",\"stream_generation\":\"" + g_stream_generation + "\"}");
}

static void handle_stream(void *sock, void *zctx, const std::string &op, const std::string &body) {
    char st[1024];
    if (op == "stream_status") {
        stream_status(st, sizeof st);
        send_stream(sock, true, st);
        return;
    }
    if (op == "stream_stop") {
        int rc = stream_stop(st, sizeof st);
        send_stream(sock, rc == 0, st);
        return;
    }
    if (op == "stream_release") {
        release_json::Fields request;
        if (!release_json::read(body, request) || request.size() != 3 ||
            release_json::string(request, "op") != "stream_release") {
            send_stream_error(sock, "invalid stream_release request"); return;
        }
        std::string ep = release_json::string(request, "connect");
        std::string gen = release_json::string(request, "generation");
        stream_status(st, sizeof st);
        // tx_status clears DAC underflow bits while TX runs. Use the existing
        // side-effect-free snapshot first, so even refusal never writes TX/RF.
        // Only this REP thread can tx_start/load; the RX worker only reads TX.
        uint32_t live_after; int latency; uint64_t length, hash; unsigned tx_gen;
        if (tx_start_info(&live_after, &latency, &length, &hash, &tx_gen)) {
            send_stream_error(sock, "stream_release refused: cyclic TX running"); return;
        }
        char tx[512] = "";
        tx_status(tx, sizeof tx);
        release_json::Fields tx_fields;
        if (!endpoint_ok(ep) || gen.empty() || gen != g_stream_generation ||
            !stream_running() || !plain_rx_status(st, ep) ||
            !release_json::read(tx, tx_fields) || tx_fields["running"] != "false") {
            send_stream_error(sock, "stream_release precondition failed"); return;
        }
        int rc = stream_stop(st, sizeof st);
        send_stream(sock, rc == 0, st);
        return;
    }
    stream_req_t req;                   // stream_start
    memset(&req, 0, sizeof req);
    std::string ep = jstr(body, "connect");
    if (!endpoint_ok(ep)) {
        send_stream_error(sock, "stream_start needs \"connect\": \"tcp://HOST:PORT\"");
        return;
    }
    snprintf(req.connect, sizeof req.connect, "%s", ep.c_str());
    double v;
    if (!jnum(body, "freq_hz", &v))        { send_stream_error(sock, "missing freq_hz"); return; }
    req.freq_hz = (long long)v;
    if (!jnum(body, "sample_rate_hz", &v)) { send_stream_error(sock, "missing sample_rate_hz"); return; }
    req.rate_hz = (long long)v;
    if (jnum(body, "gain_db", &v)) { req.gain_db = v; req.have_gain = 1; }
    req.channels = jnum(body, "channels", &v) ? (int)v : 1;
    req.block_ms = jnum(body, "block_ms", &v) ? v : 100.0;
    req.nblocks  = jnum(body, "blocks", &v) ? (int)v : 8;
    long long txr = tx_rate();
    if (txr > 0 && (txr > req.rate_hz + 2 || txr < req.rate_hz - 2)) {   // RX and TX share the rate
        char m[160];
        snprintf(m, sizeof m, "TX is loaded at %lld S/s: stream at the same rate (or tx_stop first)", txr);
        send_stream_error(sock, m);
        return;
    }
    if (g_unsent_fd[0] >= 0) {          // a capture reply's buffer still held by zmq
        if (!finish_send(&g_unsent, g_unsent_fd, 5000)) {
            send_stream_error(sock, "previous capture's IQ is still being sent");
            return;
        }
        g_unsent_fd[0] = g_unsent_fd[1] = -1;
    }
    char err[256] = "";
    std::string generation;
    if (!new_stream_generation(generation)) {
        send_stream_error(sock, "stream generation entropy unavailable"); return;
    }
    if (stream_start(zctx, &req, err, sizeof err) != 0) {
        send_stream_error(sock, std::string("stream_start: ") + err);
        return;
    }
    g_stream_generation = generation;
    stream_status(st, sizeof st);
    send_stream(sock, true, st);
}

// ---- tx dispatch -------------------------------------------------------------

static void send_tx(void *sock, bool ok, const char *status) {
    std::string r = ok ? "{\"ok\":true" : "{\"ok\":false";
    r += ",\"api\":\"";
    r += API;
    r += "\",\"tx\":";
    r += status;
    r += "}";
    send_one(sock, r);
}

static void handle_tx(void *sock, const std::string &op, const std::string &body,
                      const std::string &payload) {
    char st[512], err[256] = "";
    if (op == "tx_status") {
        tx_status(st, sizeof st);
        send_tx(sock, true, st);
        return;
    }
    if (op == "tx_stop") {
        int rc = tx_stop(st, sizeof st);
        send_tx(sock, rc == 0, st);
        return;
    }
    if (op == "tx_start") {
        if (tx_start(err, sizeof err) != 0) { send_error(sock, std::string("tx_start: ") + err); return; }
        tx_status(st, sizeof st);
        send_tx(sock, true, st);
        return;
    }
    // tx_load: frame 0 = this JSON, frame 1 = ci16 I/Q (one cyclic period)
    if (stream_running()) {          // TX tuning can disturb a running RX stream
        send_error(sock, "tx_load while streaming: load TX first, then stream_start, then tx_start");
        return;
    }
    if (g_unsent_fd[0] >= 0) {
        send_error(sock, "previous capture's IQ is still being sent");
        return;
    }
    tx_req_t req;
    memset(&req, 0, sizeof req);
    double v;
    if (!jnum(body, "freq_hz", &v))        { send_error(sock, "missing freq_hz"); return; }
    req.freq_hz = (long long)v;
    if (!jnum(body, "sample_rate_hz", &v)) { send_error(sock, "missing sample_rate_hz"); return; }
    req.rate_hz = (long long)v;
    req.gain_db = jnum(body, "gain_db", &v) ? v : -10.0;
    req.bandwidth_hz = jnum(body, "bandwidth_hz", &v) ? (long long)v : 0;
    req.latency_samples = jnum(body, "latency_samples", &v) ? (int)v : -1;
    if (tx_load(&req, payload.data(), payload.size(), err, sizeof err) != 0) {
        send_error(sock, std::string("tx_load: ") + err);
        return;
    }
    tx_status(st, sizeof st);
    send_tx(sock, true, st);
}

// ---- main ------------------------------------------------------------------

int main(int argc, char **argv) {
    std::string bind_ip = "0.0.0.0";
    int port = 5562;
    std::string serial_file = "/mnt/jffs2/serial.txt";
    std::string radio_id_file = "/mnt/jffs2/dsn-control/radio-id";
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--bind" && i + 1 < argc) bind_ip = argv[++i];
        else if (a == "--port" && i + 1 < argc) port = atoi(argv[++i]);
        else if (a == "--serial-file" && i + 1 < argc) serial_file = argv[++i];
        else if (a == "--radio-id-file" && i + 1 < argc) radio_id_file = argv[++i];
        else if (a == "-h" || a == "--help") {
            printf("usage: pluto_ctld [--bind IP] [--port N] [--serial-file PATH] [--radio-id-file PATH]\n");
            return 0;
        }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);

    void *ctx = zmq_ctx_new();
    void *rep = zmq_socket(ctx, ZMQ_REP);
    int linger = 0;
    zmq_setsockopt(rep, ZMQ_LINGER, &linger, sizeof linger);

    std::string ep = "tcp://" + bind_ip + ":" + std::to_string(port);
    if (zmq_bind(rep, ep.c_str()) != 0) {
        fprintf(stderr, "pluto_ctld: bind %s failed: %s\n", ep.c_str(),
                zmq_strerror(zmq_errno()));
        return 1;
    }
    fprintf(stderr, "pluto_ctld: REP %s (capture-control)\n", ep.c_str());

    g_radio_id = load_radio_id(serial_file, radio_id_file);   // once; "" => ping omits it
    if (g_radio_id.empty()) fprintf(stderr, "pluto_ctld: radio_id unavailable\n");
    else fprintf(stderr, "pluto_ctld: radio_id %s\n", g_radio_id.c_str());

    while (!g_stop) {
        zmq_msg_t m;
        zmq_msg_init(&m);
        int n = zmq_msg_recv(&m, rep, 0);
        if (n < 0) {
            zmq_msg_close(&m);
            if (zmq_errno() == EINTR) continue;
            break;
        }
        std::string raw((char *)zmq_msg_data(&m), zmq_msg_size(&m));
        zmq_msg_close(&m);

        // Extra request frames: tx_load's samples ride in the second; any further are
        // drained so a stray multipart can't desync the REP socket.
        std::string payload;
        int more = 0, nextra = 0;
        size_t mlen = sizeof more;
        while (zmq_getsockopt(rep, ZMQ_RCVMORE, &more, &mlen) == 0 && more) {
            zmq_msg_t extra; zmq_msg_init(&extra);
            if (zmq_msg_recv(&extra, rep, 0) < 0) { zmq_msg_close(&extra); break; }
            if (nextra++ == 0)
                payload.assign((const char *)zmq_msg_data(&extra), zmq_msg_size(&extra));
            zmq_msg_close(&extra);
        }

        // Dispatch (spec §1): a body starting with '{' is a JSON object -> use its
        // "op"; otherwise the raw frame text IS the op (so bare "ping" works).
        std::string body = raw;
        size_t s = body.find_first_not_of(" \t\r\n");
        std::string op;
        if (s != std::string::npos && body[s] == '{') {
            op = jstr(body, "op");
        } else {
            size_t e = body.find_last_not_of(" \t\r\n");
            op = (s == std::string::npos) ? "" : body.substr(s, e - s + 1);
        }

        if (op == "ping") {
            send_ping(rep);
        } else if (op == "tdd_status") {
            send_tdd_status(rep);
        } else if (op == "capture") {
            handle_capture(rep, body);
        } else if (op == "stream_start" || op == "stream_stop" || op == "stream_status" ||
                   op == "stream_release") {
            handle_stream(rep, ctx, op, body);
        } else if (op == "tx_load" || op == "tx_start" || op == "tx_stop" || op == "tx_status") {
            handle_tx(rep, op, body, payload);
        } else {
            send_error(rep, std::string("unknown op ") + op);
        }
    }

    fprintf(stderr, "pluto_ctld: shutting down\n");
    if (stream_running()) {
        char st[1024];
        stream_stop(st, sizeof st);
    }
    if (tx_loaded()) {
        char st[512];
        tx_stop(st, sizeof st);
    }
    zmq_close(rep);
    zmq_ctx_term(ctx);
    return 0;
}
