#pragma once
/* Steam login for the desktop client: the page asks for it (qrazyDesktop.openSteam), the real browser opens the sign-in URL, and this polls
   /auth/steam/claim?c=<code>. The server answers 302 once the browser finished (setting the session cookie in this client's cookie jar), and the
   game page then loads the returned location. Only one claim runs at a time; a new code or a cancel stops the old one. UI thread only. */
#include <chrono>
#include <functional>
#include <string>
#include "include/cef_request_context.h"
#include "include/cef_task.h"
#include "include/cef_urlrequest.h"
class SteamClaim final : public CefURLRequestClient {
 public:
  using Done = std::function<void(const std::string&)>;
  using Fail = std::function<void(const char*)>;
  using Trust = bool (*)(const CefString&);
  static void Cancel() { current_.clear(); }
  // origin: the site the page came from (scheme://host[:port]). trusted: whether the returned location may be loaded.
  static void Start(const std::string& origin, const std::string& code, Trust trusted, Done done, Fail fail) {
    current_ = code;
    Poll({origin, code, trusted, std::move(done), std::move(fail), std::chrono::steady_clock::now() + std::chrono::minutes(10)});
  }
 private:
  struct Claim { std::string origin, code; Trust trusted; Done done; Fail fail; std::chrono::steady_clock::time_point deadline; };
  class PollTask final : public CefTask {
   public:
    explicit PollTask(Claim claim) : claim_(std::move(claim)) {}
    void Execute() override { Poll(claim_); }
   private:
    Claim claim_;
    IMPLEMENT_REFCOUNTING(PollTask);
  };
  explicit SteamClaim(Claim claim) : claim_(std::move(claim)) {}
  static void Poll(const Claim& claim) {
    if (claim.code != current_) return;
    auto request = CefRequest::Create(); request->SetURL(claim.origin + "/auth/steam/claim?c=" + claim.code); request->SetMethod("GET");
    request->SetFlags(UR_FLAG_STOP_ON_REDIRECT | UR_FLAG_SKIP_CACHE | UR_FLAG_ALLOW_STORED_CREDENTIALS); /* without the last flag the session cookie of the 302 is not saved */
    request->SetFirstPartyForCookies(claim.origin + "/"); /* the cookie is SameSite=Strict */
    CefURLRequest::Create(request, new SteamClaim(claim), CefRequestContext::GetGlobalContext());
  }
  void Stop(const char* reason) { current_.clear(); if (claim_.fail) claim_.fail(reason); }
  void Again(int delay_ms) {
    if (claim_.code != current_) return;
    if (std::chrono::steady_clock::now() >= claim_.deadline) { Stop("timeout"); return; }
    CefPostDelayedTask(TID_UI, new PollTask(claim_), delay_ms);
  }
  void OnRequestComplete(CefRefPtr<CefURLRequest> request) override {
    if (claim_.code != current_) return;
    auto response = request->GetResponse(); const int status = response ? response->GetStatus() : 0;
    if (status == 301 || status == 302 || status == 303) {
      std::string location = response->GetHeaderByName("Location").ToString();
      if (!location.empty() && location[0] == '/') location = claim_.origin + location;
      if (!claim_.trusted(location)) { Stop("failed"); return; }
      current_.clear(); if (claim_.done) claim_.done(location);
      return;
    }
    /* The server only knows the code once the browser has opened the sign-in URL, so an early 404 just means "not yet". */
    if (status == 404 && std::chrono::steady_clock::now() >= claim_.deadline - std::chrono::minutes(10) + std::chrono::seconds(45)) { Stop("expired"); return; }
    Again(status == 429 ? 10000 : 2000); /* 204 pending; 429 backs off; network errors and 5xx keep trying until the deadline */
  }
  void OnUploadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
  void OnDownloadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
  void OnDownloadData(CefRefPtr<CefURLRequest>, const void*, size_t) override {}
  bool GetAuthCredentials(bool, const CefString&, int, const CefString&, const CefString&, CefRefPtr<CefAuthCallback>) override { return false; }
  Claim claim_;
  static inline std::string current_;
  IMPLEMENT_REFCOUNTING(SteamClaim);
};
