// DecodeQueue: リソースデコード用のバックグラウンドスレッドプール。
//
// 画像 (WIC) / 音声 (Media Foundation) のデコードはメインスレッドで同期実行すると
// 画面遷移時に 1 秒超のフレームヒッチになる (--perf 計測で特定)。work を
// プールスレッドへ逃がし、complete をメインループの Pump() で実行することで
// ヒッチを解消し、複数リソースの並列デコードでロード時間も短縮する。
// スレッドは Xbox で許可されている (禁止は動的コード生成のみ)。
//
// 契約:
//   - work    : プールスレッドで実行される。V8 / JS ヒープに触れてはならない。
//               (WIC/MF は per-call 実装で COM はスレッド毎に MTA 初期化済み)
//   - complete: work 完了後、Submit を呼んだスレッドの Pump() から実行される。V8 可。
//               (v8::Global を捕捉してよい。Pump は isolate/コンテキストスコープ外で
//                呼ばれるため、complete 側で HandleScope/Context::Scope を張ること)
//   - Submit / Pump は排他が空くのを待たない。空いていなければ、Submit は依頼を呼んだ
//               スレッドの手元に溜めて次の Submit / Pump で積み、Pump は次の呼び出しに回す。
//               (依頼するスレッドは定期的に Pump を呼ぶこと)
//   - Shutdown: 全スレッドを join し、未実行の work / complete を破棄する。
//               捕捉された v8::Global の破棄があるため Isolate 破棄前に呼ぶこと。
#pragma once

#include <functional>

namespace next2d::decodequeue {

void Submit(std::function<void()> work, std::function<void()> complete);
void Pump();
void Shutdown();

// 呼び出したスレッドが依頼した分のうち、まだ始まっていない work と未実行の complete を破棄する。
// worker のスレッドが終わるとき、その isolate を破棄する前に呼ぶ (complete が v8::Global を持つため)。
void DropForThisThread();

// 画面の資材 (画像、BGM などの音声要素) を読み込んでいる数。読み込みの開始で +1、完了の反映で -1 する。
// 画面の切り替えが始まったことを知る手がかりに使う (効果音のように再生のたびに行うデコードは数えない)。
void AddSceneLoad(int delta);
int SceneLoads();

} // namespace next2d::decodequeue
