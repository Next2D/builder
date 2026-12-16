// WebSocket の既定の通信側。Windows (デスクトップ) では WinHTTP の WebSocket を使う (ws:// と wss://)。
// それ以外の環境では持たない (埋め込み側が next2d_host_set_websocket_provider で渡す)。
// コンソール向けのビルド (NEXT2D_XBOX_CONSOLE) でも持たない: 実機で確かめるまでは通信の API を使わない。
//
// 接続ごとに 2 本のスレッドを使う:
//   受信のスレッド … 名前解決・接続・WebSocket への切り替えを行い、以後は受信を待ち続ける
//   送信のスレッド … 送信の待ち行列を順に送る (切断の開始もここで行う)
// WinHTTP の呼び出しは完了まで戻らないので、アプリのスレッドからは直接呼ばない。
#include "WebSocketProvider.h"

#if defined(_WIN32) && !NEXT2D_XBOX_CONSOLE

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <winhttp.h>

#include <condition_variable>
#include <deque>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "winhttp.lib")

namespace next2d::websocket {

namespace {

struct Outgoing {
    std::vector<uint8_t> data;
    bool binary = false;
};

struct Connection {
    uint32_t id = 0;
    bool secure = false;
    std::wstring host;
    INTERNET_PORT port = 0;
    std::wstring path;
    std::wstring protocols;

    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Outgoing> outbox;       // mutex で保護
    bool close_requested = false;      // mutex で保護
    int close_code = 1000;             // mutex で保護
    std::string close_reason;          // mutex で保護
    bool finished = false;             // mutex で保護 (受信のスレッドが終わった)
    HINTERNET socket = nullptr;        // mutex で保護 (切り替えが済むまで nullptr)
};

std::mutex g_mutex;
std::map<uint32_t, std::shared_ptr<Connection>> g_connections;   // g_mutex で保護

std::wstring Widen(const std::string& text)
{
    if (text.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(size > 0 ? size : 0), L'\0');
    if (size > 0) {
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    }
    return out;
}

std::string Narrow(const wchar_t* text, int length)
{
    if (!text || length <= 0) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(size > 0 ? size : 0), '\0');
    if (size > 0) {
        WideCharToMultiByte(CP_UTF8, 0, text, length, out.data(), size, nullptr, nullptr);
    }
    return out;
}

// "ws://host[:port]/path?query" を分ける。失敗時 false。
bool ParseUrl(const std::string& url, Connection* out)
{
    size_t pos = 0;
    if (url.size() >= 6 && _strnicmp(url.c_str(), "wss://", 6) == 0) {
        out->secure = true;
        pos = 6;
    } else if (url.size() >= 5 && _strnicmp(url.c_str(), "ws://", 5) == 0) {
        out->secure = false;
        pos = 5;
    } else {
        return false;
    }

    const size_t end = url.find_first_of("/?", pos);
    std::string authority = url.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
    std::string path = end == std::string::npos ? "/" : url.substr(end);
    if (path.empty() || path[0] == '?') {
        path = "/" + path;
    }
    if (authority.empty()) {
        return false;
    }

    int port = out->secure ? 443 : 80;
    // IPv6 の "[::1]:8080" と、通常の "host:8080"
    size_t colon = std::string::npos;
    if (authority[0] == '[') {
        const size_t close = authority.find(']');
        if (close == std::string::npos) {
            return false;
        }
        if (close + 1 < authority.size() && authority[close + 1] == ':') {
            colon = close + 1;
        }
    } else {
        colon = authority.rfind(':');
    }
    if (colon != std::string::npos) {
        const std::string digits = authority.substr(colon + 1);
        if (digits.empty() || digits.size() > 5 || digits.find_first_not_of("0123456789") != std::string::npos) {
            return false;
        }
        port = std::stoi(digits);
        if (port <= 0 || port > 65535) {
            return false;
        }
        authority.resize(colon);
    }

    out->host = Widen(authority);
    out->port = static_cast<INTERNET_PORT>(port);
    out->path = Widen(path);
    return !out->host.empty();
}

void Emit(uint32_t id, int32_t kind, const void* data, size_t size, int32_t code)
{
    next2d_host_websocket_event(id, kind, static_cast<const uint8_t*>(data), size, code);
}

// 送信のスレッド: 待ち行列を順に送り、切断の依頼が来たら切断を始めて終わる
void SendLoop(std::shared_ptr<Connection> connection)
{
    for (;;) {
        Outgoing item;
        bool close = false;
        int code = 1000;
        std::string reason;
        HINTERNET socket = nullptr;
        {
            std::unique_lock<std::mutex> lock(connection->mutex);
            connection->wake.wait(lock, [&] {
                return connection->finished || connection->close_requested || !connection->outbox.empty();
            });
            if (connection->finished) {
                return;
            }
            socket = connection->socket;
            if (!connection->outbox.empty()) {
                item = std::move(connection->outbox.front());
                connection->outbox.pop_front();
            } else {
                close = true;
                code = connection->close_code;
                reason = connection->close_reason;
            }
        }

        if (close) {
            // 切断の合図を送る。相手の返事は受信のスレッドが受け取り、そこで終わる
            WinHttpWebSocketShutdown(socket, static_cast<USHORT>(code),
                                     reason.empty() ? nullptr : reason.data(),
                                     static_cast<DWORD>(reason.size() > 123 ? 123 : reason.size()));
            return;
        }

        WinHttpWebSocketSend(
            socket,
            item.binary ? WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE : WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
            item.data.empty() ? nullptr : item.data.data(), static_cast<DWORD>(item.data.size()));
    }
}

// 受信のスレッド
void ReceiveLoop(std::shared_ptr<Connection> connection)
{
    const uint32_t id = connection->id;
    HINTERNET session = nullptr;
    HINTERNET connect = nullptr;
    HINTERNET request = nullptr;
    HINTERNET socket = nullptr;
    std::thread sender;
    int close_code = 1006;
    std::string close_reason;
    bool opened = false;
    const char* failed_step = nullptr;
    DWORD failed_error = 0;
    // 失敗した手順と OS のエラー番号を控えて、接続の手順を抜ける
#define NEXT2D_WS_FAIL(step) { failed_step = step; failed_error = GetLastError(); break; }

    do {
        session = WinHttpOpen(L"Next2D", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!session) NEXT2D_WS_FAIL("open session")
        // 名前解決は既定、接続・送信・応答待ちは 15 秒まで
        WinHttpSetTimeouts(session, 0, 15000, 15000, 15000);

        connect = WinHttpConnect(session, connection->host.c_str(), connection->port, 0);
        if (!connect) NEXT2D_WS_FAIL("connect")
        request = WinHttpOpenRequest(connect, L"GET", connection->path.c_str(), nullptr,
                                     WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                     connection->secure ? WINHTTP_FLAG_SECURE : 0);
        if (!request) NEXT2D_WS_FAIL("open request")
        if (!WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0)) NEXT2D_WS_FAIL("request upgrade")
        if (!connection->protocols.empty()) {
            const std::wstring header = L"Sec-WebSocket-Protocol: " + connection->protocols;
            WinHttpAddRequestHeaders(request, header.c_str(), static_cast<DWORD>(-1), WINHTTP_ADDREQ_FLAG_ADD);
        }
        if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0)) NEXT2D_WS_FAIL("send request")
        if (!WinHttpReceiveResponse(request, nullptr)) NEXT2D_WS_FAIL("receive response")

        // 切り替えを受け入れた応答は 101。それ以外 (403 など) は接続の失敗
        {
            DWORD status = 0;
            DWORD size = sizeof(status);
            if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                     WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)
                || status != 101) {
                failed_step = "upgrade (HTTP status)";
                failed_error = status;
                break;
            }
        }

        // 相手が選んだサブプロトコル
        std::string protocol;
        {
            wchar_t buffer[256];
            DWORD size = sizeof(buffer);
            if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CUSTOM, L"Sec-WebSocket-Protocol",
                                    buffer, &size, WINHTTP_NO_HEADER_INDEX)) {
                protocol = Narrow(buffer, static_cast<int>(size / sizeof(wchar_t)));
            }
        }

        socket = WinHttpWebSocketCompleteUpgrade(request, 0);
        if (!socket) NEXT2D_WS_FAIL("complete upgrade")
        WinHttpCloseHandle(request);
        request = nullptr;

        // 受信は、相手が何も送ってこない間も待ち続ける
        DWORD infinite = 0xFFFFFFFF;
        WinHttpSetOption(socket, WINHTTP_OPTION_RECEIVE_TIMEOUT, &infinite, sizeof(infinite));

        {
            std::lock_guard<std::mutex> lock(connection->mutex);
            connection->socket = socket;
        }
        opened = true;
        Emit(id, NEXT2D_WEBSOCKET_OPEN, protocol.data(), protocol.size(), 0);
        sender = std::thread(SendLoop, connection);

        std::vector<uint8_t> message;
        std::vector<uint8_t> chunk(16 * 1024);
        for (;;) {
            DWORD read = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE type = WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE;
            const DWORD result = WinHttpWebSocketReceive(
                socket, chunk.data(), static_cast<DWORD>(chunk.size()), &read, &type);
            if (result != ERROR_SUCCESS) {
                break;   // 回線が切れた、または終了処理でハンドルを閉じた
            }

            if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                USHORT status = 1005;
                char reason[124];
                DWORD reason_size = 0;
                if (WinHttpWebSocketQueryCloseStatus(socket, &status, reason, sizeof(reason) - 1, &reason_size)
                    == ERROR_SUCCESS) {
                    close_code = status;
                    close_reason.assign(reason, reason_size);
                } else {
                    close_code = 1005;
                }
                // こちらから切断を始めていなければ、相手の切断に応える
                bool requested = false;
                {
                    std::lock_guard<std::mutex> lock(connection->mutex);
                    requested = connection->close_requested;
                }
                if (!requested) {
                    WinHttpWebSocketShutdown(socket, status == 1005 ? 1000 : status, nullptr, 0);
                }
                break;
            }

            message.insert(message.end(), chunk.data(), chunk.data() + read);
            if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
                Emit(id, NEXT2D_WEBSOCKET_TEXT, message.data(), message.size(), 0);
                message.clear();
            } else if (type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
                Emit(id, NEXT2D_WEBSOCKET_BINARY, message.data(), message.size(), 0);
                message.clear();
            }
            // *_FRAGMENT_BUFFER_TYPE は続きがある: ためておく
        }
    } while (false);
