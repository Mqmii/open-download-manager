// How the downloader behaves against servers with different Range manners.
//
// Splitting a file across connections is only safe when the server honors
// Range. One that ignores it answers every worker with 200 and the whole body,
// and each worker writes that body at its own offset — a file nearly twice the
// right size, reported as finished. These cases pin down all three servers we
// can meet: honest, Range-ignoring, and one that claims Range on the probe and
// then ignores it.
//
// Build: enable ODM_BUILD_TESTS in CMake, then `ctest -C Release`.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "Downloader.h"

#pragma comment(lib, "ws2_32.lib")

namespace {

int g_failures = 0;

void Check(const std::string& what, bool ok, const std::string& detail = {}) {
    std::printf("  [%s] %s%s\n", ok ? "PASS" : "FAIL", what.c_str(),
                detail.empty() ? "" : ("  (" + detail + ")").c_str());
    if (!ok) ++g_failures;
}

enum class Manners {
    Honor,       // proper 206 + Content-Range
    Ignore,      // always 200 + the whole body, Range never honored
    NoLength,    // 200 without Content-Length (streamed until EOF)
    LieOnProbe,  // 206 for the probe's "0-0", then 200 + whole body
    Overrun,     // 206, but the window is WIDER than the one asked for
    RedirectHtml // 302 with an HTML body redirecting to the actual 206 file
};

// The byte the Overrun server pads with. The real body is `i % 251`, so 0xFF
// never occurs in it — any 0xFF on disk is a byte that escaped its window.
constexpr char kPoison = '\xFF';

class Server {
public:
    explicit Server(Manners m, size_t size) : manners_(m), body_(size, '\0') {
        for (size_t i = 0; i < size; ++i) body_[i] = static_cast<char>(i % 251);
    }

    bool Start() {
        sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock_ == INVALID_SOCKET) return false;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        if (bind(sock_, (sockaddr*)&a, sizeof(a)) || listen(sock_, 32)) return false;
        int len = sizeof(a);
        getsockname(sock_, (sockaddr*)&a, &len);
        port_ = ntohs(a.sin_port);
        thread_ = std::thread([this] { Loop(); });
        return true;
    }

    void Stop() {
        if (sock_ != INVALID_SOCKET) { closesocket(sock_); sock_ = INVALID_SOCKET; }
        if (thread_.joinable()) thread_.join();
    }

    std::string Url() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/file.bin";
    }
    const std::string& Body() const { return body_; }
    int Served() const { return served_.load(); }
    int Ranged() const { return ranged_.load(); }

