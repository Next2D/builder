// 画像デコード結果の共有型。V8 に依存しないため、単体テスト
// (tests/windows_platform_test.cpp) からも利用できる。
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace next2d {

// createImageBitmap / transferToImageBitmap が返す ImageBitmap の実体。
struct DecodedImage {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> rgba;   // RGBA8 straight alpha
    // 透明の上へ rgba を合成した結果 (width x height の RGBA8)。Image 要素の読み込みで、デコードと同じ
    // プールスレッドで先に作っておき、同じ大きさの canvas へ写して全体を getImageData で読む最初の 1 回に、
    // 写さずにそのまま渡す (渡したあとは空)。読み込んだ画像を canvas 経由で画素にする使い方で、メイン
    // スレッドの確保・複写・合成をなくすため。
    std::unique_ptr<uint8_t[]> composite;
    size_t composite_bytes = 0;
};

} // namespace next2d
