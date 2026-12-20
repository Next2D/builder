#include "V8Runtime.h"

#include "V8Util.h"
#include "CodeCache.h"
#include "HostContext.h"
#include "AssetLoader.h"
#include "EmbeddedAssets.h"
#include "platform/AssetIntegrity.h"
#include "bindings/Bindings.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;

namespace next2d {

std::unique_ptr<v8::Platform> V8Runtime::platform_;

// isolate data slot 1: V8Runtime* (ESM resolve コールバックから参照)
constexpr uint32_t kRuntimeSlot = 1;

namespace {

std::string ReadTextFile(const std::string& path)
{
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        return {};
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

// 未処理の Promise 拒否を stderr へ報告する (メインと worker の isolate で共通)。
void ReportPromiseReject(v8::PromiseRejectMessage message)
{
    if (message.GetEvent() != v8::kPromiseRejectWithNoHandler) {
        return;   // 後からハンドラが付く分などは報告しない
    }
    v8::Isolate* isolate = v8::Isolate::GetCurrent();
    v8::HandleScope hs(isolate);
    v8::Local<v8::Value> value = message.GetValue();
    std::string text = "(no value)";
    std::string stack;
    if (!value.IsEmpty()) {
        text = v8util::ToStdString(isolate, value);
        v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
        if (!ctx.IsEmpty() && value->IsObject()) {
            v8::Local<v8::Value> s;
            if (value.As<v8::Object>()
                    ->Get(ctx, v8util::Str(isolate, "stack")).ToLocal(&s) &&
                s->IsString()) {
                stack = v8util::ToStdString(isolate, s);
            }
        }
    }
    std::cerr << "[V8] Unhandled promise rejection: " << text << std::endl;
    if (!stack.empty() && stack != text) {
        std::cerr << stack << std::endl;
    }
}

// young generation の大きさ (V8Runtime::Initialize の説明を参照)
constexpr size_t kYoungGenerationBytes = 64 * 1024 * 1024;

// old generation の上限の初期値 (V8Runtime::InitializeProcess の説明を参照)
constexpr const char* kInitialOldSpaceFlag = "--initial-old-space-size=256";

// 1 フレームの中で V8 のフォアグラウンドタスクに使う時間の目安 (V8Runtime::PumpPlatformTasks)
constexpr double kPlatformTaskBudgetMs = 3.0;

} // namespace

v8::ArrayBuffer::Allocator* V8Runtime::SharedArrayBufferAllocator()
{
    // 破棄しない。ArrayBuffer の実体 (BackingStore) は postMessage の transfer で isolate を
    // またいで移り、確保した isolate より長く生きることがある。解放のときに確保元の allocator が
    // 要るので、プロセスで 1 つだけ作って最後まで残す (既定の allocator は状態を持たない)。
    static v8::ArrayBuffer::Allocator* allocator = v8::ArrayBuffer::Allocator::NewDefaultAllocator();
    return allocator;
}

v8::Isolate* V8Runtime::NewWorkerIsolate(HostContext* host)
{
    v8::Isolate::CreateParams params;
    params.array_buffer_allocator = SharedArrayBufferAllocator();
    params.constraints.set_max_young_generation_size_in_bytes(kYoungGenerationBytes);
    v8::Isolate* isolate = v8::Isolate::New(params);
    isolate->SetData(kHostContextSlot, host);
    isolate->SetData(kRuntimeSlot, nullptr);
    isolate->SetMicrotasksPolicy(v8::MicrotasksPolicy::kExplicit);
    isolate->SetPromiseRejectCallback(ReportPromiseReject);
    return isolate;
}

void V8Runtime::PumpPlatformTasksFor(v8::Isolate* isolate)
{
    while (v8::platform::PumpMessageLoop(platform_.get(), isolate)) {
    }
}

V8Runtime::V8Runtime() = default;

V8Runtime::~V8Runtime()
{
    Dispose();
}

void V8Runtime::InitializeProcess(const char* exec_path)
{
    // Xbox(GDK) / Nintendo Switch のリテール環境は動的コード生成(JIT)を禁止する。
    // - JS: --jitless (Ignition インタプリタのみ・RWX ページ無し)
    // - WebAssembly: --wasm-jitless (DrumBrake = V8 の wasm インタープリタ。
    //   prebuilt V8 r2 は v8_enable_drumbrake=true でビルドされている)
    // - --no-flush-bytecode: V8 は既定でしばらく実行されない関数のバイトコードを
    //   破棄し、次回実行時に再パースする (メモリ最適化)。ゲームでは画面遷移で
    //   久々に呼ばれる関数の再パースがフレームヒッチになるため無効化する
    //   (ゲームバンドル数 MB 程度ならバイトコード常駐のメモリ増は許容範囲)。
    // - --no-lazy: V8 は既定で、関数を初めて呼ぶときにコンパイルする。インタプリタだけで動く
    //   構成ではこの時間が目立ち、新しい画面に初めて入るとき (初めて呼ばれる関数が多い) に
    //   フレームが止まる (開発機で、画面を組み立てる処理が 69〜98 ms → 30〜49 ms)。スクリプトの
    //   読み込み時にまとめてコンパイルする。起動時間への影響は、同じ計測では誤差の範囲だった。
    //   バイトコードはどのみち破棄しない (--no-flush-bytecode) ので、最終的なメモリは変わらない。
    // 注: PC ビルドも意図的に jitless で統一する。コンソール実機の性能を PC 検証で
    //     忠実に再現するため (PC だけ JIT で速くするとレギュレーション下の実機で
    //     性能問題が再発する)。
    // フラグは 1 つずつ渡す。まとめて渡すと、V8 のビルド構成によって認識されないフラグ
    // (WebAssembly を外したビルドでの --wasm-jitless) があったとき、それより後ろのフラグが
    // すべて無視される。--wasm-jitless は最後に渡す。
    v8::V8::SetFlagsFromString("--jitless");
    v8::V8::SetFlagsFromString("--no-flush-bytecode");
    v8::V8::SetFlagsFromString("--no-lazy");
    // - --initial-old-space-size: old generation の上限の初期値 (MB)。V8 は「old generation の空き
    //   (上限 - 使用量) が young generation の容量より小さい」間、全体の GC (mark-compact) の準備を
    //   始め続ける (young generation の中身がすべて old generation へ移っても収まるようにするため)。
    //   上限は GC のたびに使用量から決め直され、使用量が数十 MB のアプリでは空きが 40 MB ほどにしか
    //   ならない。young generation を 64MB に広げている (Initialize) ので常にこの条件に当たり、
    //   回収するものが無くても全体の GC を休みなく繰り返す (使用量 69MB のアプリで約 1 秒に 1 回。
    //   インタプリタだけで動く開発機では 1 回 0.3 秒ほど)。このフラグを与えると、上限はこの値より
    //   下がらない (ResourceConstraints の初期値の指定では、最初の GC の後に上限が下がる)。
    v8::V8::SetFlagsFromString(kInitialOldSpaceFlag);
    // - --external-memory-accounted-in-global-limit: JS の外のメモリ (ArrayBuffer の中身など) を、
    //   JS ヒープと合わせた全体の上限の中で数える。既定では、前回の全体の GC から JS の外のメモリが
    //   64 MiB 増えるたびに全体の GC を始め、その後は 128 KiB 増えるたびに GC の作業をその場で進める。
    //   画像を次々と読み込むアプリ (読み込んだ画像の画素を ArrayBuffer で持つ) では、これが数秒おきの
    //   全体の GC になる (開発機で約 4 秒に 1 回、1 回 40〜85 ms。ArrayBuffer を作る getImageData の
    //   中で GC の作業が 55 ms 進んだこともあった)。このフラグで、全体の GC は約 7.5 秒に 1 回になり、
    //   getImageData の中での止まりは無くなった (最大 2.8 ms)。JS の外のメモリの最大は変わらなかった。
    //   JS の外のメモリが急に増えるときの回収は、埋め込み側が NEXT2D_HOST_EXTERNAL_GC_MB で促せる。
    v8::V8::SetFlagsFromString("--external-memory-accounted-in-global-limit");
    // 開発用: 環境変数 NEXT2D_V8_FLAGS で追加のフラグを渡せる (空白区切り。調整の効果を測るため)。
    // --jitless より後に渡すので、JIT を有効にするフラグを書いても実行可能メモリが要る環境では動かない。
    if (const char* extra = std::getenv("NEXT2D_V8_FLAGS")) {
        std::istringstream flags(extra);
        std::string flag;
        while (flags >> flag) {
            v8::V8::SetFlagsFromString(flag.c_str());
        }
    }
    v8::V8::SetFlagsFromString("--wasm-jitless");

    v8::V8::InitializeICUDefaultLocation(exec_path);
    v8::V8::InitializeExternalStartupData(exec_path);
    platform_ = v8::platform::NewDefaultPlatform();
    v8::V8::InitializePlatform(platform_.get());
    v8::V8::Initialize();

    // WebAssembly (DrumBrake) はメモリ境界検査を guard page + trap handler で行うため、
    // embedder が trap handler を有効化する必要がある (d8/Chrome も起動時に行う)。
    // 未設定のまま wasm を実行するとインタープリタ初期化で fail-fast する。
    // コンソール実機で VEH が使えない場合は、V8 を v8_drumbrake_bounds_checks=true
    // (明示境界チェック) でビルドし直すこと。
    if (!v8::V8::EnableWebAssemblyTrapHandler(true)) {
        std::cerr << "warning: EnableWebAssemblyTrapHandler failed"
                  << " - WebAssembly may not work" << std::endl;
    }
}

void V8Runtime::ShutdownProcess()
{
    v8::V8::Dispose();
    v8::V8::DisposePlatform();
    platform_.reset();
}

bool V8Runtime::Initialize(HostContext* host)
{
    host_ = host;

    create_params_.array_buffer_allocator = SharedArrayBufferAllocator();

    // 60fps のゲームはフレーム毎に短命オブジェクト (ディスクリプタ/一時配列) を
    // 大量生成する。young generation を既定 (十数 MB) から 64MB へ拡大して
    // scavenge (minor GC) の頻度を下げ、マイクロヒッチを減らす。
    // scavenge の停止時間は生存オブジェクト量に比例し空間サイズには比例しないため、
    // 拡大はほぼ純粋に頻度低減として効く。
    create_params_.constraints.set_max_young_generation_size_in_bytes(kYoungGenerationBytes);

    // (young generation を広げたぶん、old generation の上限の初期値も広げてある。
    //  InitializeProcess の --initial-old-space-size の説明を参照)

    isolate_ = v8::Isolate::New(create_params_);
    isolate_->SetData(kHostContextSlot, host);
    isolate_->SetData(kRuntimeSlot, this);

    // 例外時に未処理を潰さないよう、明示的に MicrotasksPolicy を制御する
    isolate_->SetMicrotasksPolicy(v8::MicrotasksPolicy::kExplicit);

    // 未処理の Promise 拒否を stderr へ報告する。framework の boot は async のため、
    // この報告が無いと例外がどこにも出ずゲームが無音で停止する (実際に発生した)。
    isolate_->SetPromiseRejectCallback(ReportPromiseReject);

    // import.meta.url: モジュールの場所を、location.origin ("app://local") 基準の URL で返す。
    // バンドラが出力する `new URL("../asset.mp3", import.meta.url).href` が
    // "app://local/assets/asset.mp3" になり、AssetLoader が assets/app 基準で読める。
    isolate_->SetHostInitializeImportMetaObjectCallback(
        [](v8::Local<v8::Context> context, v8::Local<v8::Module> module,
           v8::Local<v8::Object> meta) {
            v8::Isolate* isolate = v8::Isolate::GetCurrent();
            auto* self = static_cast<V8Runtime*>(isolate->GetData(kRuntimeSlot));
            std::string url = "app://local/";
            if (self && self->host_ && self->host_->assets) {
                const auto it = self->module_paths_.find(module->GetIdentityHash());
                if (it != self->module_paths_.end()) {
                    std::error_code ec;
                    const fs::path abs = fs::weakly_canonical(fs::path(it->second), ec);
                    const fs::path root =
                        fs::weakly_canonical(fs::path(self->host_->assets->root()), ec);
                    const std::string key = abs.lexically_relative(root).generic_string();
                    if (!key.empty() && key.rfind("..", 0) != 0) {
                        url += key;
                    }
                }
            }
            meta->Set(context, v8util::Str(isolate, "url"),
                      v8util::Str(isolate, url.c_str())).Check();
        });

    v8::Isolate::Scope isolate_scope(isolate_);
    v8::HandleScope handle_scope(isolate_);

    v8::Local<v8::Context> context = v8::Context::New(isolate_);
    context_.Reset(isolate_, context);

    v8::Context::Scope context_scope(context);

    // ブラウザ相当グローバルをインストール
    InstallGlobalBindings(isolate_, context->Global(), host_);

    return true;
}

void V8Runtime::Dispose()
{
    module_cache_.clear();
    module_paths_.clear();
    context_.Reset();

    if (isolate_) {
        isolate_->Dispose();
        isolate_ = nullptr;
    }
    create_params_.array_buffer_allocator = nullptr;   // 共有の allocator は破棄しない
}

v8::Local<v8::Context> V8Runtime::context() const
{
    return context_.Get(isolate_);
}

bool V8Runtime::RunScript(const std::string& source, const std::string& name)
{
    v8::Isolate::Scope isolate_scope(isolate_);
    v8::HandleScope handle_scope(isolate_);
    v8::Local<v8::Context> ctx = context();
    v8::Context::Scope context_scope(ctx);

    v8::TryCatch try_catch(isolate_);

    v8::ScriptOrigin origin(v8util::Str(isolate_, name));
    v8::Local<v8::String> src = v8util::Str(isolate_, source);

    // バイトコードキャッシュ込みでコンパイル (2回目以降の起動でパースを省略)
    v8::Local<v8::Script> script;
    if (!codecache::Compile(ctx, src, origin, name, source).ToLocal(&script)) {
        ReportException(&try_catch);
        return false;
    }

    v8::Local<v8::Value> result;
    if (!script->Run(ctx).ToLocal(&result)) {
        ReportException(&try_catch);
        return false;
    }

    PumpMicrotasks();
    return true;
}

v8::MaybeLocal<v8::Module> V8Runtime::LoadModule(const std::string& path,
                                                const std::string& /*referrer_dir*/)
{
    const std::string abs = fs::weakly_canonical(path).string();

    auto cached = module_cache_.find(abs);
    if (cached != module_cache_.end()) {
        return cached->second.Get(isolate_);
    }

    // 埋め込みモード優先: exe 内に格納された assets/app を先に探す (平文 JS を置かない)。
    // 埋め込みが無い開発ビルドでは nullptr が返り、従来どおりファイルから読む。
    std::string source;
    if (const auto* embedded = GetEmbeddedAssetByAbsPath(abs)) {
        source.assign(embedded->begin(), embedded->end());
    } else {
        source = ReadTextFile(abs);
        if (source.empty() && !fs::exists(abs)) {
            v8util::ThrowTypeError(isolate_, "Module not found: " + abs);
            return v8::MaybeLocal<v8::Module>();
        }
    }

    // ビルドの後に書き換えられたモジュールは実行しない (platform/AssetIntegrity.h)。
    // キーは assets/app からの相対パス。
    if (integrity::Enabled() && host_ && host_->assets) {
        std::error_code ec;
        const fs::path root = fs::weakly_canonical(fs::path(host_->assets->root()), ec);
        const std::string key = fs::path(abs).lexically_relative(root).generic_string();
        if (!integrity::Verify(key, source)) {
            v8util::ThrowTypeError(isolate_, "Module failed the integrity check: " + key);
            return v8::MaybeLocal<v8::Module>();
        }
    }

    v8::Local<v8::String> src = v8util::Str(isolate_, source);

    v8::ScriptOrigin origin(
        v8util::Str(isolate_, abs),
        0, 0, false, -1, v8::Local<v8::Value>(),
        false, false, /*is_module*/ true
    );

    // バイトコードキャッシュ込みでコンパイル。アプリ本体 (数 MB の ESM バンドル) の
    // 毎起動フルパースを 2 回目以降省略する (起動時間の主要因)。
    v8::Local<v8::Module> module;
    if (!codecache::CompileModule(isolate_, src, origin, abs, source).ToLocal(&module)) {
        return v8::MaybeLocal<v8::Module>();
    }

    module_cache_[abs].Reset(isolate_, module);
    module_paths_[module->GetIdentityHash()] = abs;

    // 依存モジュールを再帰的にロード
    v8::Local<v8::FixedArray> requests = module->GetModuleRequests();
    const std::string dir = fs::path(abs).parent_path().string();
    for (int i = 0; i < requests->Length(); ++i) {
        v8::Local<v8::ModuleRequest> request =
            requests->Get(context(), i).As<v8::ModuleRequest>();
        const std::string specifier =
            v8util::ToStdString(isolate_, request->GetSpecifier());
        const std::string resolved = (fs::path(dir) / specifier).string();
        if (LoadModule(resolved, dir).IsEmpty()) {
            return v8::MaybeLocal<v8::Module>();
        }
    }

    return module;
}

v8::MaybeLocal<v8::Module> V8Runtime::ResolveModuleCallback(
    v8::Local<v8::Context> context,
    v8::Local<v8::String> specifier,
    v8::Local<v8::FixedArray> /*import_assertions*/,
    v8::Local<v8::Module> referrer)
{
    v8::Isolate* isolate = context->GetIsolate();
    auto* self = static_cast<V8Runtime*>(isolate->GetData(kRuntimeSlot));

    auto it = self->module_paths_.find(referrer->GetIdentityHash());
    const std::string referrer_dir = (it != self->module_paths_.end())
        ? fs::path(it->second).parent_path().string()
        : std::string();

    const std::string spec = v8util::ToStdString(isolate, specifier);
    const std::string resolved = (fs::path(referrer_dir) / spec).string();
    return self->LoadModule(resolved, referrer_dir);
}

bool V8Runtime::RunModule(const std::string& /*source*/, const std::string& path)
{
    v8::Isolate::Scope isolate_scope(isolate_);
    v8::HandleScope handle_scope(isolate_);
    v8::Local<v8::Context> ctx = context();
    v8::Context::Scope context_scope(ctx);

    v8::TryCatch try_catch(isolate_);

    v8::Local<v8::Module> module;
    if (!LoadModule(path, fs::path(path).parent_path().string()).ToLocal(&module)) {
        ReportException(&try_catch);
        return false;
    }

    if (module->InstantiateModule(ctx, ResolveModuleCallback).IsNothing()) {
        ReportException(&try_catch);
        return false;
    }

    v8::Local<v8::Value> result;
    if (!module->Evaluate(ctx).ToLocal(&result)) {
        ReportException(&try_catch);
        return false;
    }

    // トップレベル await の完了を待つためマイクロタスクを回す
    PumpMicrotasks();

    if (module->GetStatus() == v8::Module::kErrored) {
        v8::Local<v8::Value> exception = module->GetException();
        std::cerr << "[V8] Module evaluation error: "
                  << v8util::ToStdString(isolate_, exception) << std::endl;
        return false;
    }

    return true;
}

void V8Runtime::PumpMicrotasks()
{
    isolate_->PerformMicrotaskCheckpoint();
}

void V8Runtime::PumpPlatformTasks()
{
    // フォアグラウンドタスクを処理する。空になるまでは回さず、時間の目安を超えたら残りは次の
    // フレームへ回す。V8 は全体の GC の準備 (incremental marking) を「短い 1 ステップを行い、
    // 続きを次のタスクとして積む」形で進める。空になるまで回すと、数百ステップが 1 フレームの
    // 中で続けて走り、分割した意味が無くなってフレームが止まる (使用量 69MB で PC 18 ms、
    // インタプリタだけで動く開発機では 0.3 秒ほど)。
    const auto started = std::chrono::steady_clock::now();
    while (v8::platform::PumpMessageLoop(platform_.get(), isolate_)) {
        const std::chrono::duration<double, std::milli> elapsed = std::chrono::steady_clock::now() - started;
        if (elapsed.count() >= kPlatformTaskBudgetMs) {
            break;
        }
    }
}

void V8Runtime::ReportException(v8::TryCatch* try_catch)
{
    v8::HandleScope handle_scope(isolate_);
    const std::string exception = v8util::ToStdString(isolate_, try_catch->Exception());

    v8::Local<v8::Message> message = try_catch->Message();
    if (message.IsEmpty()) {
        std::cerr << "[V8] " << exception << std::endl;
        return;
    }

    v8::Local<v8::Context> ctx = context();
    const std::string filename =
        v8util::ToStdString(isolate_, message->GetScriptOrigin().ResourceName());
    const int linenum = message->GetLineNumber(ctx).FromMaybe(0);
    std::cerr << "[V8] " << filename << ":" << linenum << ": " << exception << std::endl;

    v8::Local<v8::Value> stack_trace;
    if (try_catch->StackTrace(ctx).ToLocal(&stack_trace)) {
        std::cerr << v8util::ToStdString(isolate_, stack_trace) << std::endl;
    }
}

} // namespace next2d