private:
    void Loop() {
        for (;;) {
            SOCKET c = accept(sock_, nullptr, nullptr);
            if (c == INVALID_SOCKET) return;
            std::thread([this, c] { Handle(c); }).detach();
        }
    }

    // "bytes=100-199" -> {100, 199}; end == -1 for an open range.
    static bool ParseRange(const std::string& v, long long* from, long long* to) {
        const size_t eq = v.find('=');
        if (eq == std::string::npos) return false;
        const size_t dash = v.find('-', eq);
        if (dash == std::string::npos) return false;
        *from = atoll(v.substr(eq + 1, dash - eq - 1).c_str());
        const std::string tail = v.substr(dash + 1);
        *to = tail.empty() ? -1 : atoll(tail.c_str());
        return true;
    }

    void Handle(SOCKET c) {
        std::string req;
        char buf[4096];
        while (req.find("\r\n\r\n") == std::string::npos) {
            int n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0) { closesocket(c); return; }
            req.append(buf, n);
        }
        ++served_;
        const bool head = req.rfind("HEAD ", 0) == 0;

        if (manners_ == Manners::RedirectHtml &&
            req.find(" /file.bin ") != std::string::npos) {
            const std::string html = "<html><body>Moved to /real.bin</body></html>";
            std::string r = "HTTP/1.1 302 Found\r\n"
                            "Location: /real.bin\r\n"
                            "Content-Type: text/html\r\n"
                            "Content-Length: " + std::to_string(html.size()) + "\r\n"
                            "Connection: close\r\n\r\n";
            if (!head) r += html;
            send(c, r.data(), (int)r.size(), 0);
            shutdown(c, SD_SEND);
            closesocket(c);
            return;
        }

        std::string low = req;
        for (char& ch : low) ch = (char)tolower((unsigned char)ch);
        long long from = 0, to = -1;
        bool ranged = false;
        const size_t rp = low.find("\r\nrange:");
        if (rp != std::string::npos) {
            const size_t vs = req.find(':', rp + 2) + 1;
            const size_t ve = req.find("\r\n", vs);
            std::string v = req.substr(vs, ve - vs);
            while (!v.empty() && v[0] == ' ') v.erase(0, 1);
            ranged = ParseRange(v, &from, &to);
            if (ranged) ++ranged_;
        }

        const long long total = (long long)body_.size();
        const bool probe = ranged && from == 0 && to == 0;
        bool honor = ranged &&
                     (manners_ == Manners::Honor ||
                      manners_ == Manners::RedirectHtml ||
                      (manners_ == Manners::LieOnProbe && probe));

        if (manners_ == Manners::Overrun && ranged) honor = true;

        std::string hdr, payload;
        if (honor) {
            long long last = (to < 0 || to >= total) ? total - 1 : to;
            const long long len = last - from + 1;
            payload = body_.substr((size_t)from, (size_t)len);
            // A server that answers 206 with MORE than was asked for. This is
            // the case the post-transfer status check cannot see: the reply is
            // a perfectly well-formed 206, it just covers a wider window, and
            // every extra byte lands on top of the chunk that starts where
            // this one ends. The padding is deliberately a byte the real body
            // never contains, so it can be spotted on disk.
            if (manners_ == Manners::Overrun && !probe) {
                const long long over = 4096;
                payload.append((size_t)over, kPoison);
                last += over;
            }
            hdr = "HTTP/1.1 206 Partial Content\r\n"
                  "Content-Range: bytes " + std::to_string(from) + "-" +
                  std::to_string(last) + "/" + std::to_string(total) + "\r\n"
                  "Accept-Ranges: bytes\r\n";
        } else {
            payload = body_;
            hdr = "HTTP/1.1 200 OK\r\n";
        }
        hdr += "Content-Type: application/octet-stream\r\n";
        if (manners_ != Manners::NoLength)
            hdr += "Content-Length: " + std::to_string(payload.size()) + "\r\n";
        hdr += "Connection: close\r\n\r\n";

        send(c, hdr.data(), (int)hdr.size(), 0);
        if (!head) {
            size_t sent = 0;
            while (sent < payload.size()) {
                int n = send(c, payload.data() + sent,
                             (int)std::min<size_t>(65536, payload.size() - sent), 0);
                if (n <= 0) break;
                sent += (size_t)n;
            }
        }
        shutdown(c, SD_SEND);
        closesocket(c);
    }

    Manners     manners_;
    std::string body_;
    SOCKET      sock_ = INVALID_SOCKET;
    uint16_t    port_ = 0;
    std::thread thread_;
    std::atomic<int> served_{0};
    std::atomic<int> ranged_{0};
};

bool FileMatches(const std::string& path, const std::string& want) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    if ((size_t)f.tellg() != want.size()) return false;
    f.seekg(0);
    std::vector<char> got(want.size());
    f.read(got.data(), (std::streamsize)want.size());
    return std::equal(got.begin(), got.end(), want.begin());
}

long long FileSize(const std::string& path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    return f ? (long long)f.tellg() : -1;
}

// How many padding bytes made it onto disk, i.e. how far past its own window
// some connection wrote. Zero is the only acceptable answer.
size_t PoisonBytes(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return 0;
    size_t n = 0;
    char buf[65536];
    while (f) {
        f.read(buf, sizeof(buf));
        const std::streamsize got = f.gcount();
        for (std::streamsize i = 0; i < got; ++i)
            if (buf[i] == kPoison) ++n;
    }
    return n;
}

void Cleanup(const std::string& path) {
    std::remove(path.c_str());
    std::remove((path + ".odmprog").c_str());
}

}  // namespace

