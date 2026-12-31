/* next2d_host_core: ホスト共通コア (V8 + ブラウザ相当バインディング + WebGL2) の C 窓口。
 *
 * コアを 1 つのライブラリにまとめ、プラットフォーム側 (ウィンドウ / GL コンテキスト /
 * 入力) とは C の関数と POD だけでやり取りする。境界に C++ の型や CRT のオブジェクトを
 * 通さないので、コアとプラットフォーム側で C ランタイムの種類が違っていてもよい。
 *
 * 役割分担:
 *   プラットフォーム側 … ウィンドウと OpenGL ES 3 コンテキストを作って current にし、
 *                         GL 関数のアドレス解決・画面提示・入力をコールバック/関数呼び出しで渡す。
 *   コア               … JS エンジン、DOM/Canvas/Audio 等のバインディング、WebGL2 → GL 変換、
 *                         アプリ (Next2D) の読み込みとフレーム進行。
 *
 * スレッド: すべての関数を、GL コンテキストを current にした同一スレッドから呼ぶこと。
 * next2d_host_set_render_thread を使う構成では、GL のコンテキストはコアが作る描画用の
 * スレッドへ移る (その関数の説明を参照)。
 */
#ifndef NEXT2D_HOST_CORE_H_
#define NEXT2D_HOST_CORE_H_

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  if defined(NEXT2D_HOST_CORE_BUILD)
#    define NEXT2D_HOST_CORE_API __declspec(dllexport)
#  else
#    define NEXT2D_HOST_CORE_API __declspec(dllimport)
#  endif
#else
#  define NEXT2D_HOST_CORE_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define NEXT2D_HOST_CORE_API_VERSION 3u

typedef struct Next2DHost Next2DHost;

typedef struct Next2DHostConfig {
    /* 必ず NEXT2D_HOST_CORE_API_VERSION を入れる (不一致なら create は失敗する)。 */
    uint32_t api_version;

    /* デフォルトフレームバッファのピクセルサイズ。 */
    int32_t width;
    int32_t height;
    /* devicePixelRatio。アプリから見たビューポート (innerWidth / innerHeight、CSS ピクセル) は
     * width / height をこの値で割ったものになる。等倍なら 1.0。 */
    double  device_pixel_ratio;

    /* アプリ資材のディレクトリ (index.html がある場所)。UTF-8。 */
    const char* assets_dir;
    /* ホストスクリプト (bootstrap.js) のディレクトリ。UTF-8。 */
    const char* host_script_dir;
    /* 追加フォント (*.ttf / *.otf) のディレクトリ。不要なら NULL。 */
    const char* fonts_dir;

    /* 以下のコールバックへそのまま渡される任意の値。 */
    void* user;

    /* GL 関数名 (例 "glClear") からアドレスを返す。必須。 */
    void* (*gl_get_proc_address)(const char* name, void* user);
    /* デフォルトフレームバッファを画面へ提示する。必須。 */
    void (*gl_swap_buffers)(void* user);
    /* コンテキストをこのスレッドで current にする。常に current なら NULL でよい。
     * 成功時に 0 以外を返す。 */
    int32_t (*gl_make_current)(void* user);
    /* bindFramebuffer(target, null) の束縛先。通常 0。 */
    uint32_t default_framebuffer;

    /* localStorage / indexedDB の保存先ディレクトリ。UTF-8。NULL なら OS の既定
     * (既定の保存先が無い OS では保存されず、終了すると消える)。 */
    const char* storage_dir;

    /* storage_dir のファイルへ書き込んだ直後に呼ばれる。書いた内容を確定する操作が必要な
     * 保存先を使う場合に、その合図として使う。name は保存したストレージの名前
     * (例 "localStorage")。next2d_host_frame を呼んだスレッドから呼ばれる。不要なら NULL。
     * next2d_host_set_cache_dir の保存先へ書いたときも、name を "cache" として呼ばれる。 */
    void (*storage_saved)(const char* name, void* user);
} Next2DHostConfig;

