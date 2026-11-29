#pragma once

// One HTTP/1.1 GET (or a small POST), streamed, for `fetch` (fetch.h): a small client of our own over a socket and, for https, OpenSSL.
//
// Why not cpp-httplib's client: it parses a request's query and writes it again sorted and re-encoded, and a signed CDN link (Hugging Face
// redirects a file to one) is not the same link after that: the download is answered 403. Here the request target goes out byte for byte.
// It also lets the helper connect to the address it has just checked (not private, loopback or link-local) while the TLS name and the Host
// header stay the host's, with the certificate verified against that name (SSL_set1_host) and TLS 1.2 or later, trusting the system's
// certificate authorities (tls_trust.h).
//
// It follows no redirect, reads no cookie, sends `Connection: close` and `Accept-Encoding: identity`, and hands the status and headers to
// the caller before the body, which comes in pieces (a chunked body is decoded). Without OpenSSL (CPPHTTPLIB_OPENSSL_SUPPORT not defined)
// only plain http (the tests' loopback server) is spoken.

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif

#include "tls_trust.h"

namespace fugue_helper {

struct HttpGetOptions {
    std::string scheme;       // "http" or "https"
    std::string host;         // the name: the Host header, the TLS name
    int port = 0;             // 0: the scheme's
    std::string target;       // path and query, as sent
    std::string method = "GET"; // GET, or POST with `body` (the pod's idle stop, runpod_idle.h)
    std::string body;         // sent with Content-Length; only for POST
    std::vector<std::string> addresses; // the numeric addresses to try, in order (empty: the name is resolved here)
    std::chrono::steady_clock::time_point deadline{}; // when the whole reply must have been read (zero: none): headers and chunk lines count
    std::map<std::string, std::string> headers;
    int connectSeconds = 15;
    int readSeconds = 60;
};

// The headers of a reply, names in lower case.
using HttpHeaders = std::map<std::string, std::string>;

class HttpGet {
public:
    // Returns true when the reply was read to its end (or the caller stopped it: `stopped` is then true); false with `why` for a failure of the
    // connection. `onHeaders(status, headers)` returns false to stop before the body; `onBody(data, size)` returns false to stop.
    // Every wait is cut at the deadline; a reply that is not read in time fails with a `why` that starts with "timeout: ".
    static bool run(const HttpGetOptions &options, const std::function<bool(int, const HttpHeaders &)> &onHeaders,
                    const std::function<bool(const char *, size_t)> &onBody, std::string &why, bool &stopped) {
        stopped = false;
        for (const std::string *part : {&options.method, &options.target, &options.host})
            if (part->find_first_of("\r\n ") != std::string::npos) {
                why = "the request line has a control character";
                return false;
            }
        for (const auto &[name, value] : options.headers)
            if (name.find_first_of("\r\n") != std::string::npos || value.find_first_of("\r\n") != std::string::npos) {
                why = "a request header has a line break";
                return false;
            }
        if (options.method != "GET" && options.method != "POST") {
            why = "the method is GET or POST";
            return false;
        }
        Connection conn(options.deadline, options.readSeconds);
        if (!conn.open(options, why))
            return false;
        std::string request = options.method + " " + options.target + " HTTP/1.1\r\nHost: " + options.host +
                              (options.port && options.port != (options.scheme == "https" ? 443 : 80) ? ":" + std::to_string(options.port) : std::string()) + "\r\nConnection: close\r\n";
        for (const auto &[name, value] : options.headers)
            request += name + ": " + value + "\r\n";
        if (options.method == "POST")
            request += "Content-Length: " + std::to_string(options.body.size()) + "\r\n";
        request += "\r\n";
        if (options.method == "POST")
            request += options.body;
        if (!conn.writeAll(request, why))
            return false;

        std::string buffer;
        size_t headerEnd = std::string::npos;
        char chunk[16384];
        while (headerEnd == std::string::npos) {
            const long got = conn.read(chunk, sizeof chunk, why);
            if (got < 0)
                return false;
            if (got == 0) {
                why = "the connection closed before the reply's headers";
                return false;
            }
            buffer.append(chunk, static_cast<size_t>(got));
            headerEnd = buffer.find("\r\n\r\n");
            if (headerEnd == std::string::npos && buffer.size() > 65536) {
                why = "the reply's headers are too long";
                return false;
            }
        }
        int status = 0;
        HttpHeaders headers;
        if (!parseHead(buffer.substr(0, headerEnd), status, headers)) {
            why = "the reply is not HTTP";
            return false;
        }
        // Interim replies (100 Continue, 102, 103 Early Hints) come before the real one and are skipped; 101 is not something we asked for.
        while (status >= 100 && status < 200) {
            if (status == 101) {
                why = "the server tried to switch protocols";
                return false;
            }
            buffer.erase(0, headerEnd + 4);
            headerEnd = buffer.find("\r\n\r\n");
            while (headerEnd == std::string::npos) {
                const long got = conn.read(chunk, sizeof chunk, why);
                if (got <= 0) {
                    if (got == 0)
                        why = "the connection closed before the reply's headers";
                    return false;
                }
                buffer.append(chunk, static_cast<size_t>(got));
                headerEnd = buffer.find("\r\n\r\n");
                if (headerEnd == std::string::npos && buffer.size() > 65536) {
                    why = "the reply's headers are too long";
                    return false;
                }
            }
            headers.clear();
            if (!parseHead(buffer.substr(0, headerEnd), status, headers)) {
                why = "the reply is not HTTP";
                return false;
            }
        }
        std::string body = buffer.substr(headerEnd + 4);
        if (!onHeaders(status, headers)) {
            stopped = true;
            return true;
        }
        const bool chunked = lower(headers["transfer-encoding"]).find("chunked") != std::string::npos;
        const bool hasLength = headers.count("content-length") > 0;
        uint64_t left = hasLength ? std::strtoull(headers["content-length"].c_str(), nullptr, 10) : 0;
        if (chunked)
            return readChunked(conn, body, onBody, why, stopped);
        for (;;) {
            if (!body.empty()) {
                if (hasLength && body.size() > left)
                    body.resize(left);
                if (!body.empty() && !onBody(body.data(), body.size())) {
                    stopped = true;
                    return true;
                }
                if (hasLength)
                    left -= body.size();
                body.clear();
            }
            if (hasLength && left == 0)
                return true;
            const long got = conn.read(chunk, sizeof chunk, why);
            if (got < 0)
                return false;
            if (got == 0) {
                if (hasLength) {
                    why = "the connection ended " + std::to_string(left) + " bytes short";
                    return false;
                }
                return true; // a body that ends with the connection
            }
            body.assign(chunk, static_cast<size_t>(got));
        }
    }

private:
    static std::string lower(std::string text) {
        for (char &c : text)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return text;
    }

