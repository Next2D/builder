// WebSocket (ブラウザの WebSocket と同じ使い方) の実装。
//
// 通信そのものは、コアの外から渡された関数群 (Next2DWebSocketProvider) に任せる。コアが行うのは
//   - JavaScript の WebSocket クラス (readyState、on~ / addEventListener、send、close)
//   - 通信側から届いた出来事 (接続完了・受信・エラー・切断) を、メインのスレッドでアプリへ配ること
// だけで、名前解決・TLS・WebSocket の手順は通信側の仕事になる。
// 通信側が無い環境では、接続は「失敗」としてアプリへ届く (error → close、コード 1006)。
//
// スレッド: 通信側は next2d_host_websocket_event をどのスレッドから呼んでもよい。出来事は
// いったん待ち行列に積み、next2d_host_frame の中 (PumpWebSocketEvents) でアプリへ配る。
#include "Bindings.h"

#include "HostContext.h"
#include "core/next2d_host_core.h"
#include "platform/WebSocketProvider.h"
#include "v8/V8Util.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace next2d {

using v8util::Str;
using v8util::SetMethod;
using v8util::ToStdString;

namespace {

struct SocketEvent {
    uint32_t id = 0;
    int32_t kind = 0;
    int32_t code = 0;
    std::vector<uint8_t> data;
};

std::mutex g_mutex;
std::vector<SocketEvent> g_events;          // g_mutex で保護
Next2DWebSocketProvider g_provider = {};    // g_mutex で保護
bool g_has_provider = false;                // g_mutex で保護

std::atomic<uint32_t> g_next_id{1};

// メインの isolate と、そこで開いている接続 (メインのスレッドだけが触る)
v8::Isolate* g_isolate = nullptr;
std::set<uint32_t> g_open_ids;

// 使う通信側を返す。埋め込み側が渡していなければ、この環境の既定 (あれば) を使う。
bool CurrentProvider(Next2DWebSocketProvider* out)
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_has_provider) {
            *out = g_provider;
            return true;
        }
    }
    const Next2DWebSocketProvider* fallback = websocket::DefaultProvider();
    if (fallback && fallback->open && fallback->send && fallback->close) {
        *out = *fallback;
        return true;
    }
    return false;
}