/* ポインタイベントの種類。 */
enum {
    NEXT2D_POINTER_DOWN = 0,
    NEXT2D_POINTER_MOVE = 1,
    NEXT2D_POINTER_UP   = 2
};

/* W3C Gamepad API の standard mapping (17 ボタン / 4 軸)。 */
typedef struct Next2DGamepadState {
    int32_t connected;
    float   axes[4];       /* LX, LY, RX, RY (-1..1、Y は下が正) */
    float   buttons[17];   /* 押下量 0..1 */
} Next2DGamepadState;

/* コアを生成し、bootstrap.js とアプリ本体を読み込む。失敗時 NULL。
 * 失敗理由は標準エラー出力に出る。 */
NEXT2D_HOST_CORE_API Next2DHost* next2d_host_create(const Next2DHostConfig* config);

/* 1 フレーム進める (タイマー、requestAnimationFrame、worker、描画、提示)。
 * 続行なら 1、終了すべきなら 0 を返す。 */
NEXT2D_HOST_CORE_API int32_t next2d_host_frame(Next2DHost* host);

/* ポインタ入力 (マウス / タッチ)。x, y は左上原点の、フレームバッファのピクセル座標
 * (コアが devicePixelRatio で割って DOM イベントの座標にする)。
 * pointer_type は "mouse" / "touch" など。NULL なら "mouse"。 */
NEXT2D_HOST_CORE_API void next2d_host_pointer_event(
    Next2DHost* host, int32_t kind, double x, double y,
    int32_t button, int32_t pointer_id, const char* pointer_type);

/* キー入力。key_code は DOM の keyCode 相当。key は DOM の key 相当 (NULL 可)。 */
NEXT2D_HOST_CORE_API void next2d_host_key_event(
    Next2DHost* host, int32_t down, int32_t key_code, const char* key, int32_t repeat);

/* index 番 (0..3) のゲームパッド状態を書き込む。 */
NEXT2D_HOST_CORE_API void next2d_host_set_gamepad(
    Next2DHost* host, int32_t index, const Next2DGamepadState* state);

/* アプリに Gamepad.id として見せるコントローラーの名前を差し替える (既定は Xbox 系の名前)。
 * アプリはこの名前で機器の種類を見分けるので、埋め込み側が実際の機器に合わせて渡す。 */
NEXT2D_HOST_CORE_API void next2d_host_set_gamepad_id(Next2DHost* host, const char* id);

/* デフォルトフレームバッファのピクセルサイズが変わったことを伝える (表示先の解像度が
 * 切り替わったときなど)。アプリには、ブラウザのウィンドウサイズ変更と同じ resize として届く。 */
NEXT2D_HOST_CORE_API void next2d_host_resize(Next2DHost* host, int32_t width, int32_t height);

/* 再生中の音声を合成して out (32bit float、インターリーブ、frames × channels 個) へ書き込む。
 * コアが自分で音声を出力しない構成 (Windows 以外) で、埋め込み側が音声出力へ渡す PCM を
 * 取り出すために使う。この関数だけは、音声出力のスレッドなど他のスレッドから呼んでよい
 * (ただし next2d_host_destroy と同時に呼ばないこと)。
 * 合成した場合 1。コアが自分で出力する構成 (Windows) では何も書かず 0 を返す。
 * 一度も呼ばれない間、音声は「再生開始と同時に終了」として扱われる。 */
NEXT2D_HOST_CORE_API int32_t next2d_host_render_audio(
    Next2DHost* host, float* out, int32_t frames, int32_t channels, int32_t sample_rate);

/* フォント (TTF / OTF のバイト列) を登録する。コアはシステムフォントを使わないので、
 * アプリが文字を描くには 1 つ以上のフォントが必要。next2d_host_create の前に呼ぶこと。
 * name は CSS の font-family と照合する名前 (例 "Arial")。太字のフォントは名前に
 * "Bold" を含める (例 "Arial Bold")。指定と一致するフォントが無ければ最初に登録した
 * フォントで描く。データはコピーされる。成功時 1、不正なフォントなら 0。 */