#undef NEXT2D_WS_FAIL

    if (failed_step) {
        std::cerr << "[WebSocket] connection failed at: " << failed_step
                  << " (" << failed_error << ")" << std::endl;
    }

    {
        std::lock_guard<std::mutex> lock(connection->mutex);
        connection->finished = true;
        connection->socket = nullptr;
    }
    connection->wake.notify_all();
    if (sender.joinable()) {
        sender.join();
    }

    if (socket) {
        WinHttpCloseHandle(socket);
    }
    if (request) {
        WinHttpCloseHandle(request);
    }
    if (connect) {
        WinHttpCloseHandle(connect);
    }
    if (session) {
        WinHttpCloseHandle(session);
    }

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_connections.erase(id);
    }

    if (!opened || close_code == 1006) {
        Emit(id, NEXT2D_WEBSOCKET_ERROR, nullptr, 0, 0);
    }
    Emit(id, NEXT2D_WEBSOCKET_CLOSE, close_reason.data(), close_reason.size(), close_code);
}

void Open(uint32_t id, const char* url, const char* protocols, void*)
{
    auto connection = std::make_shared<Connection>();
    connection->id = id;
    if (!url || !ParseUrl(url, connection.get())) {
        Emit(id, NEXT2D_WEBSOCKET_ERROR, nullptr, 0, 0);
        Emit(id, NEXT2D_WEBSOCKET_CLOSE, nullptr, 0, 1006);
        return;
    }

    // "a,b" → "a, b"
    if (protocols) {
        std::string list;
        for (const char* p = protocols; *p; ++p) {
            if (*p == ',') {
                list += ", ";
            } else {
                list += *p;
            }
        }
        connection->protocols = Widen(list);
    }

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_connections[id] = connection;
    }
    std::thread(ReceiveLoop, connection).detach();
}

