#pragma once

// Where the helper's TLS client (http_get.h) finds the certificates it trusts.
//
// Linked against the system's OpenSSL (the Arch package, a build by hand) it is OpenSSL's own default: the paths that OpenSSL was
// built with are the host's. The portable tarballs (bin/package-helper) link OpenSSL statically (FUGUE_HELPER_STATIC_OPENSSL), so
// that one binary starts on a host with OpenSSL 3, OpenSSL 4 or none; its compiled-in paths are then the build distribution's
// (Ubuntu's /usr/lib/ssl), which a Fedora or openSUSE host does not have. That build:
// - reads no OpenSSL configuration file (OPENSSL_INIT_NO_LOAD_CONFIG): the host's openssl.cnf is written for the host's OpenSSL,
//   possibly another major version, and TLS 1.2 and 1.3 need nothing from it (the default provider is built into libcrypto; no
//   engine or provider module is loaded from a folder);
// - trusts SSL_CERT_FILE and SSL_CERT_DIR when set, else the first CA bundle found among the distributions' well-known places,
//   else the hashed folder /etc/ssl/certs, and fails with a message naming them when there is none.

#include <cstdlib>
#include <string>
#include <vector>

#include <sys/stat.h>

#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
#include <openssl/err.h>
#include <openssl/ssl.h>
#endif

namespace fugue_helper {

struct TrustStore {
    std::string file; // a PEM bundle, or empty
    std::string dir;  // a folder of hashed certificates (c_rehash), or empty
    bool found() const { return !file.empty() || !dir.empty(); }
};

// The CA bundles of the distributions, the most common first.
inline const std::vector<std::string> &caBundleCandidates() {
    static const std::vector<std::string> files = {
        "/etc/ssl/certs/ca-certificates.crt",                // Debian, Ubuntu, Arch, Gentoo, Alpine
        "/etc/pki/tls/certs/ca-bundle.crt",                  // Fedora, RHEL, CentOS
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", // Fedora, RHEL (what the line above links to)
        "/etc/ssl/ca-bundle.pem",                            // openSUSE
        "/var/lib/ca-certificates/ca-bundle.pem",            // openSUSE (what the line above links to)
        "/etc/ssl/cert.pem",                                 // Alpine, Void, the BSDs
    };
    return files;
}

inline const std::vector<std::string> &caDirCandidates() {
    static const std::vector<std::string> dirs = {"/etc/ssl/certs"};
    return dirs;
}

// The store to use: SSL_CERT_FILE and SSL_CERT_DIR when either is set (only those), else the first bundle that is a non-empty file, else
// the first folder. `getEnv` and the tests' `isFile` and `isDir` stand in for the real ones.
template <typename GetEnv, typename IsFile, typename IsDir>
TrustStore pickTrustStore(GetEnv getEnv, IsFile isFile, IsDir isDir) {
    TrustStore store;
    const char *file = getEnv("SSL_CERT_FILE");
    const char *dir = getEnv("SSL_CERT_DIR");
    if ((file && *file) || (dir && *dir)) {
        store.file = file ? file : "";
        store.dir = dir ? dir : ""; // a list with ':' is fine: OpenSSL's hashed-folder lookup splits it
        return store;
    }
    for (const std::string &candidate : caBundleCandidates())
        if (isFile(candidate)) {
            store.file = candidate;
            return store;
        }
    for (const std::string &candidate : caDirCandidates())
        if (isDir(candidate)) {
            store.dir = candidate;
            return store;
        }
    return store;
}

inline TrustStore findTrustStore() {
    return pickTrustStore([](const char *name) { return std::getenv(name); },
                          [](const std::string &path) {
                              struct stat info {};
                              return ::stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0;
                          },
                          [](const std::string &path) {
                              struct stat info {};
                              return ::stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
                          });
}

inline std::string noTrustStoreMessage() {
    std::string where;
    for (const std::string &candidate : caBundleCandidates())
        where += (where.empty() ? "" : ", ") + candidate;
    for (const std::string &candidate : caDirCandidates())
        where += ", " + candidate + "/";
    return "no trusted certificates: none of " + where + " exists (install the ca-certificates package, or set SSL_CERT_FILE)";
}

#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
// Called before anything else uses OpenSSL (main(), and before each TLS context): with the static build, no configuration file is read.
inline void initTls() {
#ifdef FUGUE_HELPER_STATIC_OPENSSL
    OPENSSL_init_ssl(OPENSSL_INIT_NO_LOAD_CONFIG, nullptr);
#endif
}

// Makes `ctx` trust the system's certificate authorities; false with `why` when there is nothing to trust.
inline bool loadTrustStore(SSL_CTX *ctx, std::string &why) {
#ifdef FUGUE_HELPER_STATIC_OPENSSL
    const TrustStore store = findTrustStore();
    if (!store.found()) {
        why = noTrustStoreMessage();
        return false;
    }
    if (SSL_CTX_load_verify_locations(ctx, store.file.empty() ? nullptr : store.file.c_str(), store.dir.empty() ? nullptr : store.dir.c_str()) != 1) {
        ERR_clear_error();
        why = "cannot read the trusted certificates in " + (store.file.empty() ? store.dir : store.file);
        return false;
    }
    return true;
#else
    (void)why;
    SSL_CTX_set_default_verify_paths(ctx); // the system OpenSSL's own paths, and SSL_CERT_FILE and SSL_CERT_DIR
    return true;
#endif
}
#endif

} // namespace fugue_helper