void PushEvent(uint32_t id, int32_t kind, const uint8_t* data, size_t size, int32_t code)
{
    SocketEvent event;
    event.id = id;
    event.kind = kind;
    event.code = code;
    if (data && size) {
        event.data.assign(data, data + size);
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_events.push_back(std::move(event));
}

// __next2d_ws_open(url, protocols) -> id
void SocketOpen(const v8::FunctionCallbackInfo<v8::Value>& args)
{
    v8::Isolate* isolate = args.GetIsolate();
    const std::string url = args.Length() > 0 ? ToStdString(isolate, args[0]) : std::string();
    const std::string protocols = args.Length() > 1 ? ToStdString(isolate, args[1]) : std::string();

    const uint32_t id = g_next_id.fetch_add(1);
    g_open_ids.insert(id);

    Next2DWebSocketProvider provider;
    if (CurrentProvider(&provider)) {
        provider.open(id, url.c_str(), protocols.c_str(), provider.user);
    } else {
        // 通信側が無い: 接続の失敗として届ける
        PushEvent(id, NEXT2D_WEBSOCKET_ERROR, nullptr, 0, 0);
        PushEvent(id, NEXT2D_WEBSOCKET_CLOSE, nullptr, 0, 1006);
    }
    args.GetReturnValue().Set(v8::Integer::NewFromUnsigned(isolate, id));
}

// __next2d_ws_send(id, data, binary)
void SocketSend(const v8::FunctionCallbackInfo<v8::Value>& args)
{
    v8::Isolate* isolate = args.GetIsolate();
    if (args.Length() < 2 || !args[0]->IsUint32()) {
        return;
    }
    const uint32_t id = args[0].As<v8::Uint32>()->Value();
    if (!g_open_ids.count(id)) {
        return;
    }

    Next2DWebSocketProvider provider;
    if (!CurrentProvider(&provider)) {
        return;
    }

    v8::Local<v8::Value> value = args[1];
    if (value->IsArrayBuffer()) {
        auto store = value.As<v8::ArrayBuffer>()->GetBackingStore();
        provider.send(id, static_cast<const uint8_t*>(store->Data()), store->ByteLength(), 1, provider.user);
    } else if (value->IsArrayBufferView()) {
        v8::Local<v8::ArrayBufferView> view = value.As<v8::ArrayBufferView>();
        std::vector<uint8_t> bytes(view->ByteLength());
        if (!bytes.empty()) {
            view->CopyContents(bytes.data(), bytes.size());
        }
        provider.send(id, bytes.data(), bytes.size(), 1, provider.user);
    } else {
        const std::string text = ToStdString(isolate, value);
        provider.send(id, reinterpret_cast<const uint8_t*>(text.data()), text.size(), 0, provider.user);
    }
}

// __next2d_ws_close(id, code, reason)
void SocketClose(const v8::FunctionCallbackInfo<v8::Value>& args)
{
    v8::Isolate* isolate = args.GetIsolate();
    if (args.Length() < 1 || !args[0]->IsUint32()) {
        return;
    }
    const uint32_t id = args[0].As<v8::Uint32>()->Value();
    if (!g_open_ids.count(id)) {
        return;
    }
    const int32_t code = args.Length() > 1 && args[1]->IsInt32() ? args[1].As<v8::Int32>()->Value() : 1000;
    const std::string reason = args.Length() > 2 ? ToStdString(isolate, args[2]) : std::string();

    Next2DWebSocketProvider provider;
    if (CurrentProvider(&provider)) {
        provider.close(id, code, reason.c_str(), provider.user);
    }
}

// JavaScript 側: WebSocket クラスと、ホストから出来事を受け取る関数
const char kWebSocketScript[] = R"JS(
(function (global) {
    "use strict";

    const open  = global.__next2d_ws_open;
    const send  = global.__next2d_ws_send;
    const close = global.__next2d_ws_close;
    delete global.__next2d_ws_open;
    delete global.__next2d_ws_send;
    delete global.__next2d_ws_close;

    const CONNECTING = 0, OPEN = 1, CLOSING = 2, CLOSED = 3;
    const sockets = new Map();

    const fail = function (message, name) {
        if (typeof global.DOMException === "function") {
            return new global.DOMException(message, name);
        }
        const error = new Error(message);
        error.name = name;
        return error;
    };

    const makeEvent = function (type, target, fields) {
        let event;
        try {
            event = typeof global.Event === "function" ? new global.Event(type) : { "type": type };
        } catch (e) {
            event = { "type": type };
        }
        const define = function (name, value) {
            try {
                Object.defineProperty(event, name, { "value": value, "configurable": true, "enumerable": true });
            } catch (e) { /* 読み取り専用のままでよい */ }
        };
        define("target", target);
        define("currentTarget", target);
        if (fields) {
            for (const name in fields) {
                define(name, fields[name]);
            }
        }
        return event;
    };

    const fire = function (socket, type, fields) {
        const event = makeEvent(type, socket, fields);
        const handler = socket["on" + type];
        if (typeof handler === "function") {
            try { handler.call(socket, event); } catch (e) { console.error(e); }
        }
        const list = socket._listeners[type];
        if (list) {
            for (const listener of list.slice()) {
                try {
                    if (typeof listener === "function") {
                        listener.call(socket, event);
                    } else if (listener && typeof listener.handleEvent === "function") {
                        listener.handleEvent(event);
                    }
                } catch (e) { console.error(e); }
            }
        }
    };

    class WebSocket {
        constructor (url, protocols) {
            const text = String(url);
            if (!/^wss?:\/\/[^/?#]+/i.test(text) || text.indexOf("#") !== -1) {
                throw fail("Failed to construct 'WebSocket': The URL '" + text + "' is invalid.", "SyntaxError");
            }

            const list = protocols === undefined || protocols === null
                ? []
                : Array.isArray(protocols) ? protocols.map(String) : [String(protocols)];
            for (let idx = 0; idx < list.length; ++idx) {
                if (!/^[!#$%&'*+\-.^_`|~0-9A-Za-z]+$/.test(list[idx]) || list.indexOf(list[idx]) !== idx) {
                    throw fail("Failed to construct 'WebSocket': The subprotocol '" + list[idx] + "' is invalid.", "SyntaxError");
                }
            }

            this.url = text;
            this.protocol = "";
            this.extensions = "";
            this.binaryType = "blob";
            this.bufferedAmount = 0;
            this.readyState = CONNECTING;
            this.onopen = null;
            this.onmessage = null;
            this.onerror = null;
            this.onclose = null;
            this._listeners = {};
            this._id = open(text, list.join(","));
            sockets.set(this._id, this);
        }

        addEventListener (type, listener) {
            if (!listener) { return; }
            const list = this._listeners[type] || (this._listeners[type] = []);
            if (list.indexOf(listener) === -1) {
                list.push(listener);
            }
        }

        removeEventListener (type, listener) {
            const list = this._listeners[type];
            if (!list) { return; }
            const index = list.indexOf(listener);
            if (index !== -1) {
                list.splice(index, 1);
            }
        }

        dispatchEvent (event) {
            fire(this, event.type, null);
            return true;
        }

        send (data) {
            if (this.readyState === CONNECTING) {
                throw fail("Failed to execute 'send' on 'WebSocket': Still in CONNECTING state.", "InvalidStateError");
            }
            if (this.readyState !== OPEN) {
                return;
            }
            if (data instanceof ArrayBuffer || ArrayBuffer.isView(data)) {
                send(this._id, data);
            } else {
                send(this._id, String(data));
            }
        }

        close (code, reason) {
            if (code !== undefined && code !== 1000 && !(code >= 3000 && code <= 4999)) {
                throw fail("Failed to execute 'close' on 'WebSocket': The close code must be either 1000, or between 3000 and 4999.", "InvalidAccessError");
            }
            if (this.readyState === CLOSING || this.readyState === CLOSED) {
                return;
            }
            this.readyState = CLOSING;
            close(this._id, code === undefined ? 1000 : code, reason === undefined ? "" : String(reason));
        }
    }

    for (const target of [WebSocket, WebSocket.prototype]) {
        Object.defineProperty(target, "CONNECTING", { "value": CONNECTING, "enumerable": true });
        Object.defineProperty(target, "OPEN", { "value": OPEN, "enumerable": true });
        Object.defineProperty(target, "CLOSING", { "value": CLOSING, "enumerable": true });
        Object.defineProperty(target, "CLOSED", { "value": CLOSED, "enumerable": true });
    }

    global.WebSocket = WebSocket;

    // ホストから: kind = 0 接続完了 / 1 テキスト受信 / 2 バイナリ受信 / 3 エラー / 4 切断
    Object.defineProperty(global, "__next2d_ws_dispatch", {
        "enumerable": false,
        "value": function (id, kind, data, code) {
            const socket = sockets.get(id);
            if (!socket) {
                return;
            }
            switch (kind) {
                case 0:
                    if (socket.readyState === CONNECTING) {
                        socket.readyState = OPEN;
                        socket.protocol = data || "";
                        fire(socket, "open", null);
                    }
                    break;
                case 1:
                    if (socket.readyState === OPEN || socket.readyState === CLOSING) {
                        fire(socket, "message", { "data": data, "origin": socket.url, "lastEventId": "" });
                    }
                    break;
                case 2:
                    if (socket.readyState === OPEN || socket.readyState === CLOSING) {
                        const body = socket.binaryType === "arraybuffer" || typeof global.Blob !== "function"
                            ? data
                            : new global.Blob([data]);
                        fire(socket, "message", { "data": body, "origin": socket.url, "lastEventId": "" });
                    }
                    break;
                case 3:
                    if (socket.readyState !== CLOSED) {
                        fire(socket, "error", null);
                    }
                    break;
                case 4:
                    if (socket.readyState !== CLOSED) {
                        socket.readyState = CLOSED;
                        sockets.delete(id);
                        fire(socket, "close", { "code": code, "reason": data || "", "wasClean": code !== 1006 });
                    }
                    break;
            }
        }
    });
})(globalThis);
)JS";

} // namespace

void InstallWebSocket(v8::Isolate* isolate, v8::Local<v8::Object> global)
{
    // 出来事を配るのはメインのスレッドだけなので、最初に用意された isolate (メイン) にだけ置く。
    // worker の中では WebSocket は未定義のまま。
    if (g_isolate && g_isolate != isolate) {
        return;
    }
    g_isolate = isolate;

    v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
    SetMethod(isolate, global, "__next2d_ws_open", SocketOpen);
    SetMethod(isolate, global, "__next2d_ws_send", SocketSend);
    SetMethod(isolate, global, "__next2d_ws_close", SocketClose);

    v8::TryCatch tc(isolate);
    v8::Local<v8::Script> script;
    if (v8::Script::Compile(ctx, Str(isolate, kWebSocketScript)).ToLocal(&script)) {
        (void) script->Run(ctx);
    }
    v8util::ReportCaught(isolate, &tc, "WebSocket setup");
}

void PumpWebSocketEvents(v8::Isolate* isolate)
{
    if (isolate != g_isolate) {
        return;
    }

    std::vector<SocketEvent> events;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_events.empty()) {
            return;
        }
        events.swap(g_events);
    }

    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
    v8::Local<v8::Value> dispatch_value;
    if (!ctx->Global()->Get(ctx, Str(isolate, "__next2d_ws_dispatch")).ToLocal(&dispatch_value)
        || !dispatch_value->IsFunction()) {
        return;
    }
    v8::Local<v8::Function> dispatch = dispatch_value.As<v8::Function>();

    for (const SocketEvent& event : events) {
        // すでに閉じた (または終了処理で手放した) 接続の出来事は捨てる
        if (!g_open_ids.count(event.id)) {
            continue;
        }
        if (event.kind == NEXT2D_WEBSOCKET_CLOSE) {
            g_open_ids.erase(event.id);
        }

        v8::HandleScope scope(isolate);
        v8::Local<v8::Value> data = v8::Undefined(isolate);
        if (event.kind == NEXT2D_WEBSOCKET_BINARY) {
            std::unique_ptr<v8::BackingStore> store =
                v8::ArrayBuffer::NewBackingStore(isolate, event.data.size());
            if (!event.data.empty()) {
                std::memcpy(store->Data(), event.data.data(), event.data.size());
            }
            data = v8::ArrayBuffer::New(isolate, std::move(store));
        } else if (!event.data.empty()) {
            v8::Local<v8::String> text;
            if (v8::String::NewFromUtf8(
                    isolate, reinterpret_cast<const char*>(event.data.data()),
                    v8::NewStringType::kNormal, static_cast<int>(event.data.size())).ToLocal(&text)) {
                data = text;
            }
        } else if (event.kind == NEXT2D_WEBSOCKET_TEXT) {
            data = v8::String::Empty(isolate);
        }

        v8::Local<v8::Value> argv[4] = {
            v8::Integer::NewFromUnsigned(isolate, event.id),
            v8::Integer::New(isolate, event.kind),
            data,
            v8::Integer::New(isolate, event.code),
        };
        v8::TryCatch tc(isolate);
        (void) dispatch->Call(ctx, ctx->Global(), 4, argv);
        v8util::ReportCaught(isolate, &tc, "WebSocket event");
    }
}

void ShutdownWebSocket()
{
    // 開いたままの接続を閉じる (アプリへの通知はもう行わない)
    Next2DWebSocketProvider provider;
    if (CurrentProvider(&provider)) {
        for (const uint32_t id : g_open_ids) {
            provider.close(id, 1001, "", provider.user);
        }
    }
    g_open_ids.clear();
    g_isolate = nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_events.clear();
}

} // namespace next2d

extern "C" {

void next2d_host_set_websocket_provider(const Next2DWebSocketProvider* provider)
{
    std::lock_guard<std::mutex> lock(next2d::g_mutex);
    if (provider && provider->open && provider->send && provider->close) {
        next2d::g_provider = *provider;
        next2d::g_has_provider = true;
    } else {
        next2d::g_provider = {};
        next2d::g_has_provider = false;
    }
}

void next2d_host_websocket_event(
    uint32_t id, int32_t kind, const uint8_t* data, size_t size, int32_t code)
{
    next2d::PushEvent(id, kind, data, size, code);
}

} // extern "C"