std::shared_ptr<Connection> Find(uint32_t id)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = g_connections.find(id);
    return it == g_connections.end() ? nullptr : it->second;
}

void Send(uint32_t id, const uint8_t* data, size_t size, int32_t binary, void*)
{
    const std::shared_ptr<Connection> connection = Find(id);
    if (!connection) {
        return;
    }
    Outgoing item;
    item.binary = binary != 0;
    if (data && size) {
        item.data.assign(data, data + size);
    }
    {
        std::lock_guard<std::mutex> lock(connection->mutex);
        if (connection->close_requested || connection->finished) {
            return;
        }
        connection->outbox.push_back(std::move(item));
    }
    connection->wake.notify_all();
}

void Close(uint32_t id, int32_t code, const char* reason, void*)
{
    const std::shared_ptr<Connection> connection = Find(id);
    if (!connection) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(connection->mutex);
        if (connection->close_requested) {
            return;
        }
        connection->close_requested = true;
        connection->close_code = code;
        connection->close_reason = reason ? reason : "";
    }
    connection->wake.notify_all();
}

const Next2DWebSocketProvider g_default_provider = { nullptr, Open, Send, Close };

} // namespace

const Next2DWebSocketProvider* DefaultProvider()
{
    return &g_default_provider;
}

} // namespace next2d::websocket

#else  // Windows (デスクトップ) 以外

namespace next2d::websocket {

const Next2DWebSocketProvider* DefaultProvider()
{
    return nullptr;
}

} // namespace next2d::websocket

#endif
