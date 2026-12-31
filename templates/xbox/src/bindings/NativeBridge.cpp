// ネイティブの処理との窓口 (window.next2dNative) の実装。
//
// デスクトップ版 (Electron の templates/electron/native-bridge.cjs と preload.cjs) と同じ使い方と
// 同じ JSON のやり取りを、埋め込み側の関数 (Next2DNativeBridgeProvider) の上に作る。コアが行うのは
//   - JavaScript の request / onEvent と、結果を待つ要求の管理 (時間切れ、数の上限)
//   - 許可したメソッドだけを通すこと、1 通の大きさの上限
//   - 埋め込み側から届いた 1 通 (結果・出来事) を、メインのスレッドでアプリへ配ること
// だけで、要求の中身は埋め込み側 (ゲームが用意したネイティブの処理) の仕事になる。
//
// スレッド: 埋め込み側は next2d_host_native_message をどのスレッドから呼んでもよい。届いた 1 通は
// いったん待ち行列に積み、next2d_host_frame の中 (PumpNativeBridge) でアプリへ配る。
#include "Bindings.h"

#include "core/next2d_host_core.h"
#include "v8/V8Util.h"

#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace next2d {

using v8util::Str;
using v8util::SetMethod;
using v8util::ToStdString;

namespace {

// 1 通の大きさの上限 (デスクトップ版の native-bridge.cjs と同じ)
constexpr size_t kMaxMessageBytes = 256 * 1024;

struct NativeMessage {
    std::string text;
    bool too_large = false;
};

std::mutex g_mutex;
std::vector<NativeMessage> g_messages;          // g_mutex で保護
Next2DNativeBridgeProvider g_provider = {};     // g_mutex で保護
std::string g_methods;                          // g_mutex で保護 (g_provider.methods の複製)
bool g_has_provider = false;                    // g_mutex で保護

// メインの isolate (メインのスレッドだけが触る)
v8::Isolate* g_isolate = nullptr;

bool CurrentProvider(Next2DNativeBridgeProvider* out)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_has_provider) {
        return false;
    }
    *out = g_provider;
    return true;
}

// __next2d_native_post(message) -> 渡せたら true (大きすぎる、または窓口が無ければ false)
void NativePost(const v8::FunctionCallbackInfo<v8::Value>& args)
{
    v8::Isolate* isolate = args.GetIsolate();
    const std::string message = args.Length() > 0 ? ToStdString(isolate, args[0]) : std::string();
    Next2DNativeBridgeProvider provider;
    if (message.empty() || message.size() > kMaxMessageBytes || !CurrentProvider(&provider)) {
        args.GetReturnValue().Set(false);
        return;
    }
    provider.post(message.data(), message.size(), provider.user);
    args.GetReturnValue().Set(true);
}

// JavaScript 側: window.next2dNative と、ホストから 1 通を受け取る関数。
// 判定と文言は templates/electron/native-bridge.cjs に合わせている。
const char kNativeBridgeScript[] = R"JS(
(function (global, methodList) {
    "use strict";

    const post = global.__next2d_native_post;
    delete global.__next2d_native_post;

    const TIMEOUT_MS = 15000;
    const MAX_PENDING = 128;

    const methods = new Set(methodList);
    const pending = new Map();
    const listeners = new Set();
    let sequence = 0;
    let failure = null;

    const emit = function (message) {
        for (const listener of Array.from(listeners)) {
            try { listener(message); } catch (e) { console.error(e); }
        }
    };

    const fail = function (reason) {
        if (failure) { return; }
        failure = reason;
        for (const entry of pending.values()) {
            global.clearTimeout(entry.timer);
            entry.reject(new Error(reason));
        }
        pending.clear();
        emit({ "event": "bridge.closed", "data": { "reason": reason } });
    };

    // すぐに失敗する要求も、呼び出し側が await (catch) を付けた後で拒否する。その場で拒否すると、
    // コアは受け取り手の無い拒否として報告してしまう (ブラウザと違い、付くのを待たずに報告する)
    const rejectLater = function (message) {
        return Promise.resolve().then(function () { throw new Error(message); });
    };

    const request = function (method, params) {
        if (failure) { return rejectLater(failure); }
        if (!methods.has(method)) { return rejectLater("Native method not allowed"); }
        if (pending.size >= MAX_PENDING) { return rejectLater("Native bridge busy"); }
        let line;
        try {
            line = JSON.stringify({ "id": sequence + 1, "method": method, "params": params === undefined ? null : params });
        } catch (e) {
            return rejectLater(e && e.message ? e.message : String(e));
        }
        if (!post(line)) { return rejectLater("Native request too large"); }
        const id = ++sequence;
        return new Promise(function (resolve, reject) {
            const timer = global.setTimeout(function () {
                pending.delete(id);
                reject(new Error("Native request timed out"));
            }, TIMEOUT_MS);
            pending.set(id, { "resolve": resolve, "reject": reject, "timer": timer });
        });
    };

    const onEvent = function (listener) {
        if (typeof listener !== "function") { throw new TypeError("Expected event listener"); }
        // 同じ関数を 2 回登録しても 1 回として扱う (Set)。戻り値で登録を外す
        const entry = function (message) { listener(message); };
        listeners.add(entry);
        return function () { listeners.delete(entry); };
    };

    Object.defineProperty(global, "next2dNative", {
        "value": Object.freeze({ "request": request, "onEvent": onEvent }),
        "enumerable": true
    });

    // ホストから: ネイティブの処理が返した 1 通 (結果か出来事)
    Object.defineProperty(global, "__next2d_native_dispatch", {
        "enumerable": false,
        "value": function (line, tooLarge) {
            if (failure) { return; }
            if (tooLarge) { fail("Native message too large"); return; }
            try {
                const message = JSON.parse(line);
                if (!message || typeof message !== "object") { throw new Error("Invalid message"); }
                if (typeof message.event === "string" && message.event.length <= 64 && message.event !== "bridge.closed") {
                    emit({ "event": message.event, "data": message.data === undefined ? null : message.data });
                } else if (Number.isSafeInteger(message.id)) {
                    const entry = pending.get(message.id);
                    if (!entry) { return; }
                    global.clearTimeout(entry.timer);
                    pending.delete(message.id);
                    if (typeof message.error === "string") {
                        entry.reject(new Error(message.error));
                    } else {
                        entry.resolve(message.result === undefined ? null : message.result);
                    }
                } else {
                    throw new Error("Invalid message");
                }
            } catch (e) {
                fail("Invalid native protocol");
            }
        }
    });
})
)JS";

