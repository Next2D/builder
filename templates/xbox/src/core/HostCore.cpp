// HostCore: ホスト共通コアの C 窓口 (next2d_host_core.h) の実装。
//
// main.cpp (Win32 + Dawn の実行ファイル) が行っている起動・フレーム進行・後始末を、
// ウィンドウや GL コンテキストの生成を含まない形でまとめ直したもの。描画は WebGL2
// バインディング (関数テーブルモード) で、GL 関数の解決と提示は埋め込み側のコールバック。
#include "next2d_host_core.h"

#include "../HostContext.h"
#include "../AssetLoader.h"
#include "../EmbeddedAssets.h"
#include "../EventLoop.h"
#include "../gpu/GlesContext.h"
#include "../platform/DecodeQueue.h"
#include "../platform/HostCache.h"
#include "../platform/AssetIntegrity.h"
#include "../platform/GamepadManager.h"
#include "../platform/AudioEngine.h"
#include "../platform/StbTextRasterizer.h"
#include "../worker/WorkerRuntime.h"
#include "../bindings/Bindings.h"
#include "../bindings/EventTarget.h"
#include "../bindings/webgl/GlApi.h"
#include "../v8/V8Runtime.h"

#include <v8-profiler.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace next2d;

namespace {

// レンダラを専用スレッドで動かすための、GL コンテキストの受け渡し (next2d_host_set_render_thread)。
int32_t (*g_render_make_current)(void* user) = nullptr;
void (*g_render_release_current)(void* user) = nullptr;
void* g_render_user = nullptr;

// 埋め込み側のコールバックで提示する GlesContext。
class CallbackGlesContext final : public GlesContext {
public:
    CallbackGlesContext(const Next2DHostConfig& c, bool render_thread)
        : user_(c.user)
        , swap_(c.gl_swap_buffers)
        , make_current_(c.gl_make_current)
        , render_thread_(render_thread)
        , width_(c.width)
        , height_(c.height)
        , default_framebuffer_(c.default_framebuffer)
    {}

    bool MakeCurrent() override
    {
        if (render_thread_) {
            return g_render_make_current(g_render_user) != 0;
        }
        return make_current_ ? make_current_(user_) != 0 : true;
    }

    void ReleaseCurrent() override
    {
        if (render_thread_) {
            g_render_release_current(g_render_user);
        }
    }

    void SwapBuffers() override
    {
        if (swap_) {
            swap_(user_);
        }
        needs_present = false;
    }

    void Resize(int width, int height)
    {
        width_ = width;
        height_ = height;
    }

    int width() const override { return width_; }
    int height() const override { return height_; }
    uint32_t default_framebuffer() const override { return default_framebuffer_; }

private:
    void* user_;
    void (*swap_)(void*);
    int32_t (*make_current_)(void*);
    bool render_thread_;
    int width_;
    int height_;
    uint32_t default_framebuffer_;
};

std::string ReadFile(const fs::path& path)
{
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        return {};
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void RegisterFontsFrom(const fs::path& dir)
{
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        const std::string ext = entry.path().extension().string();
        if (ext != ".ttf" && ext != ".otf" && ext != ".TTF" && ext != ".OTF") {
            continue;
        }
        std::ifstream ifs(entry.path(), std::ios::binary);
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(ifs)),
                                   std::istreambuf_iterator<char>());
        const std::string name = entry.path().stem().string();
        if (stbtext::RegisterFont(name, std::move(bytes))) {
            std::cerr << "[Font] registered: " << name << std::endl;
        }
    }
}

bool g_process_initialized = false;

// 負荷の判定 (next2d_host_set_load_callback): 1 フレームの処理がこの時間を超えたら「重い」とし、
// 重くないフレームがこの回数続いたら「落ち着いた」とする。
constexpr double kHeavyFrameMs = 40.0;
constexpr int kQuietFramesToSettle = 20;

// ---- CPU プロファイル (環境変数 NEXT2D_HOST_PROFILE / NEXT2D_HOST_PROFILE_PERIOD) ----
// V8 の sampling CPU プロファイラで、メインの JS の時間の内訳を標準エラー出力へ出す。jitless でも動く。
//   NEXT2D_HOST_PROFILE        … メインの JS が長くかかったフレームを含む区間 (画面遷移の引っかかりの調査用)
//   NEXT2D_HOST_PROFILE_PERIOD … 指定した秒数ごとに、その間の全フレームの内訳 (ふだんのフレームの重さの調査用)
// フレームとフレームの間 (埋め込み側が次のフレームを待つ間) は待機として数え、内訳に入れない。
//
// NEXT2D_HOST_PROFILE_SAMPLER=interrupt を指定すると、V8 の標準のサンプラー (シグナルで別スレッドから
// スタックを読む) の代わりに、別スレッドから一定間隔で JS のスレッドへ割り込みを頼み
// (Isolate::RequestInterrupt)、割り込んだ時点のスタックを記録する (CpuProfiler::CollectSample)。
// シグナルや他スレッドのレジスタの読み出しが使えず、標準のサンプラーが動かない環境向け。
// 割り込みは JS の関数の入口やループの折り返しで受け付けられるので、ネイティブの処理の途中では
// 記録されない。そのため各サンプルは「前のサンプルからの経過時間」で重み付けして集計する
// (呼び出したネイティブの処理の時間は、呼び出し元の JS の関数に入る)。フレームの区切りでも
// 記録し、待機やフレームの外のネイティブの処理が JS の関数に入らないようにする。
constexpr unsigned kProfileIntervalUs = 500;

// JS の外のメモリの回収を促してから、全体を止める回収に切り替えるまで待つ時間
constexpr double kExternalGcWaitMs = 8000.0;

