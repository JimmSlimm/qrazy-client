#pragma once
// The private dev server for the Windows client (local tests under Wine). QRAZY_PRIVATE_PROFILE names the profile folder; it only counts with --localhost.
// Without it --localhost is plain http://localhost:5173. With it nothing falls back: an unreadable profile or another certificate is refused.
// No trust store is changed. Only the exact server certificate is accepted, and the owner key never leaves this process:
// the page's session cookie is derived from it here, as private-server.js ownerSession does.
#include "nc_loopback_routes.h"
#include <windows.h>
#include <winhttp.h>
#include <wincrypt.h>
#include <bcrypt.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "bcrypt.lib")

namespace nc::privateServer {
inline constexpr char ownerCookie[] = "__Host-qrazy_owner_v1";

inline std::wstring folder() {
  wchar_t text[1024];
  const DWORD n = GetEnvironmentVariableW(L"QRAZY_PRIVATE_PROFILE", text, 1024);
  return n && n < 1024 ? std::wstring(text, n) : std::wstring();
}
// Chosen once per process; the environment reaches the browser's child processes too.
inline bool selected() { static const bool value = GetEnvironmentVariableW(L"QRAZY_PRIVATE_PROFILE", nullptr, 0) != 0; return value; }

inline std::vector<uint8_t> sha256(const std::vector<uint8_t>& key, const void* data, size_t size) {   // an empty key: the plain digest, else HMAC
  BCRYPT_ALG_HANDLE alg = nullptr; std::vector<uint8_t> out(32);
  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, key.empty() ? 0 : BCRYPT_ALG_HANDLE_HMAC_FLAG) < 0) return {};
  BCRYPT_HASH_HANDLE hash = nullptr;
  const bool ok = BCryptCreateHash(alg, &hash, nullptr, 0, key.empty() ? nullptr : (PUCHAR)key.data(), (ULONG)key.size(), 0) >= 0 &&
    BCryptHashData(hash, (PUCHAR)data, (ULONG)size, 0) >= 0 && BCryptFinishHash(hash, out.data(), 32, 0) >= 0;
  if (hash) BCryptDestroyHash(hash);
  BCryptCloseAlgorithmProvider(alg, 0);
  if (!ok) out.clear();
  return out;
}

struct Identity {
  std::vector<uint8_t> leaf;   // the server certificate, DER
  std::string keyPin;          // base64 SHA-256 of its public key (Chromium's form)
  std::string session;         // the value of ownerCookie
  Identity() {
    const std::filesystem::path dir = folder();
    if (dir.empty() || !dir.is_absolute()) return;
    const std::string pem = read(dir / L"server.pem");
    std::string owner = read(dir / L"owner.hex");
    if (!owner.empty() && owner.back() == '\n') owner.pop_back();
    if (owner.size() != 64 || owner.find_first_not_of("0123456789abcdef") != owner.npos) return;
    DWORD size = 0;
    if (pem.empty() || !CryptStringToBinaryA(pem.data(), (DWORD)pem.size(), CRYPT_STRING_BASE64HEADER, nullptr, &size, nullptr, nullptr)) return;
    std::vector<uint8_t> der(size);
    if (!CryptStringToBinaryA(pem.data(), (DWORD)pem.size(), CRYPT_STRING_BASE64HEADER, der.data(), &size, nullptr, nullptr)) return;
    der.resize(size);
    PCCERT_CONTEXT cert = CertCreateCertificateContext(X509_ASN_ENCODING, der.data(), (DWORD)der.size());
    if (!cert) return;
    std::vector<uint8_t> spki; DWORD length = 0;
    const bool current = CertVerifyTimeValidity(nullptr, cert->pCertInfo) == 0;
    if (current && CryptEncodeObject(X509_ASN_ENCODING, X509_PUBLIC_KEY_INFO, &cert->pCertInfo->SubjectPublicKeyInfo, nullptr, &length)) {
      spki.resize(length);
      if (!CryptEncodeObject(X509_ASN_ENCODING, X509_PUBLIC_KEY_INFO, &cert->pCertInfo->SubjectPublicKeyInfo, spki.data(), &length)) length = 0;
      spki.resize(length);
    }
    CertFreeCertificateContext(cert);
    if (spki.empty()) return;
    const auto pin = sha256({}, spki.data(), spki.size());
    char text[64]; DWORD chars = sizeof text;
    if (pin.empty() || !CryptBinaryToStringA(pin.data(), 32, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, text, &chars)) return;
    std::vector<uint8_t> key;
    for (size_t i = 0; i < 64; i += 2) key.push_back((uint8_t)std::stoi(owner.substr(i, 2), nullptr, 16));
    static constexpr char purpose[] = "owner-session-v1";
    const auto mac = sha256(key, purpose, sizeof purpose - 1);
    if (mac.empty()) return;
    for (uint8_t b : mac) { static constexpr char hex[] = "0123456789abcdef"; session += hex[b >> 4]; session += hex[b & 15]; }
    keyPin.assign(text, chars);
    leaf = std::move(der);
  }
  bool ready() const { return !leaf.empty(); }
 private:
  static std::string read(const std::filesystem::path& file) {
    std::error_code error;
    const auto size = std::filesystem::file_size(file, error);
    if (error || !size || size > 16384) return {};
    std::ifstream in(file, std::ios::binary); std::string text((size_t)size, '\0');
    return in.read(text.data(), (std::streamsize)size) ? text : std::string();
  }
};
inline const Identity& identity() { static const Identity value; return value; }

// Before sending: the server's own issuer is unknown to Windows. Its name and dates are still checked, and pinned() decides.
inline bool allowIssuer(HINTERNET request) {
  DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA;
  return identity().ready() && WinHttpSetOption(request, WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof flags);
}
// After the response headers, before anything of the response is used: exactly the certificate of the profile.
inline bool pinned(HINTERNET request) {
  PCCERT_CONTEXT cert = nullptr; DWORD size = sizeof cert;
  if (!WinHttpQueryOption(request, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &cert, &size) || !cert) { SetLastError(ERROR_WINHTTP_SECURE_FAILURE); return false; }
  const auto& leaf = identity().leaf;
  const bool same = !leaf.empty() && cert->cbCertEncoded == leaf.size() && !memcmp(cert->pbCertEncoded, leaf.data(), leaf.size());
  CertFreeCertificateContext(cert);
  if (!same) SetLastError(ERROR_WINHTTP_SECURE_FAILURE);   // the callers log this code
  return same;
}
}  // namespace nc::privateServer