NEXT2D_HOST_CORE_API int32_t next2d_host_register_font(
    const char* name, const uint8_t* data, size_t size);

/* 負荷の状態が変わったときに呼ばれる関数を登録する (不要なら呼ばなくてよい)。
 *   loading = 1 … 資材を読み込んでいる、または処理の重いフレームが出ている (起動直後、画面の切り替えなど)
 *   loading = 0 … 軽いフレームが続いて落ち着いた
 * 一時的に CPU の性能を上げる仕組みを持つ環境で、その切り替えの合図に使える。登録した時点の状態で
 * すぐ 1 回呼ばれ、以後は状態が変わるたびに next2d_host_frame を呼んだスレッドから呼ばれる。
 * 起動直後は loading = 1 から始まる。 */
NEXT2D_HOST_CORE_API void next2d_host_set_load_callback(
    Next2DHost* host, void (*callback)(int32_t loading, void* user), void* user);

/* 描画 (アプリのレンダラ) を、コアが作る専用のスレッドで動かす (不要なら呼ばなくてよい)。
 * アプリの処理と描画が別々のスレッドで同時に進むので、CPU のコアが複数ある環境で 1 フレームに
 * 使える時間が増える。next2d_host_create の前に呼ぶこと。
 *
 * この構成では GL のコンテキストを 1 つのスレッドから別のスレッドへ移すので、そのための
 * 関数を渡す:
 *   make_current    … 呼び出したスレッドでコンテキストを current にする。成功時に 0 以外を返す
 *   release_current … 呼び出したスレッドでの current を外す
 * next2d_host_create は、GL の関数を解決したあと release_current を呼ぶ (呼び出したスレッドから)。
 * 以後、描画用のスレッドが make_current を呼び、GL の呼び出しと提示 (gl_swap_buffers) は
 * すべてそのスレッドから行う。next2d_host_destroy は描画用のスレッドの終了を待ち、その
 * スレッドは終了時に release_current を呼ぶ。next2d_host_create を呼ぶスレッドは、create の
 * 後は GL を呼ばないこと。
 * NULL を渡すと元に戻る (描画も next2d_host_frame を呼んだスレッドで行う)。 */
NEXT2D_HOST_CORE_API void next2d_host_set_render_thread(
    int32_t (*make_current)(void* user), void (*release_current)(void* user), void* user);

/* 作り直せるデータを、次の起動へ持ち越すための保存先のディレクトリ (UTF-8) を設定する
 * (不要なら呼ばなくてよい)。next2d_host_create の前に呼ぶこと。
 * いまは、シェーダのリンク結果を保存する。リンクは環境によって 1 つ数十〜百数十ミリ秒かかり、
 * 新しい表現を初めて描く瞬間に画面が止まる原因になる。保存してあれば、2 回目以降の起動では
 * リンクせずに読み込む。
 * 保存したデータは消えても動作に影響しない (無ければ作り直す) ので、ゲームの保存データ
 * (storage_dir) とは別の、消えてよいデータ用の場所を渡すこと。大きさの目安は、プログラム 1 つに
 * つき数十 KB で、合計 1〜2 MB 程度。
 * 設定しない場合、Windows では %LOCALAPPDATA%\Next2D\cache を使い、それ以外の環境では保存しない。
 * NULL か空文字列を渡すと既定に戻る。 */
NEXT2D_HOST_CORE_API void next2d_host_set_cache_dir(const char* directory);

/* アプリに見せる表示言語 (navigator.language / navigator.languages) を BCP 47 の言語タグ
 * (例 "ja", "en-US", "zh-Hans") で設定する (不要なら呼ばなくてよい)。next2d_host_create の前に
 * 呼ぶこと。本体の言語設定に合わせてゲームの文言を切り替えるために使う。
 * NULL か空文字列を渡すと既定 ("en-US") に戻る。 */