std::string ProfileNodeKey(const v8::CpuProfileNode* node)
{
    const char* name = node->GetFunctionNameStr();
    const char* script = node->GetScriptResourceNameStr();
    std::string key = (name && *name) ? name : "(anonymous)";
    if (script && *script) {
        std::string s(script);
        if (s.rfind("data:", 0) == 0 || s.rfind("blob:", 0) == 0) {
            // data URL / blob URL から起動した worker のスクリプト (URL 全体は長すぎるので出さない)
            s = "worker";
        } else {
            const auto slash = s.find_last_of("/\\");
            if (slash != std::string::npos) {
                s = s.substr(slash + 1);
            }
        }
        key += " (" + s + ":" + std::to_string(node->GetLineNumber())
             + ":" + std::to_string(node->GetColumnNumber()) + ")";
    }
    return key;
}

void PrintProfileTop(const char* title, const std::map<std::string, double>& hits, double total, int limit)
{
    std::vector<std::pair<std::string, double>> sorted(hits.begin(), hits.end());
    std::sort(sorted.begin(), sorted.end(),
              [](const auto& l, const auto& r) { return l.second > r.second; });
    std::cerr << "[cpuprofile]  " << title << ":" << std::endl;
    int rank = 0;
    for (const auto& [key, ms] : sorted) {
        if (ms <= 0.0 || ++rank > limit) {
            break;
        }
        char line[512];
        std::snprintf(line, sizeof(line), "  %5.1f%%  %7.1fms  %s",
            total > 0.0 ? 100.0 * ms / total : 0.0, ms, key.c_str());
        std::cerr << line << std::endl;
    }
}

// 直近 window_ms の間に採ったサンプルだけを集計して出す (時間のかかったフレームの中身だけを見るため)。
//   self      … その関数自身で使った時間
//   inclusive … その関数と、そこから呼ばれた関数で使った時間 (どの処理の配下が重いかを見る)
//   window_ms が 0 以下なら、前回の書き出しからのサンプルをすべて集計する。
void DumpAndRestartProfile(v8::CpuProfiler* profiler, v8::Isolate* isolate, const char* reason,
                           double window_ms, int self_limit = 25, int inclusive_limit = 45)
{
    v8::HandleScope hs(isolate);
    v8::CpuProfile* profile = profiler->StopProfiling(
        v8::String::NewFromUtf8Literal(isolate, "next2d"));
    if (profile) {
        const int64_t from = window_ms > 0.0
            ? profile->GetEndTime() - static_cast<int64_t>(window_ms * 1000.0)
            : profile->GetStartTime();
        // 各サンプルは、前のサンプルからの経過時間で重み付けする (サンプルの間隔がそろわない
        // 割り込み方式でも、時間で集計できるように)。区間の最初のサンプルは設定の間隔とする。
        std::map<std::string, double> self_hits;
        std::map<std::string, double> inclusive_hits;
        double total = 0.0;
        double idle = 0.0;
        unsigned count = 0;
        int64_t previous = -1;
        std::vector<std::string> seen;
        for (int i = 0; i < profile->GetSamplesCount(); ++i) {
            const int64_t timestamp = profile->GetSampleTimestamp(i);
            const double weight = previous < 0 ? kProfileIntervalUs / 1000.0
                                               : static_cast<double>(timestamp - previous) / 1000.0;
            previous = timestamp;
            if (timestamp < from) {
                continue;
            }
            const v8::CpuProfileNode* node = profile->GetSample(i);
            if (!node) {
                continue;
            }
            // フレームの間の待ち (Isolate::SetIdle) は数えない
            const char* name = node->GetFunctionNameStr();
            if (name && std::strcmp(name, "(idle)") == 0) {
                idle += weight;
                continue;
            }
            total += weight;
            ++count;
            self_hits[ProfileNodeKey(node)] += weight;
            // 再帰で同じ関数が何度も積まれていても、1 サンプルにつき 1 回だけ数える
            seen.clear();
            for (const v8::CpuProfileNode* n = node; n; n = n->GetParent()) {
                std::string key = ProfileNodeKey(n);
                if (std::find(seen.begin(), seen.end(), key) == seen.end()) {
                    inclusive_hits[key] += weight;
                    seen.push_back(std::move(key));
                }
            }
        }
        std::cerr << "[cpuprofile] " << reason << ": " << count << " samples ("
                  << static_cast<int>(total) << " ms busy, "
                  << static_cast<int>(idle) << " ms idle) in the last "
                  << static_cast<int>((profile->GetEndTime() - from) / 1000) << " ms (interval "
                  << kProfileIntervalUs << "us)" << std::endl;
        PrintProfileTop("self", self_hits, total, self_limit);
        PrintProfileTop("inclusive", inclusive_hits, total, inclusive_limit);
        profile->Delete();
    }
    profiler->StartProfiling(v8::String::NewFromUtf8Literal(isolate, "next2d"), true);
}

} // namespace

struct Next2DHost {
    HostContext host;
    std::unique_ptr<CallbackGlesContext> gles;
    std::unique_ptr<V8Runtime> runtime;
    std::unique_ptr<EventLoop> event_loop;
    std::unique_ptr<AssetLoader> assets;
    std::unique_ptr<GamepadManager> gamepad;
    std::unique_ptr<AudioEngine> audio;
    std::unique_ptr<WorkerRuntime> workers;
    v8::CpuProfiler* cpu_profiler = nullptr;   // NEXT2D_HOST_PROFILE / NEXT2D_HOST_PROFILE_PERIOD 指定時のみ
    bool profile_spikes = false;               // NEXT2D_HOST_PROFILE 指定時: 長くかかったフレームの区間を出す
    double profile_period_ms = 0.0;            // NEXT2D_HOST_PROFILE_PERIOD: 区間全体を出す間隔 (0 = 出さない)
    // 区間全体の集計を始めた時刻 (0 = まだ始めていない) と、その間のフレームの数・時間
    // (タスク / メインの rAF / レンダラ)
    double profile_period_started = 0.0;
    int profile_frames = 0;
    double profile_tasks_ms = 0.0;
    double profile_js_ms = 0.0;
    double profile_worker_ms = 0.0;
    // NEXT2D_HOST_PROFILE_SAMPLER=interrupt: 割り込みでサンプルを取るスレッドと、その状態
    std::thread profile_sampler;
    std::atomic<bool> profile_sampler_stop{false};
    std::atomic<bool> profile_busy{false};        // フレームの処理中 (待機中は割り込みを頼まない)
    std::atomic<bool> profile_requested{false};   // 頼んだ割り込みがまだ受け付けられていない
    bool running = true;

