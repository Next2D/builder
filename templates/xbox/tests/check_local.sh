#!/usr/bin/env bash
# macOS / Linux で Windows 実機なしに実行できる検証をまとめて回す。
#   1. RasterCore 単体テスト (実行)
#   2. RasterCore 単体テスト (ASan/UBSan)
#   3. stb 境界値・デコード回帰テスト (通常 + ASan/UBSan)
#   4. 図形の計算の単体テスト (通常 + ASan/UBSan)
#   5. V8 依存ソースの構文チェック (実 V8 ヘッダに対して)
#
# 使い方:
#   tests/check_local.sh [V8_INCLUDE_DIR]
# V8_INCLUDE_DIR 省略時は ./.v8_headers/include へ sparse clone する。
set -euo pipefail
cd "$(dirname "$0")/.."

V8_TAG="13.7.152.19"
V8INC="${1:-}"

echo "== 1/5 RasterCore unit tests =="
c++ -std=c++17 -Wall -Wextra -O1 -o /tmp/next2d_raster_test tests/raster_test.cpp
/tmp/next2d_raster_test

echo "== asset integrity unit tests (ASan/UBSan) =="
c++ -std=c++17 -Wall -Wextra -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -Isrc -o /tmp/next2d_integrity_test tests/integrity_test.cpp
/tmp/next2d_integrity_test

echo "== 2/5 RasterCore unit tests (ASan/UBSan) =="
c++ -std=c++17 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -o /tmp/next2d_raster_test_asan tests/raster_test.cpp
/tmp/next2d_raster_test_asan

echo "== 3/5 stb safety regression tests =="
c++ -std=c++17 -O1 -o /tmp/next2d_stb_safety_test tests/stb_safety_test.cpp
/tmp/next2d_stb_safety_test
c++ -std=c++17 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -o /tmp/next2d_stb_safety_test_asan tests/stb_safety_test.cpp
/tmp/next2d_stb_safety_test_asan

echo "== 4/5 shape accelerator unit tests =="
# 積和の融合 (FMA) が入ると JavaScript と結果が変わる。ヘッダの中でも止めているが、ここでも明示する
c++ -std=c++17 -Wall -Wextra -O2 -ffp-contract=off -Isrc -o /tmp/next2d_shape_accelerator_test tests/shape_accelerator_test.cpp
/tmp/next2d_shape_accelerator_test
c++ -std=c++17 -g -fsanitize=address,undefined -fno-omit-frame-pointer -ffp-contract=off -Isrc \
    -o /tmp/next2d_shape_accelerator_test_asan tests/shape_accelerator_test.cpp
/tmp/next2d_shape_accelerator_test_asan

echo "== 5/5 V8-dependent sources syntax check (V8 ${V8_TAG}) =="
if [ -z "${V8INC}" ]; then
    if [ ! -d ".v8_headers/include" ]; then
        git clone --depth 1 --branch "${V8_TAG}" --filter=blob:none --sparse \
            https://github.com/v8/v8.git .v8_headers
        (cd .v8_headers && git sparse-checkout set include)
    fi
    V8INC=".v8_headers/include"
fi

# Windows API に依存しない V8 バインディング (Windows 依存分は CI の windows-latest で検証)
FILES=(
    src/EventLoop.cpp
    src/AssetLoader.cpp
    src/v8/V8Runtime.cpp
    src/worker/WorkerRuntime.cpp
    src/bindings/Console.cpp
    src/bindings/Timers.cpp
    src/bindings/EventTarget.cpp
    src/bindings/Polyfills.cpp
    src/bindings/Network.cpp
    src/bindings/Fetch.cpp
    src/bindings/WebSocket.cpp
    src/bindings/NativeBridge.cpp
    src/platform/WebSocketProvider.cpp
    src/bindings/Canvas.cpp
    src/bindings/ShapeAccelerator.cpp
    src/bindings/Audio.cpp
    src/bindings/Gamepad.cpp
    src/platform/DecodeQueue.cpp
    src/platform/AudioDecoder.cpp
    src/platform/ImageDecoder.cpp
    src/platform/StbTextRasterizer.cpp
)
for f in "${FILES[@]}"; do
    c++ -fsyntax-only -std=c++20 -Isrc -I. -isystem "${V8INC}" \
        -DV8_COMPRESS_POINTERS "$f"
    echo "OK   $f"
done

# WebGL2 バインディング (OpenGL ES 3 ヘッダは third_party/khronos を使用)
for f in src/bindings/webgl/WebGL2.cpp; do
    c++ -fsyntax-only -std=c++20 -Wall -Wextra -Isrc -I. -Ithird_party/khronos -isystem "${V8INC}" \
        -DV8_COMPRESS_POINTERS -DNEXT2D_ENABLE_WEBGL2=1 "$f"
    echo "OK   $f"
done
# getContext('webgl2') の接続点 (NEXT2D_ENABLE_WEBGL2 有効時の Canvas.cpp)
c++ -fsyntax-only -std=c++20 -Isrc -I. -isystem "${V8INC}" \
    -DV8_COMPRESS_POINTERS -DNEXT2D_ENABLE_WEBGL2=1 src/bindings/Canvas.cpp
echo "OK   src/bindings/Canvas.cpp (NEXT2D_ENABLE_WEBGL2)"

echo "all checks passed"