    static bool parseHead(const std::string &head, int &status, HttpHeaders &headers) {
        const size_t lineEnd = head.find("\r\n");
        const std::string first = head.substr(0, lineEnd);
        if (first.compare(0, 5, "HTTP/") != 0 || first.size() < 12)
            return false;
        status = std::atoi(first.substr(first.find(' ') + 1, 3).c_str());
        size_t pos = lineEnd == std::string::npos ? head.size() : lineEnd + 2;
        while (pos < head.size()) {
            size_t end = head.find("\r\n", pos);
            if (end == std::string::npos)
                end = head.size();
            const std::string line = head.substr(pos, end - pos);
            if (const size_t colon = line.find(':'); colon != std::string::npos) {
                size_t from = colon + 1;
                while (from < line.size() && (line[from] == ' ' || line[from] == '\t'))
                    ++from;
                headers[lower(line.substr(0, colon))] = line.substr(from);
            }
            pos = end + 2;
        }
        return status >= 100 && status < 600;
    }

    class Connection;

    static bool readChunked(Connection &conn, std::string &pending, const std::function<bool(const char *, size_t)> &onBody, std::string &why, bool &stopped) {
        char chunk[16384];
        const auto fill = [&]() {
            const long got = conn.read(chunk, sizeof chunk, why);
            if (got <= 0) {
                if (got == 0)
                    why = "the connection closed inside a chunked body";
                return false;
            }
            pending.append(chunk, static_cast<size_t>(got));
            return true;
        };
        for (;;) {
            size_t eol;
            while ((eol = pending.find("\r\n")) == std::string::npos) {
                if (pending.size() > 1024) { // a chunk-size line is a few digits
                    why = "a chunk-size line is too long";
                    return false;
                }
                if (!fill())
                    return false;
            }
            if (eol > 1024) {
                why = "a chunk-size line is too long";
                return false;
            }
            const uint64_t size = std::strtoull(pending.substr(0, eol).c_str(), nullptr, 16);
            pending.erase(0, eol + 2);
            if (size == 0)
                return true; // the trailer is not read
            uint64_t left = size;
            while (left > 0) {
                if (pending.empty() && !fill())
                    return false;
                const size_t take = static_cast<size_t>(std::min<uint64_t>(left, pending.size()));
                if (!onBody(pending.data(), take)) {
                    stopped = true;
                    return true;
                }
                pending.erase(0, take);
                left -= take;
            }
            while (pending.size() < 2)
                if (!fill())
                    return false;
            pending.erase(0, 2); // the CRLF after the chunk
        }
    }

