#include "pch.h"
#include "Http.h"
#include "Config.h"
#include <winhttp.h>

namespace {
    std::wstring Widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }

    // Closes the WinHTTP handles however the request ends
    struct Handle {
        HINTERNET h = nullptr;
        ~Handle() { if (h) WinHttpCloseHandle(h); }
    };
}

HttpResult HttpRequest(const std::wstring& method, const std::wstring& path, const std::string& body,
    const std::string& bearerToken, const std::string& pluginVersion, const HttpTimeouts& t)
{
    HttpResult result;
    Handle session{ WinHttpOpen(L"MechTrakPlugin/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0) };
    if (!session.h) return result;
    WinHttpSetTimeouts(session.h, t.resolveMs, t.connectMs, t.sendMs, t.receiveMs);

    Handle connect{ WinHttpConnect(session.h, SERVER_HOST.c_str(), SERVER_PORT, 0) };
    if (!connect.h) return result;

    Handle request{ WinHttpOpenRequest(connect.h, method.c_str(), path.c_str(), NULL,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) };
    if (!request.h) return result;

    std::wstring headers = L"Content-Type: application/json\r\n";
    if (!bearerToken.empty()) headers += L"Authorization: Bearer " + Widen(bearerToken) + L"\r\n";
    if (!pluginVersion.empty()) headers += L"X-MechTrak-Plugin: " + Widen(pluginVersion) + L"\r\n";
    WinHttpAddRequestHeaders(request.h, headers.c_str(), (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);

    LPVOID data = body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)body.data();
    if (!WinHttpSendRequest(request.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, data,
        (DWORD)body.size(), (DWORD)body.size(), 0)) return result;
    if (!WinHttpReceiveResponse(request.h, NULL)) return result;

    DWORD status = 0, size = sizeof(status);
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);

    std::string response;
    for (;;) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.h, &available) || available == 0) break;
        std::string chunk(available, '\0');
        DWORD read = 0;
        if (!WinHttpReadData(request.h, chunk.data(), available, &read) || read == 0) break;
        response.append(chunk.data(), read);
    }
    result.status = (int)status;
    result.body = std::move(response);
    return result;
}