    // 負荷の状態 (next2d_host_set_load_callback)。起動直後は負荷が高い状態から始める。
    bool loading = true;
    int quiet_frames = 0;
    void (*load_callback)(int32_t loading, void* user) = nullptr;
    void* load_callback_user = nullptr;

    // JS の外に確保されたメモリ (ArrayBuffer の中身) が、前回の回収からこの量だけ増えたら、
    // 不要になった分の回収を V8 に促す (0 = 促さない。環境変数 NEXT2D_HOST_EXTERNAL_GC_MB)。
    // V8 は JS のヒープの大きさを主な目安に回収の時期を決めるので、ヒープは小さいまま大きな
    // バッファを抱えるアプリ (画像の画素を大量に持つなど) では、使い終えたバッファが長く残る。
    // メモリの少ない環境では、その間に次の確保が重なって足りなくなる。
    //
    // 促し方は 2 段階。まず、フレームを止めずに少しずつ進む回収を始めさせる。読み込みの途中
    // のように、増えた分がすべて使用中のときは回収しても何も減らないので、ここで全体を止める
    // 回収を行うと、止まるだけで得るものが無い。始めさせた回収が一定時間たっても終わらない
    // ときだけ、全体を止める回収を行う。V8 が自分の判断で全体の回収を終えたときも、そこを
    // 新しい基準にする (直後に重ねて促さない)。
    size_t external_gc_threshold = 0;
    size_t external_gc_baseline = 0;
    int external_gc_frames = 0;
    // 全体の回収が終わった回数 (V8 の回収終了の通知で増える) と、最後に確かめたときの値
    int external_gc_full_count = 0;
    int external_gc_full_seen = 0;
    // 少しずつ進む回収を始めさせて、終わるのを待っているか。始めさせた時刻と、そのときの量
    bool external_gc_pending = false;
    double external_gc_requested_at = 0.0;
    size_t external_gc_requested_size = 0;

    // レンダラ (worker) を専用スレッドで動かしているか (next2d_host_set_render_thread)
    bool render_thread = false;
    // レンダラのスレッドが 1 回の描画にかかった時間の最大値 (HostContext::worker_turn_ms)
    std::atomic<int> worker_turn_ms{0};
    // レンダラのスレッドが描画を始めた時刻 (HostContext::worker_turn_started_ms)
    std::atomic<long long> worker_turn_started_ms{0};

    // window(global) / document / 主要 canvas へイベントを配送する (main.cpp と同じ規則)。
    void FireEvent(const char* type,
                   const std::function<void(v8::Isolate*, v8::Local<v8::Object>)>& fill)
    {
        v8::Isolate* isolate = runtime->isolate();
        v8::Isolate::Scope isolate_scope(isolate);
        v8::HandleScope hs(isolate);
        v8::Local<v8::Context> ctx = runtime->context();
        v8::Context::Scope cs(ctx);

        v8::Local<v8::Object> event = v8::Object::New(isolate);
        event->Set(ctx, v8::String::NewFromUtf8(isolate, "type").ToLocalChecked(),
                   v8::String::NewFromUtf8(isolate, type).ToLocalChecked()).Check();
        auto noop = [](const v8::FunctionCallbackInfo<v8::Value>&) {};
        event->Set(ctx, v8::String::NewFromUtf8(isolate, "preventDefault").ToLocalChecked(),
                   v8::Function::New(ctx, noop).ToLocalChecked()).Check();
        event->Set(ctx, v8::String::NewFromUtf8(isolate, "stopPropagation").ToLocalChecked(),
                   v8::Function::New(ctx, noop).ToLocalChecked()).Check();
        fill(isolate, event);

        v8::Local<v8::Object> global = ctx->Global();
        DispatchEvent(isolate, global, event);
        v8::Local<v8::Value> doc;
        if (global->Get(ctx, v8::String::NewFromUtf8(isolate, "document").ToLocalChecked()).ToLocal(&doc) &&
            doc->IsObject()) {
            DispatchEvent(isolate, doc.As<v8::Object>(), event);
        }
        if (!host.main_canvas.IsEmpty()) {
            DispatchEvent(isolate, host.main_canvas.Get(isolate), event);
        }
    }
};

namespace {

void SetNum(v8::Isolate* iso, v8::Local<v8::Object> o, const char* k, double v)
{
    o->Set(iso->GetCurrentContext(), v8::String::NewFromUtf8(iso, k).ToLocalChecked(),
           v8::Number::New(iso, v)).Check();
}

void SetBool(v8::Isolate* iso, v8::Local<v8::Object> o, const char* k, bool v)
{
    o->Set(iso->GetCurrentContext(), v8::String::NewFromUtf8(iso, k).ToLocalChecked(),
           v8::Boolean::New(iso, v)).Check();
}

void SetStr(v8::Isolate* iso, v8::Local<v8::Object> o, const char* k, const char* v)
{
    o->Set(iso->GetCurrentContext(), v8::String::NewFromUtf8(iso, k).ToLocalChecked(),
           v8::String::NewFromUtf8(iso, v).ToLocalChecked()).Check();
}

void DestroyHost(Next2DHost* h)
{
    if (h->profile_sampler.joinable()) {
        h->profile_sampler_stop = true;
        h->profile_sampler.join();
    }
    if (h->cpu_profiler) {
        h->cpu_profiler->Dispose();
        h->cpu_profiler = nullptr;
    }
    // v8::Global を保持するものは Isolate 破棄前に明示解放する。
    // worker を先に止める: 専用スレッドの worker は、自分の isolate に属するものを自分のスレッドで
    // 手放してから終わる (レンダラのスレッドは GL のコンテキストも手放す)。
    if (h->workers) {
        h->workers->Shutdown();
    }
    decodequeue::Shutdown();
    if (h->event_loop) {
        h->event_loop->Shutdown();
    }
    ShutdownAudioEvents();
    ShutdownWebSocket();
    ShutdownNativeBridge();
    h->host.main_canvas.Reset();
    if (h->runtime) {
        h->runtime->Dispose();
    }
    delete h;
}

} // namespace