int main() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    curl_global_init(CURL_GLOBAL_DEFAULT);

    constexpr size_t kBig   = 2 * 1024 * 1024;   // over the 1 MB split threshold
    constexpr size_t kSmall = 64 * 1024;         // under it

    // 1. The bug: a big file from a server that ignores Range.
    {
        std::printf("server ignores Range, file over the split threshold\n");
        Server srv(Manners::Ignore, kBig);
        if (!srv.Start()) { std::printf("  [FAIL] no socket\n"); return 1; }
        const std::string out = "rh_ignore.bin";
        Cleanup(out);

        odm::Downloader dl;
        dl.Start(srv.Url(), out, "t1");
        const odm::DownloadResult r = dl.WaitForCompletion();

        Check("download reports Completed",
              r.status == odm::DownloadStatus::Completed);
        Check("file is exactly the right size",
              FileSize(out) == (long long)kBig);
        Check("file is byte-for-byte correct", FileMatches(out, srv.Body()));
        // The probe is one request; the transfer must not fan out on top of it.
        Check("only one connection was used for the body",
              srv.Served() <= 3);
        std::printf("       size=%lld want=%zu  requests=%d\n",
                    FileSize(out), kBig, srv.Served());
        Cleanup(out);
        srv.Stop();
    }

    // 2. Must not over-correct: an honest server still gets many connections.
    {
        std::printf("server honors Range (multi-connection must still work)\n");
        Server srv(Manners::Honor, kBig);
        if (!srv.Start()) { std::printf("  [FAIL] no socket\n"); return 1; }
        const std::string out = "rh_honor.bin";
        Cleanup(out);

        odm::Downloader dl;
        std::atomic<int> max_seg_cells{0};
        dl.SetProgressCallback([&](const odm::ProgressInfo&) {
            const std::string js = dl.GetPartInfoJson("t2");
            const size_t pos = js.find("\"segments\":[");
            if (pos != std::string::npos) {
                const size_t start = pos + 12;
                const size_t end = js.find(']', start);
                if (end != std::string::npos && end > start) {
                    int cells = 1;
                    for (size_t i = start; i < end; ++i)
                        if (js[i] == ',') ++cells;
                    int prev = max_seg_cells.load();
                    while (cells > prev &&
                           !max_seg_cells.compare_exchange_weak(prev, cells)) {}
                }
            }
        });
        dl.Start(srv.Url(), out, "t2");
        const odm::DownloadResult r = dl.WaitForCompletion();

        Check("download reports Completed",
              r.status == odm::DownloadStatus::Completed);
        Check("file is byte-for-byte correct", FileMatches(out, srv.Body()));
        Check("the file really was split across connections",
              srv.Served() > 3);
        Check("GetPartInfoJson downsamples 192 chunks to at most 96 UI cells",
              max_seg_cells.load() > 0 && max_seg_cells.load() <= 96,
              std::to_string(max_seg_cells.load()) + " cells");
        std::printf("       requests=%d (ranged=%d)\n",
                    srv.Served(), srv.Ranged());
        Cleanup(out);
        srv.Stop();
    }

    // 3. A server that claims Range on the probe and then ignores it. We
    //    cannot get a correct file out of that, so the one thing that must
    //    never happen is calling it a success.
    {
        std::printf("server claims Range on the probe, then ignores it\n");
        Server srv(Manners::LieOnProbe, kBig);
        if (!srv.Start()) { std::printf("  [FAIL] no socket\n"); return 1; }
        const std::string out = "rh_liar.bin";
        Cleanup(out);

        odm::Downloader dl;
        dl.Start(srv.Url(), out, "t3");
        const odm::DownloadResult r = dl.WaitForCompletion();

        const bool completed = (r.status == odm::DownloadStatus::Completed);
        Check("a wrong file is never reported as Completed",
              !completed || FileMatches(out, srv.Body()));
        if (!completed)
            std::printf("       failed as expected: %s\n",
                        r.error_message.c_str());
        Cleanup(out);
        srv.Stop();
    }

    // 4. A server that answers 206 with a WIDER window than requested. The
    //    reply passes every check made after the transfer — it is a real 206
    //    with a matching Content-Range — so the only place the overflow can
    //    be stopped is as the bytes arrive. Left unchecked, each connection
    //    scribbles over the start of the next chunk and the result is still
    //    reported as finished.
    {
        std::printf("server honors Range but sends past the end of it\n");
        Server srv(Manners::Overrun, kBig);
        if (!srv.Start()) { std::printf("  [FAIL] no socket\n"); return 1; }
        const std::string out = "rh_overrun.bin";
        Cleanup(out);

        odm::Downloader dl;
        dl.Start(srv.Url(), out, "t5");
        const odm::DownloadResult r = dl.WaitForCompletion();

        const size_t poison = PoisonBytes(out);
        // The invariant, whatever the outcome: no connection wrote outside
        // the window it asked for.
        Check("no byte was written past the range it belonged to",
              poison == 0, std::to_string(poison) + " stray bytes");
        // And the usual rule: a wrong file is never called finished.
        const bool completed = (r.status == odm::DownloadStatus::Completed);
        Check("a wrong file is never reported as Completed",
              !completed || FileMatches(out, srv.Body()));
        if (!completed)
            std::printf("       refused as expected: %s\n",
                        r.error_message.c_str());
        Cleanup(out);
        srv.Stop();
    }

    // 5. Small files take the single-connection path either way.
    {
        std::printf("small file, server ignores Range\n");
        Server srv(Manners::Ignore, kSmall);
        if (!srv.Start()) { std::printf("  [FAIL] no socket\n"); return 1; }
        const std::string out = "rh_small.bin";
        Cleanup(out);

        odm::Downloader dl;
        dl.Start(srv.Url(), out, "t4");
        const odm::DownloadResult r = dl.WaitForCompletion();

        Check("download reports Completed",
              r.status == odm::DownloadStatus::Completed);
        Check("file is byte-for-byte correct", FileMatches(out, srv.Body()));
        Cleanup(out);
        srv.Stop();
    }

    // 6. Unknown-length stream (no Content-Length, Range ignored): must finish
    //    and report the actual bytes written as both total and downloaded.
    {
        std::printf("streamed response without Content-Length\n");
        Server srv(Manners::NoLength, kSmall);
        if (!srv.Start()) { std::printf("  [FAIL] no socket\n"); return 1; }
        const std::string out = "rh_nolength.bin";
        Cleanup(out);

        odm::Downloader dl;
        dl.Start(srv.Url(), out, "t6");
        const odm::DownloadResult r = dl.WaitForCompletion();

        Check("download reports Completed",
              r.status == odm::DownloadStatus::Completed);
        Check("file is byte-for-byte correct", FileMatches(out, srv.Body()));
        Check("final result reports actual byte count instead of 0",
              r.total_bytes == static_cast<double>(kSmall) &&
              r.downloaded_bytes == static_cast<double>(kSmall));
        Cleanup(out);
        srv.Stop();
    }

    // 7. TLS ClientHello on a policy-configured handle must include ALPN
    //    ("http/1.1") even when the host binary has no Windows 10 manifest.
    {
        std::printf("TLS ClientHello includes ALPN under ApplyTlsPolicy\n");
        SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        bind(ls, (sockaddr*)&a, sizeof(a));
        listen(ls, 1);
        int alen = sizeof(a);
        getsockname(ls, (sockaddr*)&a, &alen);
        const uint16_t port = ntohs(a.sin_port);

        std::string hello;
        std::thread acc([&] {
            SOCKET c = accept(ls, nullptr, nullptr);
            if (c != INVALID_SOCKET) {
                char buf[2048];
                int n = recv(c, buf, sizeof(buf), 0);
                if (n > 0) hello.assign(buf, (size_t)n);
                closesocket(c);
            }
            closesocket(ls);
        });

        CURL* c = curl_easy_init();
        odm::ApplyTlsPolicy(c);
        const std::string u = "https://127.0.0.1:" + std::to_string(port) + "/";
        curl_easy_setopt(c, CURLOPT_URL, u.c_str());
        curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, 2000L);
        curl_easy_perform(c);
        curl_easy_cleanup(c);
        acc.join();

        Check("ClientHello carries http/1.1 ALPN extension",
              hello.find("http/1.1") != std::string::npos);
    }

    // 8. Large (>5 MB) multi-segment download: exercises 4 MB aligned flushes,
    //    shared OS handle, and verifies the NTFS SPARSE attribute is cleared
    //    once all chunks are written.
    {
        std::printf("multi-MB aligned chunked download clears NTFS sparse attribute\n");
        constexpr size_t kLarge = 5 * 1024 * 1024 + 137;
        Server srv(Manners::Honor, kLarge);
        if (!srv.Start()) { std::printf("  [FAIL] no socket\n"); return 1; }
        const std::string out = "rh_large_sparse.bin";
        Cleanup(out);

        odm::Downloader dl;
        dl.SetPartCount(4);
        dl.Start(srv.Url(), out, "t8");
        const odm::DownloadResult r = dl.WaitForCompletion();

        const DWORD attrs = GetFileAttributesA(out.c_str());
        const bool not_sparse = (attrs != INVALID_FILE_ATTRIBUTES) &&
                                ((attrs & FILE_ATTRIBUTE_SPARSE_FILE) == 0);
        Check("download reports Completed",
              r.status == odm::DownloadStatus::Completed);
        Check("file is byte-for-byte correct across 4 MB flush boundaries",
              FileMatches(out, srv.Body()));
        Check("completed file no longer carries FILE_ATTRIBUTE_SPARSE_FILE",
              not_sparse);
        Cleanup(out);
        srv.Stop();
    }

    // 9. UTF-8 / non-ASCII (Turkish) filename round-trip.
    {
        std::printf("UTF-8 non-ASCII output filename\n");
        Server srv(Manners::Honor, kBig);
        if (!srv.Start()) { std::printf("  [FAIL] no socket\n"); return 1; }
        const std::string out = "rh_\xC5\x9F\xC4\x9F\xC3\xBC\xC3\xB6\xC3\xA7\xC4\xB1.bin";
        const std::filesystem::path u8p = std::filesystem::u8path(out);
        std::error_code ec;
        std::filesystem::remove(u8p, ec);
        std::filesystem::remove(std::filesystem::u8path(out + ".odmprog"), ec);

        odm::Downloader dl;
        dl.Start(srv.Url(), out, "t9");
        const odm::DownloadResult r = dl.WaitForCompletion();

        bool match = false;
        {
            std::ifstream f(u8p, std::ios::binary | std::ios::ate);
            if (f && (size_t)f.tellg() == srv.Body().size()) {
                f.seekg(0);
                std::vector<char> got(srv.Body().size());
                f.read(got.data(), (std::streamsize)got.size());
                match = std::equal(got.begin(), got.end(), srv.Body().begin());
            }
        }
        Check("UTF-8 download reports Completed",
              r.status == odm::DownloadStatus::Completed);
        Check("UTF-8 file exists at exact Unicode path and matches bytes", match);
        std::filesystem::remove(u8p, ec);
        std::filesystem::remove(std::filesystem::u8path(out + ".odmprog"), ec);
        srv.Stop();
    }

    // 10. HTTP 302 redirect carrying an HTML body must not corrupt byte 0.
    {
        std::printf("302 redirect with HTML body does not corrupt payload\n");
        Server srv(Manners::RedirectHtml, kBig);
        if (!srv.Start()) { std::printf("  [FAIL] no socket\n"); return 1; }
        const std::string out = "rh_redir_html.bin";
        Cleanup(out);

        odm::Downloader dl;
        dl.Start(srv.Url(), out, "t10");
        const odm::DownloadResult r = dl.WaitForCompletion();

        Check("redirected download reports Completed",
              r.status == odm::DownloadStatus::Completed);
        Check("file matches target bytes without HTML prefix",
              FileMatches(out, srv.Body()));
        Cleanup(out);
        srv.Stop();
    }

    curl_global_cleanup();
    WSACleanup();
    std::printf("\n%s (%d failing checks)\n",
                g_failures ? "FAILED" : "ALL CHECKS PASSED", g_failures);
    return g_failures ? 1 : 0;
}
