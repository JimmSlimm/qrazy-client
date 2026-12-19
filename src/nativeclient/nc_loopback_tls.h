#pragma once
// Linux private mode only. No changes to the system or browser trust stores.
#include <curl/curl.h>
#include <openssl/ssl.h>
#include <openssl/pem.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>

namespace nc::privateServer {
inline constexpr char origin[] = "https://qrazy.localhost:5173";
inline constexpr char home[] = "https://qrazy.localhost:5173/";
inline constexpr char hub[] = "wss://qrazy.localhost:5173/mp";
inline constexpr char test[] = "wss://qrazy.localhost:5173/mp/rooms/test";

inline std::string readFile(int dir, const char* name, bool secret = false) {
  int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) return {};
  struct stat st{};
  std::string data;
  if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
      !(st.st_mode & 0022) && (!secret || (st.st_mode & 07777) == 0600) &&
      st.st_size > 0 && st.st_size <= 16384) {
    data.resize(st.st_size);
    if (read(fd, data.data(), data.size()) != st.st_size) data.clear();
  }
  close(fd);
  return data;
}

struct Identity {
  std::string issuer, owner;
  std::unique_ptr<X509, decltype(&X509_free)> leaf{nullptr, X509_free};
  Identity() {
    const char* root = getenv("HOME");
    if (!root || root[0] != '/') return;
    int dir = open((std::string(root) + "/.config/qrazy/private-v1").c_str(),
                   O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0) return;
    struct stat st{};
    if (!fstat(dir, &st) && st.st_uid == geteuid() && !(st.st_mode & 0022)) {
      issuer = readFile(dir, "issuer.pem");
      owner = readFile(dir, "owner.hex", true);
      auto pem = readFile(dir, "server.pem");
      if (auto* bio = BIO_new_mem_buf(pem.data(), int(pem.size()))) {
        leaf.reset(PEM_read_bio_X509(bio, nullptr, nullptr, nullptr));
        BIO_free(bio);
      }
    }
    close(dir);
  }
  bool ready() const {
    return leaf && !issuer.empty() && owner.size() == 65 && owner.back() == '\n' &&
           owner.find_first_not_of("0123456789abcdef") == 64;
  }
};

// Snapshot once in the browser process before starting any private workers.
inline const Identity& identity() { static const Identity value; return value; }

inline int verify(X509_STORE_CTX* ctx, void*) {
  return X509_verify_cert(ctx) == 1 &&
         X509_cmp(X509_STORE_CTX_get0_cert(ctx), identity().leaf.get()) == 0;
}
inline CURLcode configureTls(CURL*, void* context, void*) {
  SSL_CTX_set_cert_verify_callback(static_cast<SSL_CTX*>(context), verify, nullptr);
  return CURLE_OK;
}

struct Request {
  curl_slist* headers = nullptr;
  curl_slist* resolve = nullptr;
  Request() = default;
  Request(const Request&) = delete;
  ~Request() { curl_slist_free_all(headers); curl_slist_free_all(resolve); }
  bool add(const std::string& header) {
    auto* list = curl_slist_append(headers, header.c_str());
    if (!list) return false;
    headers = list;
    return true;
  }
  bool apply(CURL* c, const std::string& url, bool mainGet = false) {
    const auto path = std::string_view(url).substr(0, url.find('?'));
    if (url.rfind(home, 0) != 0 && path != hub && path != test) return false;
    const auto& id = identity();
    auto* version = curl_version_info(CURLVERSION_NOW);
    if (!id.ready() || !version || !version->ssl_version ||
        std::string_view(version->ssl_version).rfind("OpenSSL/", 0) != 0) return false;
    if (((mainGet && url == home) || path == test) &&
        !add("X-Qrazy-Owner: " + id.owner.substr(0,64))) return false;
    curl_blob ca{const_cast<char*>(id.issuer.data()), id.issuer.size(), CURL_BLOB_COPY};
    resolve = curl_slist_append(nullptr, "qrazy.localhost:5173:127.0.0.1");
    return resolve && !curl_easy_setopt(c, CURLOPT_URL, url.c_str()) &&
      !curl_easy_setopt(c, CURLOPT_RESOLVE, resolve) &&
      !curl_easy_setopt(c, CURLOPT_IPRESOLVE, long(CURL_IPRESOLVE_V4)) &&
      !curl_easy_setopt(c, CURLOPT_PROXY, "") &&
      !curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L) &&
      !curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L) &&
      !curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L) &&
      !curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &ca) &&
      !curl_easy_setopt(c, CURLOPT_SSL_CTX_FUNCTION, configureTls) &&
      !curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
  }
};
}  // namespace nc::privateServer