NEXT2D_HOST_CORE_API void next2d_host_set_language(const char* language);

/* ゲームのファイルの照合に使う一覧を設定する (不要なら呼ばなくてよい)。next2d_host_create の前に呼ぶこと。
 * 形式は 1 行 1 ファイルで "<SHA-256 の 16 進 64 桁><空白 2 つ><キー>" (sha256sum の出力と同じ)。
 * キーは assets_dir からの相対パス (区切りは "/")、ホストスクリプトは "js/bootstrap.js"。
 * 設定すると、一覧にあるファイルは内容が一致するときだけ読まれ、一覧に無いスクリプト類
 * (.js / .mjs / .html / .json / .wasm) は読まれない。ビルドの後に書き換えられたファイルで
 * ゲームを動かさないためのもので、一覧は書き換えられない場所 (実行ファイルの中) に置くこと。
 * NULL か空文字列を渡すと照合しない (既定)。 */
#define NEXT2D_HOST_CORE_HAS_ASSET_INTEGRITY 1
NEXT2D_HOST_CORE_API void next2d_host_set_asset_integrity(const char* manifest);

/* WebSocket の出来事の種類 (next2d_host_websocket_event の kind)。 */
enum {
    NEXT2D_WEBSOCKET_OPEN   = 0,  /* 接続できた。data = 相手が選んだサブプロトコル (無ければ空) */
    NEXT2D_WEBSOCKET_TEXT   = 1,  /* テキストを 1 通受け取った。data = UTF-8 */
    NEXT2D_WEBSOCKET_BINARY = 2,  /* バイナリを 1 通受け取った。data = 中身 */
    NEXT2D_WEBSOCKET_ERROR  = 3,  /* 失敗した (このあと必ず CLOSE を送ること) */
    NEXT2D_WEBSOCKET_CLOSE  = 4   /* 切断した。code = 切断コード (異常な切断は 1006)、data = 理由 (UTF-8) */
};

/* アプリの WebSocket (ブラウザと同じ使い方) の通信を受け持つ関数群。
 * コアは名前解決・TLS・WebSocket の手順を持たないので、通信する環境ではこれを渡す。
 * 3 つの関数はどれも next2d_host_frame を呼んだスレッドから呼ばれ、待たずにすぐ戻ること
 * (接続や送信の完了を待つ処理は、関数の中で別のスレッドへ回す)。結果は
 * next2d_host_websocket_event で知らせる。 */
typedef struct Next2DWebSocketProvider {
    /* 以下の関数へそのまま渡される任意の値。 */
    void* user;

    /* id の接続を始める。url は "ws://…" か "wss://…"。protocols はアプリが指定した
     * サブプロトコルをカンマで区切ったもの (無ければ空文字列)。
     * 接続できたら OPEN、できなければ ERROR → CLOSE (code 1006) を知らせる。 */
    void (*open)(uint32_t id, const char* url, const char* protocols, void* user);

    /* 1 通送る。binary が 0 ならテキスト (UTF-8)、それ以外はバイナリ。data は呼び出しの間だけ有効。
     * 接続が済む前や、切断を始めた後には呼ばれない。 */
    void (*send)(uint32_t id, const uint8_t* data, size_t size, int32_t binary, void* user);

    /* 切断を始める。code と reason (UTF-8、NULL 可) を相手へ伝え、切断が済んだら CLOSE を知らせる。
     * 接続の途中で呼ばれたら、接続をやめて CLOSE を知らせる。 */
    void (*close)(uint32_t id, int32_t code, const char* reason, void* user);
} Next2DWebSocketProvider;

