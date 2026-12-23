#pragma once
#include <string>

// The plugin's only HTTPS client (WinHTTP). Used by Backend on its background thread;
// never call it from the game thread. Every request has timeouts, so it always returns.

struct HttpResult {
    int status = 0;     // HTTP status, or 0 if no response came back (offline, timeout, DNS)
    std::string body;
};

struct HttpTimeouts {
    int resolveMs, connectMs, sendMs, receiveMs;
};

// method / path are e.g. L"POST", L"/api/sessions". The host is SERVER_HOST (Config.h).
// An empty token sends no Authorization header. pluginVersion goes in X-MechTrak-Plugin.
HttpResult HttpRequest(const std::wstring& method, const std::wstring& path, const std::string& body,
    const std::string& bearerToken, const std::string& pluginVersion, const HttpTimeouts& timeouts);