    class Connection {
    public:
        Connection(std::chrono::steady_clock::time_point deadline, int readSeconds) : m_deadline(deadline), m_readSeconds(readSeconds) {}
        ~Connection() {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
            if (m_ssl) {
                SSL_shutdown(m_ssl);
                SSL_free(m_ssl);
            }
            if (m_ctx)
                SSL_CTX_free(m_ctx);
#endif
            if (m_fd >= 0)
                ::close(m_fd);
        }

        bool open(const HttpGetOptions &o, std::string &why) {
            const int port = o.port ? o.port : (o.scheme == "https" ? 443 : 80);
            // The checked addresses in turn (a host with several, one of them down); else whatever the name resolves to.
            std::vector<std::string> targets = o.addresses;
            if (targets.empty())
                targets.push_back(o.host);
            for (const std::string &target : targets) {
                if (m_fd >= 0)
                    break;
                addrinfo hints {};
                hints.ai_socktype = SOCK_STREAM;
                hints.ai_flags = o.addresses.empty() ? 0 : AI_NUMERICHOST;
                addrinfo *found = nullptr;
                if (::getaddrinfo(target.c_str(), std::to_string(port).c_str(), &hints, &found) != 0 || !found)
                    continue;
                for (const addrinfo *each = found; each && m_fd < 0; each = each->ai_next) {
                    const int fd = ::socket(each->ai_family, each->ai_socktype | SOCK_CLOEXEC, each->ai_protocol);
                    if (fd < 0)
                        continue;
                    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
                    int rc = ::connect(fd, each->ai_addr, each->ai_addrlen);
                    if (rc < 0 && errno == EINPROGRESS) {
                        pollfd waiting {fd, POLLOUT, 0};
                        int error = 0;
                        socklen_t length = sizeof error;
                        rc = ::poll(&waiting, 1, o.connectSeconds * 1000) == 1 && ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0 && error == 0 ? 0 : -1;
                    }
                    if (rc != 0) {
                        ::close(fd);
                        continue;
                    }
                    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) & ~O_NONBLOCK);
                    timeval timeout {o.readSeconds, 0};
                    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
                    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout); // a record that stops half way
                    m_fd = fd;
                }
                ::freeaddrinfo(found);
            }
            if (m_fd < 0) {
                why = "cannot connect to " + o.host;
                return false;
            }
            if (o.scheme == "http")
                return true;
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
            initTls();
            m_ctx = SSL_CTX_new(TLS_client_method());
            if (!m_ctx) {
                why = "TLS is not available";
                return false;
            }
            SSL_CTX_set_min_proto_version(m_ctx, TLS1_2_VERSION);
            if (!loadTrustStore(m_ctx, why)) // the system's certificate authorities (tls_trust.h)
                return false;
            SSL_CTX_set_verify(m_ctx, SSL_VERIFY_PEER, nullptr); // certificates are always verified
            m_ssl = SSL_new(m_ctx);
            SSL_set_fd(m_ssl, m_fd);
            SSL_set_tlsext_host_name(m_ssl, o.host.c_str());
            X509_VERIFY_PARAM *param = SSL_get0_param(m_ssl);
            X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
            if (!X509_VERIFY_PARAM_set1_host(param, o.host.c_str(), 0)) { // the certificate must be for this name
                why = "cannot set the name to verify";
                return false;
            }
            if (SSL_connect(m_ssl) != 1) {
                const long verify = SSL_get_verify_result(m_ssl);
                why = verify != X509_V_OK ? std::string("the certificate of ") + o.host + " is not accepted: " + X509_verify_cert_error_string(verify)
                                          : "the TLS handshake with " + o.host + " failed";
                return false;
            }
            return true;
#else
            why = "this build has no TLS";
            return false;
#endif
        }

        bool writeAll(const std::string &data, std::string &why) {
            size_t sent = 0;
            while (sent < data.size()) {
                const long n = rawWrite(data.data() + sent, data.size() - sent);
                if (n <= 0) {
                    why = "cannot send the request";
                    return false;
                }
                sent += static_cast<size_t>(n);
            }
            return true;
        }

        // Bytes read; 0 at the end of the connection; -1 with `why` on an error, a silence of the read timeout, or the deadline.
        long read(char *out, size_t size, std::string &why) {
            long waitMs = static_cast<long>(m_readSeconds) * 1000;
            bool deadlineHit = false;
            if (m_deadline != std::chrono::steady_clock::time_point{}) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(m_deadline - std::chrono::steady_clock::now()).count();
                if (left <= 0) {
                    why = "timeout: the reply was not read in time";
                    return -1;
                }
                if (left < waitMs) {
                    waitMs = left;
                    deadlineHit = true;
                }
            }
            bool buffered = false;
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
            buffered = m_ssl && SSL_pending(m_ssl) > 0;