extern "C" {

Next2DHost* next2d_host_create(const Next2DHostConfig* config)
{
    if (!config || config->api_version != NEXT2D_HOST_CORE_API_VERSION) {
        std::cerr << "[HostCore] api_version mismatch" << std::endl;
        return nullptr;
    }
    if (!config->gl_get_proc_address || !config->gl_swap_buffers ||
        !config->assets_dir || !config->host_script_dir ||
        config->width <= 0 || config->height <= 0) {
        std::cerr << "[HostCore] invalid config" << std::endl;
        return nullptr;
    }

    // GL 関数テーブルを埋める (コンテキストは埋め込み側が current にしてある前提)。
    const char* first_missing = nullptr;
    const int missing = glapi::Load(config->gl_get_proc_address, config->user, &first_missing);
    if (missing != 0) {
        std::cerr << "[HostCore] " << missing << " GL function(s) unresolved, first: "
                  << (first_missing ? first_missing : "?") << std::endl;
        return nullptr;
    }

    const fs::path assets_app = fs::u8path(config->assets_dir);
    const fs::path bootstrap_js = fs::u8path(config->host_script_dir) / "bootstrap.js";

    if (config->fonts_dir) {
        RegisterFontsFrom(fs::u8path(config->fonts_dir));
    }
    // 資材内のフォント (assets/app 直下と fonts/)
    RegisterFontsFrom(assets_app);
    RegisterFontsFrom(assets_app / "fonts");

    auto* h = new Next2DHost();
    // ビューポート (innerWidth / innerHeight、CSS ピクセル) はフレームバッファのピクセル数を
    // devicePixelRatio で割った値。ブラウザと同じ関係で、アプリは CSS ピクセルで配置を決め、
    // 描画バッファだけを devicePixelRatio 倍の解像度で持つ。
    const double dpr = config->device_pixel_ratio > 0.0 ? config->device_pixel_ratio : 1.0;
    h->host.device_pixel_ratio = dpr;
    h->host.viewport_width = std::max(1, static_cast<int>(std::lround(config->width / dpr)));
    h->host.viewport_height = std::max(1, static_cast<int>(std::lround(config->height / dpr)));
    h->host.backend = GraphicsBackend::WebGL2;
    if (config->storage_dir) {
        h->host.storage_dir = config->storage_dir;
    }
    h->host.storage_saved = config->storage_saved;
    h->host.storage_saved_user = config->user;
    // レンダラを専用スレッドで動かす構成 (next2d_host_set_render_thread)。
    // 環境変数 NEXT2D_HOST_NO_RENDER_THREAD を設定すると使わない (比較と切り分けのため)。
    h->render_thread = g_render_make_current && g_render_release_current
        && std::getenv("NEXT2D_HOST_NO_RENDER_THREAD") == nullptr;
    h->host.threaded_workers = h->render_thread;
    h->host.worker_turn_ms = &h->worker_turn_ms;
    h->host.worker_turn_started_ms = &h->worker_turn_started_ms;
    h->gles = std::make_unique<CallbackGlesContext>(*config, h->render_thread);
    h->host.gles = h->gles.get();
    if (h->render_thread) {
        // GL の関数は解決し終えた。以後メインのスレッドは GL を呼ばないので、コンテキストを
        // 手放す。レンダラのスレッドが、WebGL2 のコンテキストを作るときに自分のものにする。
        g_render_release_current(g_render_user);
        std::cerr << "[HostCore] render thread: on" << std::endl;
    }

    if (!g_process_initialized) {
        if (h->render_thread) {
            // isolate を複数持つ構成では、GC を補助スレッドで並列・並行に行う機能をすべて止める。
            // 有効のままだと、GC の管理情報 (WeakMap の書き込み記録) が壊れて、若い世代の GC の
            // 途中で異常終了することがある。若い世代の GC の並列化 (parallel scavenge) だけを止めると
            // 頻度は下がるが、WeakMap を多く使うアプリではまだ再現した (PC 環境で 13 回に 3 回。
            // すべて止めると 20 回で 0 回)。GC の停止時間は補助スレッドのぶん延びうる。
            v8::V8::SetFlagsFromString("--single-threaded-gc");
        }
        V8Runtime::InitializeProcess(nullptr);
        g_process_initialized = true;
    }
    h->runtime = std::make_unique<V8Runtime>();
    if (!h->runtime->Initialize(&h->host)) {
        std::cerr << "[HostCore] V8 init failed" << std::endl;
        DestroyHost(h);
        return nullptr;
    }

    h->event_loop = std::make_unique<EventLoop>(h->runtime->isolate());
    h->assets = std::make_unique<AssetLoader>(assets_app.string());
    h->gamepad = std::make_unique<GamepadManager>();
    h->audio = std::make_unique<AudioEngine>();
    h->workers = std::make_unique<WorkerRuntime>(h->runtime->isolate(), &h->host);

    h->host.event_loop = h->event_loop.get();
    h->host.assets = h->assets.get();
    h->host.gamepad = h->gamepad.get();
    h->host.audio = h->audio.get();
    h->host.workers = h->workers.get();

    h->gamepad->Initialize();
    if (!h->audio->Initialize()) {
        std::cerr << "[HostCore] warning: audio initialization failed" << std::endl;
    }

    {
        v8::Isolate::Scope iso_scope(h->runtime->isolate());
        v8::HandleScope hs(h->runtime->isolate());
        v8::Local<v8::Context> ctx = h->runtime->context();
        v8::Context::Scope cs(ctx);
        ctx->SetAlignedPointerInEmbedderData(kEventLoopEmbedderSlot, h->event_loop.get());
        InstallWorker(h->runtime->isolate(), ctx->Global(), &h->host);
    }

    // JS の外に確保されたメモリの回収を促すしきい値 (MiB)。メモリの少ない環境が設定する
    if (const char* value = std::getenv("NEXT2D_HOST_EXTERNAL_GC_MB")) {
        const int mb = std::atoi(value);
        if (mb > 0) {
            h->external_gc_threshold = static_cast<size_t>(mb) * 1024 * 1024;
            // 全体の回収が終わるたびに数える (通知の中では数えるだけ。V8 を呼び返さない)
            h->runtime->isolate()->AddGCEpilogueCallback(
                [](v8::Isolate*, v8::GCType, v8::GCCallbackFlags, void* data) {
                    ++static_cast<Next2DHost*>(data)->external_gc_full_count;
                },
                h, v8::kGCTypeMarkSweepCompact);
        }
    }

    h->profile_spikes = std::getenv("NEXT2D_HOST_PROFILE") != nullptr;
    if (const char* value = std::getenv("NEXT2D_HOST_PROFILE_PERIOD")) {
        const double seconds = std::atof(value);
        h->profile_period_ms = seconds > 0.0 ? seconds * 1000.0 : 0.0;
    }
    if (h->profile_spikes || h->profile_period_ms > 0.0) {
        v8::Isolate::Scope iso_scope(h->runtime->isolate());
        v8::HandleScope hs(h->runtime->isolate());
        h->cpu_profiler = v8::CpuProfiler::New(h->runtime->isolate());
        h->cpu_profiler->SetSamplingInterval(kProfileIntervalUs);
        h->cpu_profiler->StartProfiling(
            v8::String::NewFromUtf8Literal(h->runtime->isolate(), "next2d"), true);
        const char* sampler = std::getenv("NEXT2D_HOST_PROFILE_SAMPLER");
        if (sampler && std::strcmp(sampler, "interrupt") == 0) {
            h->profile_sampler = std::thread([h] {
                v8::Isolate* isolate = h->runtime->isolate();
                while (!h->profile_sampler_stop.load()) {
                    std::this_thread::sleep_for(std::chrono::microseconds(kProfileIntervalUs));
                    if (!h->profile_busy.load() || h->profile_requested.exchange(true)) {
                        continue;
                    }
                    isolate->RequestInterrupt([](v8::Isolate* isolate, void* data) {
                        static_cast<Next2DHost*>(data)->profile_requested = false;
                        v8::CpuProfiler::CollectSample(isolate);
                    }, h);
                }
            });
        }
        std::cerr << "[cpuprofile] profiling started" << (h->profile_sampler.joinable() ? " (interrupt sampler)" : "")
                  << std::endl;
    }

    const std::string boot = ReadFile(bootstrap_js);
    if (boot.empty()) {
        std::cerr << "[HostCore] bootstrap.js not found: " << bootstrap_js.string() << std::endl;
    } else if (!integrity::Verify("js/bootstrap.js", boot)) {
        // 書き換えられたホストスクリプトでは起動しない
        DestroyHost(h);
        return nullptr;
    } else if (!h->runtime->RunScript(boot, "js/bootstrap.js")) {
        std::cerr << "[HostCore] bootstrap.js execution failed" << std::endl;
    }

    auto entry = h->assets->ResolveEntryModule();
    if (!entry) {
        std::cerr << "[HostCore] application entry module not found under "
                  << assets_app.string() << std::endl;
        DestroyHost(h);
        return nullptr;
    }
    if (!h->runtime->RunModule("", *entry)) {
        std::cerr << "[HostCore] application module execution failed" << std::endl;
    }
    return h;
}

int32_t next2d_host_frame(Next2DHost* h)
{
    if (!h || !h->running) {
        return 0;
    }
    V8Runtime& runtime = *h->runtime;
    EventLoop& event_loop = *h->event_loop;

    const double now = event_loop.Now();
    {
        v8::Isolate::Scope isolate_scope(runtime.isolate());
        v8::HandleScope handle_scope(runtime.isolate());
        v8::Local<v8::Context> ctx = runtime.context();
        v8::Context::Scope context_scope(ctx);

        // 割り込みでサンプルを取るときは、フレームの区切りでも記録する。そうしないと、待機や
        // JS の外のネイティブの処理の時間が、次に割り込んだ JS の関数に入ってしまう。
        // (待機の状態のまま記録したものは "(idle)" になり、内訳に入らない)
        const bool mark = h->profile_sampler.joinable();
        const auto mark_profile = [&] {
            if (mark) {
                v8::CpuProfiler::CollectSample(runtime.isolate());
            }
        };
        mark_profile();
        if (h->cpu_profiler) {
            runtime.isolate()->SetIdle(false);
            h->profile_busy = true;
        }

        // 作り直せるデータ (シェーダのリンク結果など) を保存先へ書いたら、埋め込み側へ知らせる
        // (書いた内容を確定する操作が必要な保存先のため)。名前は "cache"。
        if (hostcache::TakeWritten() && h->host.storage_saved) {
            h->host.storage_saved("cache", h->host.storage_saved_user);
        }

        h->gamepad->Poll(now);
        PumpAudioEvents(runtime.isolate());
        PumpWebSocketEvents(runtime.isolate());
        PumpNativeBridge(runtime.isolate());
        decodequeue::Pump();

        // レンダラが別のスレッドで動いているときは、その返事 (描画の完了など) をフレームの最初に
        // 受け取る。メインは返事を受けてから次の描画を送るので、rAF より後で受け取ると、
        // レンダラが間に合っていても 1 フレームおきにしか描画を送れない。
        if (h->render_thread) {
            h->workers->Pump(now);
            runtime.PumpMicrotasks();
        }

        mark_profile();
        event_loop.PumpTimers();
        runtime.PumpMicrotasks();
        const double t_tasks = event_loop.Now();
        mark_profile();

        event_loop.RunAnimationFrame(now);
        runtime.PumpMicrotasks();
        const double t_js = event_loop.Now();
        mark_profile();

        // レンダラ worker がここで WebGL2 コマンドを発行する
        // (専用スレッドの構成では、worker からのメッセージを受け取るだけ)
        h->workers->Pump(now);
        const double t_worker = event_loop.Now();
        mark_profile();

        runtime.PumpPlatformTasks();

        // JS の外に確保されたメモリが増え続けていたら、不要になった分の回収を促す
        // (毎フレーム調べるほどのものではないので、30 フレームに 1 回)
        if (h->external_gc_threshold != 0 && ++h->external_gc_frames >= 30) {
            h->external_gc_frames = 0;
            v8::HeapStatistics heap;
            runtime.isolate()->GetHeapStatistics(&heap);
            const size_t external = heap.external_memory();
            const bool perf = std::getenv("NEXT2D_HOST_PERF") != nullptr;
            if (h->external_gc_full_count != h->external_gc_full_seen) {
                // 全体の回収が終わった (促したもの・V8 が自分で行ったもののどちらでも)
                h->external_gc_full_seen = h->external_gc_full_count;
                if (h->external_gc_pending && perf) {
                    std::cerr << "[HostCore] external memory " << h->external_gc_requested_size / (1024 * 1024)
                              << " MiB -> " << external / (1024 * 1024) << " MiB (collected in the background, "
                              << static_cast<int>(event_loop.Now() - h->external_gc_requested_at) << " ms)"
                              << std::endl;
                }
                h->external_gc_pending = false;
                h->external_gc_baseline = external;
            } else if (external < h->external_gc_baseline) {
                // 回収の後から、遅れて解放された分
                h->external_gc_baseline = external;
            } else if (h->external_gc_pending) {
                if (event_loop.Now() - h->external_gc_requested_at >= kExternalGcWaitMs) {
                    // 始めさせた回収が終わらない。全体を止めて回収する
                    const double gc_started = event_loop.Now();
                    runtime.isolate()->LowMemoryNotification();
                    runtime.isolate()->GetHeapStatistics(&heap);
                    h->external_gc_full_seen = h->external_gc_full_count;
                    h->external_gc_pending = false;
                    h->external_gc_baseline = heap.external_memory();
                    if (perf) {
                        std::cerr << "[HostCore] external memory " << external / (1024 * 1024) << " MiB -> "
                                  << h->external_gc_baseline / (1024 * 1024) << " MiB (collected in "
                                  << static_cast<int>(event_loop.Now() - gc_started) << " ms)" << std::endl;
                    }
                }
            } else if (external - h->external_gc_baseline >= h->external_gc_threshold) {
                // フレームを止めずに少しずつ進む回収を始めさせる (続きは PumpPlatformTasks が進める)
                runtime.isolate()->MemoryPressureNotification(v8::MemoryPressureLevel::kModerate);
                h->external_gc_pending = true;
                h->external_gc_requested_at = event_loop.Now();
                h->external_gc_requested_size = external;
            }
        }

        // プロファイル中: メインの JS が長くかかったフレームを含む区間を書き出して仕切り直す
        // (タイマー側やレンダラ側が長くかかったフレームも対象。しきい値は NEXT2D_HOST_PROFILE に
        //  ミリ秒で指定でき、数値でなければ 300)
        static const double profile_threshold = [] {
            const char* value = std::getenv("NEXT2D_HOST_PROFILE");
            const double ms = value ? std::atof(value) : 0.0;
            return ms > 0.0 ? ms : 300.0;
        }();
        const double longest = std::max({ t_tasks - now, t_js - t_tasks, t_worker - t_js });
        if (h->cpu_profiler && h->profile_spikes && longest > profile_threshold) {
            char reason[96];
            std::snprintf(reason, sizeof(reason), "spike (tasks %.0f ms, js %.0f ms, worker %.0f ms)",
                          t_tasks - now, t_js - t_tasks, t_worker - t_js);
            DumpAndRestartProfile(h->cpu_profiler, runtime.isolate(), reason, t_worker - now + 1.0);
            // 書き出すと記録が仕切り直されるので、区間全体の集計もここから数え直す
            h->profile_period_started = 0.0;
        } else if (h->cpu_profiler && h->profile_period_ms > 0.0) {
            // 区間全体の内訳: 指定の間隔ごとに、その間の全サンプルと、フレームの時間の平均を出す
            if (h->profile_period_started == 0.0) {
                h->profile_period_started = now;
                h->profile_frames = 0;
                h->profile_tasks_ms = 0.0;
                h->profile_js_ms = 0.0;
                h->profile_worker_ms = 0.0;
            }
            ++h->profile_frames;
            h->profile_tasks_ms += t_tasks - now;
            h->profile_js_ms += t_js - t_tasks;
            h->profile_worker_ms += t_worker - t_js;
            if (t_worker - h->profile_period_started >= h->profile_period_ms) {
                const double frames = static_cast<double>(h->profile_frames);
                char reason[160];
                std::snprintf(reason, sizeof(reason),
                              "period (%d frames, avg tasks %.1f ms, js %.1f ms, worker %.1f ms)",
                              h->profile_frames, h->profile_tasks_ms / frames, h->profile_js_ms / frames,
                              h->profile_worker_ms / frames);
                DumpAndRestartProfile(h->cpu_profiler, runtime.isolate(), reason, 0.0, 40, 80);
                h->profile_period_started = 0.0;
            }
        }

        // 環境変数 NEXT2D_HOST_PERF を設定すると、時間のかかったフレームの内訳を出す
        // (tasks = タイマー/デコード完了/マイクロタスク、js = メインの rAF、worker = レンダラ)。
        static const bool perf = std::getenv("NEXT2D_HOST_PERF") != nullptr;
        if (perf) {
            // worker の時間のうち、WebGL2 のメソッド (GL の呼び出し) にかかった分。残りはレンダラの JS
            // (専用スレッドの構成では、レンダラのスレッドが自分で内訳を出す)
            const std::string gl = h->render_thread ? std::string("render thread") : TakeWebGL2PerfSummary();
            if (t_worker - now > 50.0) {
                std::cerr << "[HostCore] slow frame: tasks " << static_cast<int>(t_tasks - now)
                          << " ms, js " << static_cast<int>(t_js - t_tasks)
                          << " ms, worker " << static_cast<int>(t_worker - t_js) << " ms (" << gl << ")"
                          << std::endl;
            }

            // 2 秒ごとに、フレームの開始時刻 (rAF に渡す時刻) の間隔を出す。
            // アプリ側は「前回の進行から 16 ms を超えたら 1 コマ進める」という作りが多いので、間隔が
            // 揃っていない (短い間隔と長い間隔が交互に来る) と、フレームの数は足りていてもコマが抜ける。
            // ticks は、その規則 (16 ms を超えたら進め、余りを次へ持ち越す) で進むコマの数。
            static double stat_started = now;
            static double previous = now;
            static double tick_start = now;
            static int frames = 0;
            static int ticks = 0;
            static int shorter = 0;
            static int longer = 0;
            static double min_ms = 1e9;
            static double max_ms = 0.0;
            const double interval = now - previous;
            previous = now;
            ++frames;
            min_ms = std::min(min_ms, interval);
            max_ms = std::max(max_ms, interval);
            if (interval < 14.0) {
                ++shorter;
            } else if (interval > 19.5) {
                ++longer;
            }
            const double since_tick = now - tick_start;
            if (since_tick > 16.0) {
                tick_start = now - std::fmod(since_tick, 16.0);
                ++ticks;
            }
            if (now - stat_started >= 2000.0) {
                char line[200];
                std::snprintf(line, sizeof(line),
                    "[HostCore] %d frames / 2 s: interval min %.1f ms, max %.1f ms, under 14 ms: %d, "
                    "over 19.5 ms: %d; ticks %d",
                    frames, min_ms, max_ms, shorter, longer, ticks);
                std::cerr << line << std::endl;
                stat_started = now;
                frames = 0;
                ticks = 0;
                shorter = 0;
                longer = 0;
                min_ms = 1e9;
                max_ms = 0.0;
            }
        }

        // 負荷の状態を埋め込み側へ知らせる (next2d_host_set_load_callback)。
        // 区間は、画面の資材 (画像) の読み込みが始まったときに入る。読み込みの開始は画面の切り替えの
        // 前触れなので、その後に来る重いフレーム (画面の組み立て、初回の描画) も同じ区間に入る。
        // 区間の中では、重いフレームが出ている間は延長し、軽いフレームが続いたら抜ける。
        // 重いフレームだけでは区間に入らない (通常の進行中に、性能の切り替えを繰り返さないため)。
        const bool scene_loading = decodequeue::SceneLoads() > 0;
        // レンダラが別のスレッドのときは、そちらの 1 回の描画にかかった時間も見る
        // (終わった描画の時間と、いま進行中の描画が始まってからの時間の長い方)
        double render_ms = 0.0;
        if (h->render_thread) {
            render_ms = h->worker_turn_ms.exchange(0);
            const long long started = h->worker_turn_started_ms.load();
            if (started != 0) {
                const long long current = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                render_ms = std::max(render_ms, static_cast<double>(current - started));
            }
        }
        const bool heavy_frame = std::max(t_worker - now, render_ms) > kHeavyFrameMs;
        if (scene_loading || (h->loading && heavy_frame)) {
            h->quiet_frames = 0;
        } else if (h->quiet_frames < kQuietFramesToSettle) {
            ++h->quiet_frames;
        }
        const bool loading = h->quiet_frames < kQuietFramesToSettle;
        if (loading != h->loading) {
            h->loading = loading;
            if (h->load_callback) {
                h->load_callback(loading ? 1 : 0, h->load_callback_user);
            }
        }
    }

    // デフォルトフレームバッファへ描いたフレームだけ提示する
    // (描いていないフレームで swap すると未定義内容が提示される)。
    // (専用スレッドの構成では、レンダラのスレッドが描いた直後に提示する)
    if (!h->render_thread && h->gles->needs_present) {
        CaptureWebGL2Frame(h->gles.get());
        h->gles->SwapBuffers();
    }

    // フレームペーシング: ブラウザの rAF 同様 ~60Hz に揃える
    // (提示しないフレームや VSync 無しの環境で空回りしないように)。
    // 環境変数 NEXT2D_HOST_NO_PACING を設定すると、ここでは待たない。埋め込み側が画面の更新
    // (垂直同期) に合わせて next2d_host_frame を呼ぶ場合に使う。ここでの待ちは画面の更新とは
    // 無関係な一定間隔なので、垂直同期のある環境で併用すると、フレームの間隔が画面の更新と
    // 少しずつずれて、動きが周期的に引っかかって見える。
    static const bool pacing = std::getenv("NEXT2D_HOST_NO_PACING") == nullptr;
    const double frame_ms = event_loop.Now() - now;
    // ここから次のフレームまでは待機 (プロファイルで内訳に入れない)
    if (h->cpu_profiler) {
        if (h->profile_sampler.joinable()) {
            v8::Isolate::Scope isolate_scope(runtime.isolate());
            v8::CpuProfiler::CollectSample(runtime.isolate());
        }
        h->profile_busy = false;
        runtime.isolate()->SetIdle(true);
    }
    if (pacing && frame_ms < 15.0) {
        std::this_thread::sleep_for(
            std::chrono::microseconds(static_cast<long long>((15.0 - frame_ms) * 1000.0)));
    }
    return h->running ? 1 : 0;
}

void next2d_host_pointer_event(Next2DHost* h, int32_t kind, double x, double y,
                               int32_t button, int32_t pointer_id, const char* pointer_type)
{
    if (!h) {
        return;
    }
    const char* type = kind == NEXT2D_POINTER_DOWN ? "pointerdown"
                     : kind == NEXT2D_POINTER_UP   ? "pointerup" : "pointermove";
    const std::string ptype = pointer_type ? pointer_type : "mouse";
    // 入力はフレームバッファのピクセル座標で受け取り、DOM イベントの CSS ピクセルへ直す
    x /= h->host.device_pixel_ratio;
    y /= h->host.device_pixel_ratio;
    h->FireEvent(type, [=](v8::Isolate* iso, v8::Local<v8::Object> e) {
        SetNum(iso, e, "clientX", x); SetNum(iso, e, "clientY", y);
        SetNum(iso, e, "offsetX", x); SetNum(iso, e, "offsetY", y);
        SetNum(iso, e, "pageX", x);   SetNum(iso, e, "pageY", y);
        SetNum(iso, e, "button", button);
        SetNum(iso, e, "pointerId", pointer_id);
        SetStr(iso, e, "pointerType", ptype.c_str());
    });
}

void next2d_host_key_event(Next2DHost* h, int32_t down, int32_t key_code,
                           const char* key, int32_t repeat)
{
    if (!h) {
        return;
    }
    const std::string k = key ? key : "";
    h->FireEvent(down ? "keydown" : "keyup", [=](v8::Isolate* iso, v8::Local<v8::Object> e) {
        SetNum(iso, e, "keyCode", key_code);
        SetNum(iso, e, "which", key_code);
        SetBool(iso, e, "repeat", repeat != 0);
        SetBool(iso, e, "shiftKey", false);
        SetBool(iso, e, "ctrlKey", false);
        SetBool(iso, e, "altKey", false);
        SetStr(iso, e, "key", k.c_str());
    });
}

void next2d_host_set_gamepad(Next2DHost* h, int32_t index, const Next2DGamepadState* state)
{
    if (!h || !state) {
        return;
    }
    GamepadSnapshot snap;
    snap.connected = state->connected != 0;
    snap.timestamp = h->event_loop->Now();
    for (int i = 0; i < 4; ++i) {
        snap.axes[i] = state->axes[i];
    }
    for (int i = 0; i < 17; ++i) {
        snap.buttons[i] = state->buttons[i];
        snap.pressed[i] = state->buttons[i] > 0.5f;
    }
    h->gamepad->SetSnapshot(index, snap);
}

void next2d_host_set_gamepad_id(Next2DHost* h, const char* id)
{
    if (!h || !h->gamepad) {
        return;
    }
    h->gamepad->SetId(id);
}

void next2d_host_resize(Next2DHost* h, int32_t width, int32_t height)
{
    if (!h || width <= 0 || height <= 0) {
        return;
    }
    const double dpr = h->host.device_pixel_ratio;
    const int vw = std::max(1, static_cast<int>(std::lround(width / dpr)));
    const int vh = std::max(1, static_cast<int>(std::lround(height / dpr)));
    h->gles->Resize(width, height);
    if (vw == h->host.viewport_width && vh == h->host.viewport_height) {
        return;
    }
    h->host.viewport_width = vw;
    h->host.viewport_height = vh;

    // ブラウザのウィンドウサイズ変更と同じ: innerWidth などを更新して resize を配送する。
    // アプリ (player) は resize を受けて、新しいサイズで描画バッファを作り直す。
    {
        v8::Isolate* isolate = h->runtime->isolate();
        v8::Isolate::Scope isolate_scope(isolate);
        v8::HandleScope hs(isolate);
        v8::Local<v8::Context> ctx = h->runtime->context();
        v8::Context::Scope cs(ctx);
        v8::Local<v8::Object> global = ctx->Global();
        SetNum(isolate, global, "innerWidth", vw);
        SetNum(isolate, global, "innerHeight", vh);
        v8::Local<v8::Value> screen;
        if (global->Get(ctx, v8::String::NewFromUtf8Literal(isolate, "screen")).ToLocal(&screen) &&
            screen->IsObject()) {
            SetNum(isolate, screen.As<v8::Object>(), "width", vw);
            SetNum(isolate, screen.As<v8::Object>(), "height", vh);
        }
        if (!h->host.main_canvas.IsEmpty()) {
            v8::Local<v8::Object> canvas = h->host.main_canvas.Get(isolate);
            SetNum(isolate, canvas, "clientWidth", vw);
            SetNum(isolate, canvas, "clientHeight", vh);
        }
    }
    h->FireEvent("resize", [](v8::Isolate*, v8::Local<v8::Object>) {});
}

int32_t next2d_host_render_audio(Next2DHost* h, float* out, int32_t frames,
                                 int32_t channels, int32_t sample_rate)
{
    if (!h || !h->audio) {
        return 0;
    }
    return h->audio->Render(out, frames, channels, sample_rate) ? 1 : 0;
}

int32_t next2d_host_register_font(const char* name, const uint8_t* data, size_t size)
{
    if (!name || !data || size == 0) {
        return 0;
    }
    return stbtext::RegisterFont(name, std::vector<uint8_t>(data, data + size)) ? 1 : 0;
}

void next2d_host_set_load_callback(Next2DHost* h, void (*callback)(int32_t loading, void* user), void* user)
{
    if (!h) {
        return;
    }
    h->load_callback = callback;
    h->load_callback_user = user;
    if (callback) {
        callback(h->loading ? 1 : 0, user);   // 現在の状態を最初に知らせる
    }
}

void next2d_host_set_render_thread(int32_t (*make_current)(void* user),
                                   void (*release_current)(void* user), void* user)
{
    g_render_make_current = make_current;
    g_render_release_current = release_current;
    g_render_user = user;
}

void next2d_host_set_cache_dir(const char* directory)
{
    hostcache::SetDirectory(directory ? directory : "");
}

void next2d_host_set_language(const char* language)
{
    SetNavigatorLanguage(language ? language : "");
}

void next2d_host_set_asset_integrity(const char* manifest)
{
    integrity::SetManifest(manifest);
}

void next2d_host_destroy(Next2DHost* h)
{
    if (!h) {
        return;
    }
    DestroyHost(h);
    // V8 はプロセスで 1 度しか初期化できないため、ShutdownProcess は呼ばない
    // (コアを作り直す埋め込み側のために初期化済みのまま残す)。
}

} // extern "C"