/* WebSocket の通信を受け持つ関数群を設定する (不要なら呼ばなくてよい)。next2d_host_create の
 * 前に呼ぶこと。内容はコピーされる。
 * 設定しない場合、Windows ではコアが自分で通信し、それ以外の環境ではアプリの接続はすべて
 * 失敗として届く (error → close、コード 1006)。NULL を渡すと既定に戻る。 */
NEXT2D_HOST_CORE_API void next2d_host_set_websocket_provider(const Next2DWebSocketProvider* provider);

/* WebSocket の出来事をコアへ知らせる (Next2DWebSocketProvider の実装が呼ぶ)。
 * どのスレッドから呼んでもよい。data はコピーされる (不要なら NULL と 0)。
 * アプリへは、次の next2d_host_frame の中で届く。同じ id の出来事は、呼んだ順に届く。 */
NEXT2D_HOST_CORE_API void next2d_host_websocket_event(
    uint32_t id, int32_t kind, const uint8_t* data, size_t size, int32_t code);

/* ネイティブの処理との窓口 (アプリの window.next2dNative)。
 *
 * デスクトップ版 (Electron) の window.next2dNative と同じ使い方をアプリへ用意する:
 *   window.next2dNative.request(method, params) … Promise。結果 (result) で解決し、失敗 (error) で拒否する
 *   window.next2dNative.onEvent(listener)        … 出来事 { event, data } を受け取る。戻り値で登録を外す
 * やり取りは、デスクトップ版のネイティブのプロセスと同じ JSON を 1 通ずつ渡す形で行う:
 *   アプリ → 埋め込み側 (post)                    {"id":1,"method":"…","params":…}
 *   埋め込み側 → アプリ (next2d_host_native_message) {"id":1,"result":…} / {"id":1,"error":"…"} / {"event":"…","data":…}
 * そのため、デスクトップ版のネイティブの処理は、標準入出力の代わりにこの関数をつなぐだけで使える。
 *
 * コアが受け持つのは、許可したメソッドだけを通すこと、結果を待つ時間の上限 (15 秒)、待っている
 * 要求の数 (128) と 1 通の大きさ (256 KiB) の上限、結果と出来事をメインのスレッドでアプリへ配ること。
 * 失敗したときは、デスクトップ版と同じく出来事 "bridge.closed" { reason } をアプリへ配る。 */
#define NEXT2D_HOST_CORE_HAS_NATIVE_BRIDGE 1

typedef struct Next2DNativeBridgeProvider {
    /* 以下の関数へそのまま渡される任意の値。 */
    void* user;

    /* アプリが呼んでよいメソッドの名前を、カンマで区切ったもの (例 "match.open,p2p.send")。
     * ここに無いメソッドの要求は、埋め込み側へ渡さずに拒否する。必須。 */
    const char* methods;

    /* アプリからの要求を 1 通 (UTF-8 の JSON、末尾の改行なし) 受け取る。message は呼び出しの間だけ有効。
     * next2d_host_frame を呼んだスレッドから呼ばれるので、待たずにすぐ戻ること。 */
    void (*post)(const char* message, size_t size, void* user);
} Next2DNativeBridgeProvider;

/* ネイティブの処理との窓口を設定する (不要なら呼ばなくてよい)。next2d_host_create の前に呼ぶこと。
 * 内容はコピーされる。設定したときだけ、アプリに window.next2dNative が用意される。
 * NULL を渡すと解除する。 */
NEXT2D_HOST_CORE_API void next2d_host_set_native_bridge(const Next2DNativeBridgeProvider* provider);

/* ネイティブの処理からの 1 通 (UTF-8 の JSON。結果か出来事) をコアへ渡す。どのスレッドから呼んでもよい。
 * message はコピーされる。アプリへは、次の next2d_host_frame の中で、呼んだ順に届く。 */
NEXT2D_HOST_CORE_API void next2d_host_native_message(const char* message, size_t size);

/* コアを破棄する。 */
NEXT2D_HOST_CORE_API void next2d_host_destroy(Next2DHost* host);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NEXT2D_HOST_CORE_H_ */