#endif
            if (!buffered) {
                pollfd waiting {m_fd, POLLIN, 0};
                const int ready = ::poll(&waiting, 1, static_cast<int>(waitMs));
                if (ready == 0) {
                    why = deadlineHit ? "timeout: the reply was not read in time" : "the server sent nothing for too long";
                    return -1;
                }
                if (ready < 0 && errno != EINTR) {
                    why = "the connection broke";
                    return -1;
                }
            }
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
            if (m_ssl) {
                errno = 0;
                const int n = SSL_read(m_ssl, out, static_cast<int>(size));
                if (n > 0)
                    return n;
                const int error = SSL_get_error(m_ssl, n);
                if (error == SSL_ERROR_ZERO_RETURN || (error == SSL_ERROR_SYSCALL && n == 0 && errno == 0))
                    return 0;
                why = error == SSL_ERROR_WANT_READ ? "the server sent nothing for too long" : "the TLS connection broke";
                return -1;
            }
#endif
            const long n = ::recv(m_fd, out, size, 0);
            if (n >= 0)
                return n;
            why = errno == EAGAIN || errno == EWOULDBLOCK ? "the server sent nothing for too long" : "the connection broke";
            return -1;
        }

    private:
        long rawWrite(const char *data, size_t size) {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
            if (m_ssl)
                return SSL_write(m_ssl, data, static_cast<int>(size));
#endif
            return ::send(m_fd, data, size, MSG_NOSIGNAL);
        }

        std::chrono::steady_clock::time_point m_deadline;
        int m_readSeconds = 60;
        int m_fd = -1;
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
        SSL_CTX *m_ctx = nullptr;
        SSL *m_ssl = nullptr;
#endif
    };
};

} // namespace fugue_helper