std::vector<std::string> SplitMethods(const std::string& text)
{
    std::vector<std::string> out;
    size_t begin = 0;
    while (begin <= text.size()) {
        size_t end = text.find(',', begin);
        if (end == std::string::npos) {
            end = text.size();
        }
        std::string name = text.substr(begin, end - begin);
        const size_t first = name.find_first_not_of(" \t");
        const size_t last = name.find_last_not_of(" \t");
        if (first != std::string::npos) {
            out.push_back(name.substr(first, last - first + 1));
        }
        begin = end + 1;
    }
    return out;
}

} // namespace

void InstallNativeBridge(v8::Isolate* isolate, v8::Local<v8::Object> global)
{
    // 1 通を配るのはメインのスレッドだけなので、最初に用意された isolate (メイン) にだけ置く。
    // worker の中では next2dNative は未定義のまま。窓口が設定されていなければ何も置かない
    // (デスクトップ版でも、設定したゲームにだけ用意される)。
    if (g_isolate && g_isolate != isolate) {
        return;
    }
    std::string methods;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_has_provider) {
            return;
        }
        methods = g_methods;
    }
    g_isolate = isolate;

    v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
    SetMethod(isolate, global, "__next2d_native_post", NativePost);

    const std::vector<std::string> names = SplitMethods(methods);
    v8::Local<v8::Array> list = v8::Array::New(isolate, static_cast<int>(names.size()));
    for (size_t i = 0; i < names.size(); ++i) {
        list->Set(ctx, static_cast<uint32_t>(i), Str(isolate, names[i].c_str())).Check();
    }

    v8::TryCatch tc(isolate);
    v8::Local<v8::Script> script;
    v8::Local<v8::Value> factory;
    if (v8::Script::Compile(ctx, Str(isolate, kNativeBridgeScript)).ToLocal(&script)
        && script->Run(ctx).ToLocal(&factory) && factory->IsFunction()) {
        v8::Local<v8::Value> argv[2] = { global, list };
        (void) factory.As<v8::Function>()->Call(ctx, v8::Undefined(isolate), 2, argv);
    }
    v8util::ReportCaught(isolate, &tc, "native bridge setup");
}

void PumpNativeBridge(v8::Isolate* isolate)
{
    if (!g_isolate || isolate != g_isolate) {
        return;
    }

    std::vector<NativeMessage> messages;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_messages.empty()) {
            return;
        }
        messages.swap(g_messages);
    }

    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
    v8::Local<v8::Value> dispatch_value;
    if (!ctx->Global()->Get(ctx, Str(isolate, "__next2d_native_dispatch")).ToLocal(&dispatch_value)
        || !dispatch_value->IsFunction()) {
        return;
    }
    v8::Local<v8::Function> dispatch = dispatch_value.As<v8::Function>();

    for (const NativeMessage& message : messages) {
        v8::HandleScope scope(isolate);
        v8::Local<v8::String> text = v8::String::Empty(isolate);
        if (!message.too_large && !message.text.empty()) {
            if (!v8::String::NewFromUtf8(isolate, message.text.data(), v8::NewStringType::kNormal,
                    static_cast<int>(message.text.size())).ToLocal(&text)) {
                text = v8::String::Empty(isolate);
            }
        }
        v8::Local<v8::Value> argv[2] = { text, v8::Boolean::New(isolate, message.too_large) };
        v8::TryCatch tc(isolate);
        (void) dispatch->Call(ctx, ctx->Global(), 2, argv);
        v8util::ReportCaught(isolate, &tc, "native bridge message");
    }
}

void ShutdownNativeBridge()
{
    g_isolate = nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_messages.clear();
}

} // namespace next2d

extern "C" {

void next2d_host_set_native_bridge(const Next2DNativeBridgeProvider* provider)
{
    std::lock_guard<std::mutex> lock(next2d::g_mutex);
    if (provider && provider->post && provider->methods) {
        next2d::g_provider = *provider;
        next2d::g_methods = provider->methods;
        next2d::g_provider.methods = nullptr;  // 呼び出し元の文字列は持ち続けない (g_methods を使う)
        next2d::g_has_provider = true;
    } else {
        next2d::g_provider = {};
        next2d::g_methods.clear();
        next2d::g_has_provider = false;
    }
}

void next2d_host_native_message(const char* message, size_t size)
{
    next2d::NativeMessage entry;
    if (size > next2d::kMaxMessageBytes) {
        entry.too_large = true;
    } else if (message && size) {
        entry.text.assign(message, size);
    }
    std::lock_guard<std::mutex> lock(next2d::g_mutex);
    next2d::g_messages.push_back(std::move(entry));
}

} // extern "C"
