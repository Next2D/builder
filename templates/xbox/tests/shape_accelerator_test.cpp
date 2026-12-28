// 図形の計算 (src/bindings/ShapeAcceleratorCore.h) のテスト。
// 「経路の組み立て」と「塗りのメッシュの生成」が、Next2D Player の JavaScript と 1 ビットも
// 違わない結果を返すことを確かめる (WebGL 版の規則と WebGPU 版の規則の両方)。
// 線の外周の計算 (WebGL 版と WebGPU 版) も確かめる。三角関数を使わない部分は 1 ビットも違わないこと、
// 使う部分 (丸いつなぎ目、丸い端) は、丸めの差の範囲で合うことを見る。
// V8 にも OS にも依存しない。
//
// ビルド (templates/xbox で):
//   cl /nologo /utf-8 /std:c++17 /EHsc /W3 /Isrc tests\shape_accelerator_test.cpp /Fe:shape_accelerator_test.exe
//   c++ -std=c++17 -Wall -Wextra -O1 -Isrc -o shape_accelerator_test tests/shape_accelerator_test.cpp
#include "../src/bindings/ShapeAcceleratorCore.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace next2d::shape;

static int g_failed = 0;

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::printf("::error file=templates/xbox/tests/shape_accelerator_test.cpp,line=%d::%s\n", __LINE__, #cond); \
            ++g_failed; \
        } \
    } while (0)

// 経路: 同じ点への移動や直線は足さない。経路の命令でないものに当たったら、その位置を返す
static void TestFeedPath()
{
    PathState state;
    const float commands[] = {
        0, 10, 10,        // moveTo
        2, 10, 10,        // lineTo (同じ点: 足さない)
        2, 20, 10,        // lineTo
        1, 25, 15, 20, 20, // curveTo
        12,               // closePath
        9,                // 経路の命令ではない (beginPath)
        2, 99, 99
    };
    const size_t length = sizeof(commands) / sizeof(commands[0]);
    const size_t next = FeedPath(state, commands, length, 0, 1.0);
    CHECK(next == 15);
    const std::vector<double> expected = {
        10, 10, 0,  20, 10, 0,  25, 15, 1,  20, 20, 0,  10, 10, 0
    };
    CHECK(state.current == expected);
    CHECK(state.vertices.empty());

    // 引数が途中で切れている命令は処理しない
    PathState cut;
    const float truncated[] = { 0, 1, 2, 2, 3 };
    CHECK(FeedPath(cut, truncated, 5, 0, 1.0) == 3);
    CHECK(cut.current.size() == 3);

    // 途中の位置から始められる
    PathState middle;
    CHECK(FeedPath(middle, commands, length, 6, 1.0) == 15);
    CHECK(middle.current.size() == 12);   // lineTo が moveTo を兼ね、曲線が 2 点、closePath が始点を足す
}

// 移動で経路が分かれる。点の少ない経路は、塗りでは捨て、線では残す
static void TestFinalizePaths()
{
    const float commands[] = {
        0, 0, 0,  2, 10, 0,              // 2 点だけの経路
        0, 50, 50,  2, 60, 50,  2, 60, 60 // 3 点の経路
    };
    PathState fill;
    FeedPath(fill, commands, 15, 0, 1.0);
    CHECK(fill.vertices.size() == 1);
    CHECK(FillSize(fill) == kTriangleSize);
    CHECK(fill.vertices.size() == 1);
    CHECK(fill.current.empty());

    PathState stroke;
    FeedPath(stroke, commands, 15, 0, 1.0);
    FinalizePaths(stroke, 6);
    CHECK(stroke.vertices.size() == 2);

    PathState empty;
    CHECK(FillSize(empty) == 0);
    float none[1] = { 7.0f };
    CHECK(FillMesh(empty, none, 1, 0, 1, 0, 0, 1, 0, 0, 1, 1, 1, 1) == 0);
    CHECK(none[0] == 7.0f);
}

// 三角形 1 つ: 頂点の並び (位置 2、曲線用の係数 2、色 4、行列 9 のうち 6) を確かめる
static void TestTriangleMesh()
{
    PathState state;
    const float commands[] = { 0, 1, 2,  2, 3, 4,  2, 5, 6 };
    FeedPath(state, commands, 9, 0, 1.0);
    const size_t size = FillSize(state);
    CHECK(size == kTriangleSize);

    std::vector<float> mesh(2 + size, -1.0f);
    const size_t count = FillMesh(state, mesh.data(), mesh.size(), 2,
        0.5f, 0.25f, 0.125f, 2.0f, 3.0f, 4.0f, 0.1f, 0.2f, 0.3f, 0.4f);
    CHECK(count == 3);
    CHECK(mesh[0] == -1.0f && mesh[1] == -1.0f);   // offset より前には書かない
    CHECK(state.vertices.empty());

    const float points[3][2] = { { 1, 2 }, { 3, 4 }, { 5, 6 } };
    for (size_t vertex = 0; vertex < 3; ++vertex) {
        const float* v = mesh.data() + 2 + vertex * kVertexSize;
        CHECK(v[0] == points[vertex][0] && v[1] == points[vertex][1]);
        CHECK(v[2] == 0.5f && v[3] == 0.5f);
        CHECK(v[4] == 0.1f && v[5] == 0.2f && v[6] == 0.3f && v[7] == 0.4f);
        CHECK(v[8] == 0.5f && v[9] == 0.25f && v[10] == 0.0f);
        CHECK(v[11] == 0.125f && v[12] == 2.0f && v[13] == 0.0f);
        CHECK(v[14] == 3.0f && v[15] == 4.0f && v[16] == 0.0f);
    }

    // 書き込み先が足りないときは、領域の外へ書かない
    PathState small;
    FeedPath(small, commands, 9, 0, 1.0);
    std::vector<float> narrow(kTriangleSize - 1, -1.0f);
    CHECK(FillMesh(small, narrow.data(), narrow.size(), 0, 1, 0, 0, 1, 0, 0, 1, 1, 1, 1) == 0);
    CHECK(narrow[0] == -1.0f);
}

// 2 次ベジェ曲線: 曲線の三角形 (係数 0,0 / 0.5,0 / 1,1) と、扇形の三角形ができる
static void TestCurveMesh()
{
    PathState state;
    const float commands[] = { 0, 0, 0,  1, 10, 0, 10, 10,  2, 0, 10 };
    FeedPath(state, commands, 11, 0, 1.0);
    const size_t size = FillSize(state);
    CHECK(size == kTriangleSize * 2);
    std::vector<float> mesh(size, -1.0f);
    CHECK(FillMesh(state, mesh.data(), mesh.size(), 0, 1, 0, 0, 1, 0, 0, 1, 1, 1, 1) == 6);

    const float* curve = mesh.data();
    CHECK(curve[0] == 0 && curve[1] == 0 && curve[2] == 0.0f && curve[3] == 0.0f);
    CHECK(curve[17] == 10 && curve[18] == 0 && curve[19] == 0.5f && curve[20] == 0.0f);
    CHECK(curve[34] == 10 && curve[35] == 10 && curve[36] == 1.0f && curve[37] == 1.0f);

    const float* fan = mesh.data() + kTriangleSize;
    CHECK(fan[0] == 0 && fan[1] == 0 && fan[2] == 0.5f);
    CHECK(fan[17] == 10 && fan[18] == 10 && fan[19] == 0.5f);
    CHECK(fan[34] == 0 && fan[35] == 10 && fan[36] == 0.5f);
}

// 3 次ベジェ曲線: 画面上で小さければ 2 次ベジェ曲線 1 本、大きければ複数本に分ける
static void TestCubicSubdivision()
{
    const float commands[] = { 0, 0, 0,  3, 0, 100, 100, 100, 100, 0 };
    PathState tiny;
    FeedPath(tiny, commands, 10, 0, 1e-6);
    CHECK(tiny.current.size() == 9);    // 始点 + (制御点, 終点)
    CHECK(tiny.current[3] == 50.0 && tiny.current[4] == 150.0);

    PathState large;
    FeedPath(large, commands, 10, 0, 100.0);
    CHECK(large.current.size() > 9);
    CHECK((large.current.size() - 3) % 6 == 0);
    CHECK(large.current.size() <= 3 + static_cast<size_t>(kMaxSubdivisions) * 6);
    CHECK(large.current[large.current.size() - 3] == 100.0);
    CHECK(large.current[large.current.size() - 2] == 0.0);
}

// ---- JavaScript の結果との突き合わせ --------------------------------------------
// 入力は下の疑似乱数から作る (JavaScript 側も同じ手順で作った)。期待値は、Next2D Player の
// 経路と塗りのメッシュの実装 (PathCommand* と MeshFillGenerate*) に同じ入力を通した結果。
// 中身は長いので、要素数とハッシュ (FNV-1a) で比べる。
struct Reference {
    uint32_t command_length;
    uint32_t command_hash;
    uint32_t mesh_size;
    uint32_t index_count;
    uint32_t mesh_hash;
};

static const Reference kReferences[] = {
    { 171u, 0xed61889cu, 8721u, 513u, 0x1c17682eu },
    { 59u, 0xb136b142u, 765u, 45u, 0x60cc6943u },
    { 138u, 0x25754becu, 17442u, 1026u, 0x80aa1286u },
    { 185u, 0xbc209454u, 16065u, 945u, 0x51e75245u },
    { 67u, 0x610a3f50u, 7446u, 438u, 0x0789d38au },
    { 23u, 0x39b2897du, 1020u, 60u, 0xa7d111beu },
    { 44u, 0x4f73d724u, 2346u, 138u, 0xfb9056eau },
    { 194u, 0x75b64132u, 9027u, 531u, 0x81779e38u },
    { 116u, 0xcb744178u, 8313u, 489u, 0x6f090979u },
    { 130u, 0x7eaca6d6u, 14535u, 855u, 0xabb3e90du },
    { 32u, 0x52583557u, 2550u, 150u, 0x77ab2dc9u },
    { 77u, 0x7375494fu, 8262u, 486u, 0xce78c4c6u },
    { 104u, 0x224234b5u, 3825u, 225u, 0x7b5644bau },
    { 84u, 0x3ce19feau, 3672u, 216u, 0x30e50ca3u },
    { 33u, 0xecc2091du, 3570u, 210u, 0x634d0fdeu },
    { 109u, 0x9f09dc1bu, 13056u, 768u, 0x02e69dc0u },
    { 102u, 0x0d42fb46u, 5202u, 306u, 0x2cf18db9u },
    { 133u, 0x38cfd4d9u, 11832u, 696u, 0x1dffea9bu },
    { 43u, 0x7f9f063bu, 918u, 54u, 0xb18ed459u },
    { 111u, 0x0a0e0a6cu, 3723u, 219u, 0x45bd87dbu },
    { 30u, 0x4074b1b9u, 2397u, 141u, 0x44470c33u },
    { 72u, 0x8e350565u, 4641u, 273u, 0x98c818afu },
    { 77u, 0x4aff4539u, 4029u, 237u, 0x31dc34e6u },
    { 124u, 0x03c5167du, 20604u, 1212u, 0x2620e4cau },
    { 161u, 0x84e31b13u, 9231u, 543u, 0xd9212623u },
    { 66u, 0x825f114bu, 1224u, 72u, 0x19e39de7u },
    { 120u, 0x1ca4860cu, 13107u, 771u, 0x82bc876du },
    { 115u, 0x84abbd7au, 8160u, 480u, 0xd2b75e3cu },
    { 128u, 0x23e398dau, 6681u, 393u, 0x9159b86au },
    { 62u, 0xbcf40c99u, 5559u, 327u, 0x9157fd8bu },
    { 17u, 0x31655259u, 204u, 12u, 0xd1b9e069u },
    { 55u, 0xb456cd95u, 3672u, 216u, 0xa6077cc7u },
    { 50u, 0x925a8731u, 4692u, 276u, 0x7e84ada3u },
    { 32u, 0x666f423fu, 1734u, 102u, 0x389b639eu },
    { 94u, 0x775274d5u, 8670u, 510u, 0x1899f9e0u },
    { 89u, 0x3b1689e6u, 17544u, 1032u, 0xe2be6e54u },
    { 122u, 0x3afe5521u, 3825u, 225u, 0xa524e078u },
    { 171u, 0x1f577b11u, 4743u, 279u, 0xf68a15c7u },
    { 59u, 0xa4732771u, 6018u, 354u, 0xb09aab58u },
    { 150u, 0xe4928446u, 15657u, 921u, 0x707020f5u },
    { 43u, 0x4cae0ba9u, 6273u, 369u, 0x99cfdb64u },
    { 91u, 0xab9537a8u, 4233u, 249u, 0x743bc583u },
    { 66u, 0x355aa00fu, 2040u, 120u, 0xf2cdfb51u },
    { 23u, 0xcfee4de2u, 510u, 30u, 0xed0a5556u },
    { 121u, 0x0cbfdb9du, 8619u, 507u, 0xeba9c697u },
    { 79u, 0xa47815d8u, 7701u, 453u, 0x7d624aa9u },
    { 85u, 0x994b54f6u, 8925u, 525u, 0xd22a399bu },
    { 179u, 0x5dcd5634u, 29427u, 1731u, 0x37291631u },
};

static uint32_t FnvBytes(const void* data, size_t size)
{
    const unsigned char* bytes = static_cast<const unsigned char*>(data);
    uint32_t hash = 0x811c9dc5u;
    for (size_t i = 0; i < size; ++i) {
        hash = (hash ^ bytes[i]) * 0x01000193u;
    }
    return hash;
}

static uint32_t Fnv(const float* data, size_t length)
{
    return FnvBytes(data, length * sizeof(float));
}

struct Random {
    uint32_t x;
    uint32_t Next()
    {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        return x;
    }
};

static float Coord(Random& random, int mode)
{
    if (mode == 0) return static_cast<float>((static_cast<double>(random.Next() % 8001u) - 4000) / 16);
    if (mode == 1) return static_cast<float>(static_cast<double>(random.Next() % 7u) - 3);
    return static_cast<float>((static_cast<double>(random.Next() % 64001u) - 32000) / 32);
}

// i 番目の入力 (描画命令の並び)
static std::vector<float> MakeCommands(size_t i)
{
    Random random { (0x9e3779b9u ^ (static_cast<uint32_t>(i) * 0x85ebca6bu)) | 1u };
    const int mode = static_cast<int>(i % 3);

    // C++ は引数を評価する順序を決めていないので、乱数は 1 つずつ取り出して並べる
    std::vector<float> commands;
    auto coords = [&](int count) {
        for (int n = 0; n < count; ++n) commands.push_back(Coord(random, mode));
    };
    commands.push_back(0);
    coords(2);
    const uint32_t count = 4 + random.Next() % 40u;
    for (uint32_t n = 0; n < count; ++n) {
        const uint32_t op = random.Next() % 10u;
        if (op == 0) { commands.push_back(0); coords(2); }
        else if (op <= 3) { commands.push_back(2); coords(2); }
        else if (op <= 5) { commands.push_back(1); coords(4); }
        else if (op <= 7) { commands.push_back(3); coords(6); }
        else if (op == 8) {
            commands.push_back(4);
            coords(2);
            commands.push_back(static_cast<float>((random.Next() % 1600u + 1) / 16.0));
        }
        else { commands.push_back(12); }
    }
    return commands;
}

// i 番目の描画行列 (JavaScript では 32 ビットの配列に入っている)
static void MakeMatrix(size_t i, float* m)
{
    const double scales[] = { 0.03125, 0.25, 1, 2.5, 8, 40 };
    const double s = scales[i % 6];
    const float matrix[9] = { static_cast<float>(s), 0, 0, 0, static_cast<float>(s * 0.75), 0, 100.5f, -20.25f, 1 };
    std::memcpy(m, matrix, sizeof(matrix));
    if (i % 4 == 3) {
        m[0] = static_cast<float>(s * 0.8);
        m[1] = static_cast<float>(s * 0.6);
        m[3] = static_cast<float>(-s * 0.6);
        m[4] = static_cast<float>(s * 0.8);
    }
}

static void TestAgainstJavaScript()
{
    const size_t cases = sizeof(kReferences) / sizeof(kReferences[0]);
    for (size_t i = 0; i < cases; ++i) {
        const Reference& reference = kReferences[i];
        const std::vector<float> commands = MakeCommands(i);
        CHECK(commands.size() == reference.command_length);
        CHECK(Fnv(commands.data(), commands.size()) == reference.command_hash);

        float m[9];
        MakeMatrix(i, m);
        const float color[4] = {
            static_cast<float>(static_cast<double>(i % 5) / 4), 0.5f, 1.0f,
            static_cast<float>(static_cast<double>(i % 3 + 1) / 3)
        };
        const double width = 1920, height = 1080;
        const double scale_x = static_cast<double>(m[0]) * m[0] + static_cast<double>(m[1]) * m[1];
        const double scale_y = static_cast<double>(m[3]) * m[3] + static_cast<double>(m[4]) * m[4];

        PathState state;
        CHECK(FeedPath(state, commands.data(), commands.size(), 0, scale_x > scale_y ? scale_x : scale_y) == commands.size());
        const size_t size = FillSize(state);
        CHECK(size == reference.mesh_size);
        if (size != reference.mesh_size) {
            std::printf("  case %zu: mesh size %zu, expected %u\n", i, size, reference.mesh_size);
            continue;
        }
        std::vector<float> mesh(size);
        const size_t index_count = FillMesh(state, mesh.data(), mesh.size(), 0,
            static_cast<float>(m[0] / width), static_cast<float>(m[1] / height),
            static_cast<float>(m[3] / width), static_cast<float>(m[4] / height),
            static_cast<float>(m[6] / width), static_cast<float>(m[7] / height),
            color[0], color[1], color[2], color[3]);
        CHECK(index_count == reference.index_count);
        const uint32_t hash = Fnv(mesh.data(), mesh.size());
        CHECK(hash == reference.mesh_hash);
        if (hash != reference.mesh_hash) {
            std::printf("  case %zu: mesh hash %08x, expected %08x\n", i, hash, reference.mesh_hash);
            std::printf("::error::webgl case %zu: mesh hash %08x, expected %08x\n", i, hash, reference.mesh_hash);
        }
    }
}

// ---- WebGPU 版の規則 ---------------------------------------------------------------

// 経路: moveTo は常に新しい経路を始め、塗りは経路を消さない
static void TestGpuPath()
{
    gpu::PathState state;
    CHECK(!gpu::HasFillPath(state));
    CHECK(gpu::FillSize(state) == 0);

    const float commands[] = {
        0, 0, 0,  2, 10, 0,               // 2 点だけの経路 (塗りでは三角形にならない)
        0, 50, 50,  2, 50, 50,  2, 60, 50,  2, 60, 60,  12,   // 同じ点への直線は足さない。閉じると始点が加わる
        9
    };
    const size_t length = sizeof(commands) / sizeof(commands[0]);
    CHECK(gpu::FeedPath(state, commands, length, 0, 1.0) == length - 1);
    CHECK(state.vertices.size() == 1);
    const std::vector<double> expected = { 50, 50, 0,  60, 50, 0,  60, 60, 0,  50, 50, 0 };
    CHECK(state.current == expected);
    CHECK(gpu::HasFillPath(state));
    CHECK(gpu::UsesCurrent(state, true));

    // 4 点の経路から三角形 2 つ。頂点は 4 要素
    CHECK(gpu::FillSize(state) == 2 * gpu::kTriangleSize);
    std::vector<float> mesh(2 * gpu::kTriangleSize, -1.0f);
    CHECK(gpu::FillMesh(state, mesh.data(), mesh.size()) == 6);
    const float first[] = { 50, 50, 0.5f, 0.5f,  60, 50, 0.5f, 0.5f,  60, 60, 0.5f, 0.5f };
    CHECK(std::memcmp(mesh.data(), first, sizeof(first)) == 0);
    CHECK(mesh[12] == 50 && mesh[16] == 60 && mesh[17] == 60 && mesh[20] == 50 && mesh[21] == 50);

    // 経路は残っている
    CHECK(gpu::FillSize(state) == 2 * gpu::kTriangleSize);

    // 書き込み先が足りないときは、領域の外へ書かない
    std::vector<float> narrow(gpu::kTriangleSize + 1, -1.0f);
    CHECK(gpu::FillMesh(state, narrow.data(), narrow.size()) == 3);
    CHECK(narrow[gpu::kTriangleSize] == -1.0f);

    gpu::Reset(state);
    CHECK(!gpu::HasFillPath(state));
    CHECK(state.current.empty() && state.vertices.empty());

    // 2 点だけの経路が確定済みなら「経路はあるが三角形は無い」
    gpu::PathState thin;
    const float two[] = { 0, 0, 0,  2, 10, 0,  0, 5, 5 };
    gpu::FeedPath(thin, two, 9, 0, 1.0);
    CHECK(gpu::HasFillPath(thin));
    CHECK(gpu::FillSize(thin) == 0);
}

// 曲線の三角形 (係数 0,0 / 0.5,0 / 1,1) と、制御点を飛ばした扇形の三角形
static void TestGpuCurveMesh()
{
    gpu::PathState state;
    const float commands[] = { 0, 0, 0,  2, 10, 0,  1, 20, 10, 10, 20,  2, 0, 20 };
    gpu::FeedPath(state, commands, 14, 0, 1.0);
    CHECK(gpu::FillSize(state) == 3 * gpu::kTriangleSize);
    std::vector<float> mesh(3 * gpu::kTriangleSize);
    CHECK(gpu::FillMesh(state, mesh.data(), mesh.size()) == 9);
    const float expected[] = {
        0, 0, 0.5f, 0.5f,   10, 0, 0.5f, 0.5f,   10, 20, 0.5f, 0.5f,   // 扇形: 次の点が制御点なので、その先を使う
        10, 0, 0, 0,        20, 10, 0.5f, 0,     10, 20, 1, 1,          // 曲線
        0, 0, 0.5f, 0.5f,   10, 20, 0.5f, 0.5f,  0, 20, 0.5f, 0.5f     // 扇形
    };
    CHECK(std::memcmp(mesh.data(), expected, sizeof(expected)) == 0);
}

// 円弧は画面上の大きさに応じて分割し、終点を経路の始点に合わせる
static void TestGpuArc()
{
    const float commands[] = { 0, 110, 50,  4, 50, 50, 60 };
    size_t previous = 0;
    for (const double pixel_scale : { 0.01, 1.0, 100.0 }) {
        gpu::PathState state;
        gpu::FeedPath(state, commands, 7, 0, pixel_scale);
        CHECK((state.current.size() - 3) % 6 == 0);
        CHECK(state.current.size() > previous);   // 大きく表示するほど細かい
        previous = state.current.size();
        CHECK(state.current[state.current.size() - 3] == 110.0);
        CHECK(state.current[state.current.size() - 2] == 50.0);
        CHECK(state.current_x == 110.0 && state.current_y == 50.0);
    }
}

// 期待値は、WebGPU 版の player の PathCommand と MeshFillGenerate* に同じ入力を通した結果。
// 線に使う経路 ([本数, 要素数, x, y, 制御点か, ...] を 64 ビットで並べたもの) も比べる。
struct GpuReference {
    int mesh_size;          // 経路が 1 本も無ければ -1
    uint32_t index_count;
    uint32_t mesh_hash;
    uint32_t stroke_length;
    uint32_t stroke_hash;
};

static const GpuReference kGpuReferences[] = {
    { 2040, 510u, 0x813d3992u, 532u, 0x721b14adu },
    { 180, 45u, 0x62238325u, 60u, 0xbf3eb1c7u },
    { 4056, 1014u, 0x0d7b3225u, 1029u, 0xdc65904cu },
    { 3792, 948u, 0xe57393e5u, 977u, 0xb5f36fd9u },
    { 1740, 435u, 0x7854c783u, 450u, 0xe8722b90u },
    { 240, 60u, 0xce63a512u, 68u, 0x656096dbu },
    { 552, 138u, 0xbafcc7f2u, 153u, 0x9f6fb795u },
    { 2136, 534u, 0xa3a8de85u, 563u, 0x84f28833u },
    { 1956, 489u, 0x9847cb37u, 518u, 0x6f4c8e32u },
    { 3504, 876u, 0xc80881fdu, 905u, 0xe90a3595u },
    { 600, 150u, 0x2f23d904u, 158u, 0x61b96bf2u },
    { 1956, 489u, 0x959d6baau, 504u, 0x4776f40au },
    { 924, 231u, 0x0fc344a8u, 246u, 0x5e68e82cu },
    { 852, 213u, 0x493eeb27u, 228u, 0xe9c9ae37u },
    { 840, 210u, 0x11ee4c5eu, 218u, 0xf08610f2u },
    { 3060, 765u, 0xc916d3f1u, 787u, 0x4e9f6b02u },
    { 1224, 306u, 0xd89f61c7u, 335u, 0x619e84d2u },
    { 2784, 696u, 0x84eca8d1u, 732u, 0x2e66852eu },
    { 228, 57u, 0x01ca5c15u, 72u, 0xabf18453u },
    { 864, 216u, 0x3b17bc59u, 238u, 0xcfcb46b9u },
    { 564, 141u, 0x43a25418u, 156u, 0x725f3f1bu },
    { 1104, 276u, 0x394e14ecu, 298u, 0xd5f0d857u },
    { 948, 237u, 0xdaf14527u, 266u, 0x5c0731dbu },
    { 4860, 1215u, 0x7c243106u, 1244u, 0x8b7f738fu },
    { 2124, 531u, 0x639ea24bu, 560u, 0x96973b3cu },
    { 324, 81u, 0xc5191b5eu, 96u, 0xca709cd6u },
    { 3060, 765u, 0x57949126u, 780u, 0x1abdf40au },
    { 1920, 480u, 0xe21604beu, 502u, 0x31f4f7e0u },
    { 1572, 393u, 0x05f50aa5u, 422u, 0x5365ef95u },
    { 1332, 333u, 0xeeaeebfbu, 362u, 0xb6e82667u },
    { 48, 12u, 0x88097f39u, 20u, 0x03c69785u },
    { 840, 210u, 0x3310cf0fu, 232u, 0x257b3080u },
    { 1104, 276u, 0x7944d9d2u, 291u, 0x515140a9u },
    { 408, 102u, 0xd306a3fau, 117u, 0x14bd85ccu },
    { 2016, 504u, 0x557e1837u, 519u, 0x562806f9u },
    { 4128, 1032u, 0x5b3304d1u, 1054u, 0x19beacb3u },
    { 900, 225u, 0x70e12172u, 247u, 0x26d33b14u },
    { 1140, 285u, 0x2bc28722u, 321u, 0x81fd1397u },
    { 1416, 354u, 0xba63b14fu, 362u, 0x5a79d545u },
    { 3684, 921u, 0x888c77afu, 943u, 0x96c0fa09u },
    { 1380, 345u, 0x55aeae5cu, 360u, 0x6780f219u },
    { 996, 249u, 0x8cef8099u, 285u, 0x1b01ce1bu },
    { 480, 120u, 0x2b3bb0dau, 142u, 0x5bf94145u },
    { 120, 30u, 0xbbf83430u, 38u, 0xf755519fu },
    { 2040, 510u, 0x35c66e24u, 518u, 0x6411231cu },
    { 1788, 447u, 0x83ead93bu, 476u, 0x0ba81118u },
    { 2004, 501u, 0xad9aafa3u, 509u, 0x9e382c5au },
    { 6924, 1731u, 0x4ffceee3u, 1781u, 0xd73f6a75u },
};

static void TestGpuAgainstJavaScript()
{
    const size_t cases = sizeof(kGpuReferences) / sizeof(kGpuReferences[0]);
    for (size_t i = 0; i < cases; ++i) {
        const GpuReference& reference = kGpuReferences[i];
        const std::vector<float> commands = MakeCommands(i);
        float m[9];
        MakeMatrix(i, m);
        const double scale_x = static_cast<double>(m[0]) * m[0] + static_cast<double>(m[1]) * m[1];
        const double scale_y = static_cast<double>(m[3]) * m[3] + static_cast<double>(m[4]) * m[4];

        gpu::PathState state;
        CHECK(gpu::FeedPath(state, commands.data(), commands.size(), 0,
            std::sqrt(scale_x > scale_y ? scale_x : scale_y)) == commands.size());

        const int size = gpu::HasFillPath(state) ? static_cast<int>(gpu::FillSize(state)) : -1;
        CHECK(size == reference.mesh_size);
        if (size != reference.mesh_size) {
            std::printf("  webgpu case %zu: mesh size %d, expected %d\n", i, size, reference.mesh_size);
        } else if (size >= 0) {
            std::vector<float> mesh(static_cast<size_t>(size));
            CHECK(gpu::FillMesh(state, mesh.data(), mesh.size()) == reference.index_count);
            const uint32_t hash = Fnv(mesh.data(), mesh.size());
            CHECK(hash == reference.mesh_hash);
            if (hash != reference.mesh_hash) {
                std::printf("  webgpu case %zu: mesh hash %08x, expected %08x\n", i, hash, reference.mesh_hash);
            }
        }

        std::vector<double> stroke;
        const bool uses_current = gpu::UsesCurrent(state, true);
        stroke.push_back(static_cast<double>(state.vertices.size() + (uses_current ? 1 : 0)));
        for (const std::vector<double>& path : state.vertices) {
            stroke.push_back(static_cast<double>(path.size()));
            stroke.insert(stroke.end(), path.begin(), path.end());
        }
        if (uses_current) {
            stroke.push_back(static_cast<double>(state.current.size()));
            stroke.insert(stroke.end(), state.current.begin(), state.current.end());
        }
        CHECK(stroke.size() == reference.stroke_length);
        const uint32_t stroke_hash = FnvBytes(stroke.data(), stroke.size() * sizeof(double));
        CHECK(stroke_hash == reference.stroke_hash);
        if (stroke_hash != reference.stroke_hash) {
            std::printf("  webgpu case %zu: path hash %08x, expected %08x\n", i, stroke_hash, reference.stroke_hash);
            std::printf("::error::webgpu case %zu: path hash %08x, expected %08x\n", i, stroke_hash, reference.stroke_hash);
        }
    }
}

// ---- 線の外周 ----------------------------------------------------------------------

// 経路 (x, y, 制御点なら 1 の並び) を 1 本持つ状態を作る
static PathState MakePath(const std::vector<double>& points)
{
    PathState state;
    state.current = points;
    return state;
}

static bool Near(const std::vector<double>& actual, const std::vector<double>& expected)
{
    if (actual.size() != expected.size()) {
        return false;
    }
    for (size_t i = 0; i < actual.size(); ++i) {
        if (!(std::fabs(actual[i] - expected[i]) <= 1e-9)) {
            return false;
        }
    }
    return true;
}

// 直線 1 本: 太さの分だけ両側へずらした四角形になる。端の指定が無ければ何も足さない
static void TestStrokeLine()
{
    PathState state = MakePath({ 0, 0, 0,  10, 0, 0 });
    CHECK(StrokeSize(state, 2, 2, 0, 1.0) == kTriangleSize * 3);
    CHECK(state.current.empty());
    CHECK(state.vertices.size() == 1);
    const std::vector<double> rectangle = {
        0, 2, 0,  10, 2, 0,  10, -2, 0,  0, -2, 0,  0, 2, 0
    };
    CHECK(state.vertices[0] == rectangle);

    // 続けて塗りのメッシュにできる (経路は空になる)
    std::vector<float> mesh(kTriangleSize * 3);
    CHECK(FillMesh(state, mesh.data(), mesh.size(), 0, 1, 0, 0, 1, 0, 0, 1, 1, 1, 1) == 9);
    CHECK(mesh[0] == 0.0f && mesh[1] == 2.0f);
    CHECK(mesh[17] == 10.0f && mesh[18] == 2.0f);
    CHECK(mesh[34] == 10.0f && mesh[35] == -2.0f);
    CHECK(state.vertices.empty());

    // 点が 1 つだけの経路は線にならない
    PathState single = MakePath({ 5, 5, 0 });
    CHECK(StrokeSize(single, 2, 2, 0, 1.0) == 0);
    CHECK(single.vertices.empty());

    PathState empty;
    CHECK(StrokeSize(empty, 2, 2, 1, 1.0) == 0);
}

// 直角に曲がる線のつなぎ目 (外側の角を埋める)。頂点の並ぶ向きは、線の外周と揃える
static void TestStrokeJoins()
{
    const std::vector<double> corner = { 0, 0, 0,  10, 0, 0,  10, 10, 0 };
    const std::vector<double> first  = { 0, 1, 0,  10, 1, 0,  10, -1, 0,  0, -1, 0,  0, 1, 0 };
    const std::vector<double> second = { 9, 0, 0,  9, 10, 0,  11, 10, 0,  11, 0, 0,  9, 0, 0 };

    // bevel: 角の点と、2 つの四角形の外側の点を結ぶ
    PathState bevel = MakePath(corner);
    StrokeSize(bevel, 1, 0, 0, 1.0);
    CHECK(bevel.vertices.size() == 3);
    if (bevel.vertices.size() == 3) {
        CHECK(bevel.vertices[0] == first);
        CHECK(Near(bevel.vertices[1], { 10, 0, 0,  11, 0, 0,  10, -1, 0 }));
        CHECK(bevel.vertices[2] == second);
    }

    // miter: 外側の 2 点を線の方向へ延ばした交点 (11, -1) まで埋める
    PathState miter = MakePath(corner);
    StrokeSize(miter, 1, 1, 0, 1.0, 3);
    CHECK(miter.vertices.size() == 3);
    if (miter.vertices.size() == 3) {
        CHECK(Near(miter.vertices[1], { 10, 0, 0,  11, 0, 0,  11, -1, 0,  10, -1, 0 }));
    }

    // miter: 直角の先端は太さの √2 倍。上限がそれより小さければ bevel になる
    PathState limited = MakePath(corner);
    StrokeSize(limited, 1, 1, 0, 1.0, 1.4);
    CHECK(limited.vertices.size() == 3 && limited.vertices[1].size() == 9);

    // round: 角の点を中心に、外側の 2 点の間を等分した扇形。大きく表示するほど細かい
    for (const double pixel_scale : { 1.0, 1000.0 }) {
        PathState round = MakePath(corner);
        StrokeSize(round, 1, 2, 0, pixel_scale);
        CHECK(round.vertices.size() == 3);
        if (round.vertices.size() != 3) {
            continue;
        }
        const std::vector<double>& join = round.vertices[1];
        CHECK(pixel_scale > 1 ? join.size() > 30 : join.size() == 30);
        CHECK(join[0] == 10 && join[1] == 0);
        CHECK(std::fabs(join[3] - 11) <= 1e-9 && std::fabs(join[4]) <= 1e-9);
        CHECK(std::fabs(join[join.size() - 3] - 10) <= 1e-9 && std::fabs(join[join.size() - 2] + 1) <= 1e-9);
        // 途中の点も、角から太さの分だけ離れている
        for (size_t i = 3; i < join.size(); i += 3) {
            CHECK(std::fabs(std::hypot(join[i] - 10, join[i + 1]) - 1) <= 1e-9);
        }
    }

    // まっすぐ続く線には、縁の隙間をふさぐ細い帯だけを足す (拡大率が分からなければ足さない)
    const std::vector<double> line = { 0, 0, 0,  10, 0, 0,  20, 0, 0 };
    PathState straight = MakePath(line);
    StrokeSize(straight, 1, 1, 0, 1.0);
    CHECK(straight.vertices.size() == 3);
    if (straight.vertices.size() == 3) {
        const std::vector<double>& strip = straight.vertices[1];
        CHECK(strip.size() == 12);
        for (size_t i = 0; i < strip.size(); i += 3) {
            CHECK(std::fabs(std::fabs(strip[i] - 10) - 0.05) <= 1e-9);
            CHECK(std::fabs(std::fabs(strip[i + 1]) - 1) <= 1e-9);
        }
    }
    PathState unknown = MakePath(line);
    StrokeSize(unknown, 1, 1, 0, 0.0);
    CHECK(unknown.vertices.size() == 2);

    // 閉じた経路は、始点にもつなぎ目ができる (端は足さない)
    PathState closed = MakePath({ 0, 0, 0,  10, 0, 0,  10, 10, 0,  0, 10, 0,  0, 0, 0 });
    StrokeSize(closed, 1, 0, 2, 1.0);
    CHECK(closed.vertices.size() == 8);   // 四角形 4 + つなぎ目 4
}

// 線の端
static void TestStrokeCaps()
{
    // square: 端の点から線の向きへ、太さの半分だけ張り出す
    PathState square = MakePath({ 0, 0, 0,  10, 0, 0 });
    StrokeSize(square, 2, 2, 2, 1.0);
    CHECK(square.vertices.size() == 3);
    if (square.vertices.size() == 3) {
        CHECK(Near(square.vertices[0], {
            -2, -2, 0,  -2, 2, 0,  0, 2, 0,  -2, -2, 0,  0, 2, 0,  0, -2, 0
        }));
        CHECK(Near(square.vertices[2], {
            12, 2, 0,  12, -2, 0,  10, -2, 0,  12, 2, 0,  10, -2, 0,  10, 2, 0
        }));
    }

    // round: 端の点を中心にした半円。大きく表示するほど細かい
    size_t previous = 0;
    for (const double pixel_scale : { 1.0, 100.0 }) {
        PathState round = MakePath({ 0, 0, 0,  10, 0, 0 });
        StrokeSize(round, 2, 2, 1, pixel_scale);
        CHECK(round.vertices.size() == 3);
        if (round.vertices.size() != 3) {
            continue;
        }
        const std::vector<double>& head = round.vertices[0];
        const std::vector<double>& tail = round.vertices[2];
        CHECK(head.size() == tail.size() && head.size() > previous);
        previous = head.size();
        for (size_t i = 0; i < head.size() && i < tail.size(); i += 3) {
            CHECK(std::fabs(std::hypot(head[i], head[i + 1]) - 2) <= 1e-9);
            CHECK(head[i] <= 1e-9);          // 線の外側 (x <= 0) へ張り出す
            CHECK(std::fabs(std::hypot(tail[i] - 10, tail[i + 1]) - 2) <= 1e-9);
            CHECK(tail[i] >= 10 - 1e-9);
        }
    }

    // 長さ 0 の直線は、太さ 0 の四角形になる (値が無くならない)
    PathState zero = MakePath({ 3, 4, 0,  3, 4, 0 });
    CHECK(StrokeSize(zero, 2, 2, 0, 1.0) == kTriangleSize * 3);
    CHECK(zero.vertices[0] == std::vector<double>({ 3, 4, 0,  3, 4, 0,  3, 4, 0,  3, 4, 0,  3, 4, 0 }));
}

// 曲線: 画面上の大きさに応じた数に分け、左側を順に、右側を逆順にたどる輪郭になる
static void TestStrokeCurve()
{
    // 拡大率が分からないとき (0) は 5 回 (32 区間) に分ける
    PathState state = MakePath({ 0, 0, 0,  10, 0, 1,  10, 10, 0 });
    StrokeSize(state, 1, 2, 0, 0.0);
    CHECK(state.vertices.size() == 1);
    if (state.vertices.size() == 1) {
        const std::vector<double>& outline = state.vertices[0];
        CHECK(outline.size() == 6 + 12 * 32);
        // 始点は進む向き (+x) の左へ、終点は進む向き (+y) の左へずれる
        CHECK(outline[0] == 0 && outline[1] == 1);
        CHECK(outline[3 * 64] == 9 && outline[3 * 64 + 1] == 10);
        // 右側は終点から始点へ戻る
        CHECK(outline[3 * 65] == 11 && outline[3 * 65 + 1] == 10);
        CHECK(outline[outline.size() - 3] == 0 && outline[outline.size() - 2] == -1);
    }

    // 小さく表示するときは分けない
    PathState small = MakePath({ 0, 0, 0,  10, 0, 1,  10, 10, 0 });
    StrokeSize(small, 1, 2, 0, 0.001);
    CHECK(small.vertices.size() == 1);
    if (small.vertices.size() == 1) {
        CHECK(small.vertices[0].size() == 6 + 12);
    }
}

// 線のメッシュの基準値: 入力の長さ、メッシュの要素数、頂点数、メッシュのハッシュ値。
// 入力は TestAgainstJavaScript と同じ並び (MakeCommands / MakeMatrix)。
// Next2D Player (WebGL) の JavaScript で求めた値。
// 三角関数を使う場合 (丸いつなぎ目、丸い端) は、処理系で最後の桁が変わりうるので、ハッシュ値は
// 持たない (0)。代わりに、座標に重みを付けた合計 (PositionSum) が、丸めの差の範囲で合うことを見る。
struct StrokeReference {
    uint32_t command_length;
    uint32_t mesh_size;
    uint32_t index_count;
    uint32_t mesh_hash;
    double position_sum;
};

static const StrokeReference kStrokeReferences[] = {
    { 171u, 128520u, 7560u, 0xeb7a5cbfu, 5793959.1364233345 },
    { 59u, 22899u, 1347u, 0x47b44846u, 13984.702997379005 },
    { 138u, 466752u, 27456u, 0x00000000u, 102418088.47635382 },
    { 185u, 466701u, 27453u, 0x00000000u, 25483953.961193196 },
    { 67u, 144024u, 8472u, 0x00000000u, 1724491.5036589317 },
    { 23u, 58140u, 3420u, 0x00000000u, 10751403.829322696 },
    { 44u, 19380u, 1140u, 0x4e4f5badu, 941600.5334044397 },
    { 194u, 179214u, 10542u, 0xc41de512u, 1160448.2107801537 },
    { 116u, 253113u, 14889u, 0x00000000u, 38789257.33095735 },
    { 130u, 339048u, 19944u, 0xa51090bdu, 14365468.060111511 },
    { 32u, 56304u, 3312u, 0x0620c277u, 111431.80587417772 },
    { 77u, 473331u, 27843u, 0x00000000u, 109136099.32576858 },
    { 104u, 79203u, 4659u, 0x00000000u, 3194681.2358759083 },
    { 84u, 60486u, 3558u, 0x00000000u, 360579.40714609274 },
    { 33u, 112557u, 6621u, 0x00000000u, 25336070.17425716 },
    { 109u, 313905u, 18465u, 0xc3be446du, 15288650.789629424 },
    { 102u, 126072u, 7416u, 0x7b60506bu, 315393.080112727 },
    { 133u, 584868u, 34404u, 0x00000000u, 100891129.6076058 },
    { 43u, 24888u, 1464u, 0x9d16a326u, 959389.8633616269 },
    { 111u, 73338u, 4314u, 0x11fea990u, 423027.17410829477 },
    { 30u, 97155u, 5715u, 0x00000000u, 14877568.018865287 },
    { 72u, 92259u, 5427u, 0x00000000u, 5307286.534702055 },
    { 77u, 93687u, 5511u, 0x00000000u, 259904.65147537156 },
    { 124u, 1049886u, 61758u, 0x00000000u, 153020324.41113704 },
    { 161u, 113781u, 6693u, 0xa76e17e6u, 6706075.801388517 },
    { 66u, 43758u, 2574u, 0x76f4d795u, 27105.484265016858 },
    { 120u, 378675u, 22275u, 0x00000000u, 73833784.02926095 },
    { 115u, 269535u, 15855u, 0x09c7301bu, 13903869.25002741 },
    { 128u, 132396u, 7788u, 0x5ee85de4u, 885045.63671768 },
    { 62u, 202317u, 11901u, 0x00000000u, 44015754.12956107 },
    { 17u, 8007u, 471u, 0x00000000u, 264922.71930891275 },
    { 55u, 56304u, 3312u, 0x00000000u, 557299.5199315473 },
    { 50u, 160650u, 9450u, 0x00000000u, 29246638.21779391 },
    { 32u, 51204u, 3012u, 0x07598075u, 1819962.4533842802 },
    { 94u, 171003u, 10059u, 0x59d7a9f0u, 420489.3127686088 },
    { 89u, 865980u, 50940u, 0x00000000u, 177368370.02292013 },
    { 122u, 78744u, 4632u, 0xe7178f6bu, 3101981.9482152117 },
    { 171u, 112404u, 6612u, 0x70f0cea8u, 176484.00537848924 },
    { 59u, 146013u, 8589u, 0x00000000u, 32582244.80479157 },
    { 150u, 411876u, 24228u, 0x00000000u, 20023705.15898074 },
    { 43u, 122604u, 7212u, 0x00000000u, 1050877.07372787 },
    { 91u, 242913u, 14289u, 0x00000000u, 29831734.746322826 },
    { 66u, 36159u, 2127u, 0xa4c22876u, 1403581.2530026734 },
    { 23u, 27591u, 1623u, 0x44a78626u, 42160.2979256541 },
    { 121u, 331704u, 19512u, 0x00000000u, 51250747.87482069 },
    { 79u, 162996u, 9588u, 0xd068a281u, 6783325.264822074 },
    { 85u, 181509u, 10677u, 0x951476f9u, 1655409.3007770975 },
    { 179u, 1506387u, 88611u, 0x00000000u, 309504296.2987268 },
};

// NaN は 1 つの表現にそろえてから数える (符号などが処理系で違う)
static uint32_t FnvCanonical(const float* data, size_t length)
{
    std::vector<uint32_t> words(length);
    for (size_t i = 0; i < length; ++i) {
        if (data[i] != data[i]) {
            words[i] = 0x7fc00000u;
        } else {
            std::memcpy(&words[i], &data[i], sizeof(uint32_t));
        }
    }
    return FnvBytes(words.data(), length * sizeof(uint32_t));
}

// 頂点の座標の絶対値に、順番で決まる重み (1 - 7) を付けた合計。stride は頂点 1 つの要素数
static double PositionSum(const std::vector<float>& mesh, size_t stride)
{
    double sum = 0;
    for (size_t i = 0, vertex = 0; i + 1 < mesh.size(); i += stride, ++vertex) {
        sum += static_cast<double>(vertex % 7 + 1)
            * (std::fabs(static_cast<double>(mesh[i])) + std::fabs(static_cast<double>(mesh[i + 1])));
    }
    return sum;
}

static bool NearSum(double actual, double expected)
{
    return std::fabs(actual - expected) <= expected * 1e-7;
}

// とがった角の上限 (i 番目の入力で使う値)
static const double kMiterLimits[] = { 0, 1.5, 3, 8, 255 };

static void TestStrokeAgainstJavaScript()
{
    const double thicknesses[] = { 0.5, 1, 2.5, 10 };
    const size_t cases = sizeof(kStrokeReferences) / sizeof(kStrokeReferences[0]);
    for (size_t i = 0; i < cases; ++i) {
        const StrokeReference& reference = kStrokeReferences[i];
        const std::vector<float> commands = MakeCommands(i);
        CHECK(commands.size() == reference.command_length);

        float m[9];
        MakeMatrix(i, m);
        const float color[4] = {
            static_cast<float>(static_cast<double>(i % 5) / 4), 0.5f, 1.0f,
            static_cast<float>(static_cast<double>(i % 3 + 1) / 3)
        };
        const double width = 1920, height = 1080;
        const double scale_x = static_cast<double>(m[0]) * m[0] + static_cast<double>(m[1]) * m[1];
        const double scale_y = static_cast<double>(m[3]) * m[3] + static_cast<double>(m[4]) * m[4];
        const double pixel_x = std::sqrt(scale_x);
        const double pixel_y = std::sqrt(scale_y);
        const int joints = static_cast<int>(i % 3);
        const int caps = static_cast<int>(i / 3 % 3);

        PathState state;
        CHECK(FeedPath(state, commands.data(), commands.size(), 0, scale_x > scale_y ? scale_x : scale_y) == commands.size());
        const size_t size = StrokeSize(state, thicknesses[i % 4] / 2, joints, caps,
            pixel_x > pixel_y ? pixel_x : pixel_y, kMiterLimits[i % 5]);
        CHECK(size == reference.mesh_size);
        if (size != reference.mesh_size) {
            std::printf("  stroke case %zu: mesh size %zu, expected %u\n", i, size, reference.mesh_size);
            std::printf("::error::stroke case %zu: mesh size %zu, expected %u\n", i, size, reference.mesh_size);
            continue;
        }
        std::vector<float> mesh(size);
        const size_t index_count = FillMesh(state, mesh.data(), mesh.size(), 0,
            static_cast<float>(m[0] / width), static_cast<float>(m[1] / height),
            static_cast<float>(m[3] / width), static_cast<float>(m[4] / height),
            static_cast<float>(m[6] / width), static_cast<float>(m[7] / height),
            color[0], color[1], color[2], color[3]);
        CHECK(index_count == reference.index_count);
        CHECK(NearSum(PositionSum(mesh, kVertexSize), reference.position_sum));
        if (reference.mesh_hash == 0) {
            continue;
        }
        const uint32_t hash = FnvCanonical(mesh.data(), mesh.size());
        CHECK(hash == reference.mesh_hash);
        if (hash != reference.mesh_hash) {
            std::printf("  stroke case %zu: mesh hash %08x, expected %08x\n", i, hash, reference.mesh_hash);
            std::printf("::error::stroke case %zu: mesh hash %08x, expected %08x\n", i, hash, reference.mesh_hash);
        }
    }
}

// ---- 線の外周 (WebGPU 版) -----------------------------------------------------------

static gpu::PathState MakeGpuPath(const std::vector<double>& points)
{
    gpu::PathState state;
    state.current = points;
    return state;
}

// 外周は WebGL 版と同じ計算。描く線が無ければ経路に触らない
static void TestGpuStrokeLine()
{
    const std::vector<double> corner = { 0, 0, 0,  10, 0, 1,  10, 10, 0,  0, 10, 0 };
    for (int joints = 0; joints < 3; ++joints) {
        for (int caps = 0; caps < 3; ++caps) {
            PathState webgl = MakePath(corner);
            gpu::PathState webgpu = MakeGpuPath(corner);
            const size_t size = StrokeSize(webgl, 2, joints, caps, 3.0, 4);
            CHECK(gpu::StrokeSize(webgpu, 2, joints, caps, 3.0, 4) / gpu::kTriangleSize == size / kTriangleSize);
            CHECK(webgpu.vertices == webgl.vertices);
            CHECK(webgpu.current.empty());
        }
    }

    // 塗りのメッシュにできる。flat なら曲線用の係数はすべて 0.5
    gpu::PathState state = MakeGpuPath({ 0, 0, 0,  10, 0, 0 });
    CHECK(gpu::StrokeSize(state, 2, 2, 0, 1.0) == gpu::kTriangleSize * 3);
    std::vector<float> mesh(gpu::kTriangleSize * 3);
    CHECK(gpu::FillMesh(state, mesh.data(), mesh.size(), true) == 9);
    CHECK(mesh[0] == 0.0f && mesh[1] == 2.0f && mesh[2] == 0.5f && mesh[3] == 0.5f);
    CHECK(mesh[4] == 10.0f && mesh[5] == 2.0f);
    CHECK(mesh[8] == 10.0f && mesh[9] == -2.0f);

    // 点が 1 つだけの経路は線にならず、経路はそのまま残る
    gpu::PathState single = MakeGpuPath({ 5, 5, 0 });
    CHECK(gpu::StrokeSize(single, 2, 2, 0, 1.0) == 0);
    CHECK(single.current.size() == 3);
    CHECK(single.vertices.empty());

    // 確定した経路と書きかけの経路の両方を線にする
    gpu::PathState two;
    two.vertices.push_back({ 0, 0, 0,  10, 0, 0 });
    two.current = { 0, 5, 0,  10, 5, 0 };
    CHECK(gpu::StrokeSize(two, 1, 1, 0, 1.0) == gpu::kTriangleSize * 6);
    CHECK(two.vertices.size() == 2);
    CHECK(two.current.empty());
}

// グラデーションや画像で描く線 (flat): 線の中心の曲線を分けてから外周を求める
static void TestGpuFlattenCurves()
{
    const std::vector<double> curve = { 0, 0, 0,  50, 80, 1,  100, 0, 0,  120, 0, 0 };
    CHECK(gpu::FlattenCurves(curve, 5, 0.0001) == curve);   // 小さく表示するときは分けない

    const std::vector<double> path = gpu::FlattenCurves(curve, 5, 1.0);
    CHECK(path.size() > curve.size());
    CHECK((path.size() - 6) % 6 == 0);
    CHECK(gpu::FlattenCurves(curve, 5, 4.0).size() > path.size());
    CHECK(gpu::FlattenCurves(curve, 5, 1e9).size() == 6 + 6 * 64);   // 分ける数には上限がある
    // 分けた後の通過点も、元の曲線の上にある (この曲線では x = 100t、y = 160t(1 - t))
    for (size_t i = 3; i + 3 < path.size(); i += 3) {
        const double t = path[i] / 100;
        CHECK(path[i + 2] != 0.0 || std::fabs(path[i + 1] - 160 * t * (1 - t)) <= 1e-9);
    }

    gpu::PathState normal = MakeGpuPath(curve);
    gpu::PathState flat = MakeGpuPath(curve);
    CHECK(gpu::StrokeSize(flat, 5, 2, 0, 1.0, 3, true) > gpu::StrokeSize(normal, 5, 2, 0, 1.0, 3));
}

// 曲線: 輪郭の右側は、各区間の始点が前の区間の終点と同じ値になる
static void TestGpuStrokeCurve()
{
    gpu::PathState state = MakeGpuPath({ 0, 0, 0,  50, 80, 1,  100, 0, 0 });
    const size_t size = gpu::StrokeSize(state, 3, 1, 0, 4.0);
    CHECK(size > 0);
    CHECK(state.vertices.size() == 1);
    const std::vector<double>& outline = state.vertices[0];
    // 点の数は 2 + 4 * 区間数。制御点と通過点が交互に並ぶ
    const size_t points = outline.size() / 3;
    CHECK(points >= 6 && (points - 2) % 4 == 0);
    CHECK(size == (points - 2) * gpu::kTriangleSize);
    for (size_t idx = 0; idx < points; ++idx) {
        const size_t half = points / 2;
        const size_t local = idx < half ? idx : idx - half;
        CHECK(outline[idx * 3 + 2] == (local % 2 == 1 ? 1.0 : 0.0));
    }
}

// Next2D Player (WebGPU) の JavaScript で求めた値。前半は単色の線、flat_ はグラデーションや画像で描く線。
// 三角関数を使う場合 (丸いつなぎ目、丸い端) は、ハッシュ値を持たない (0)。
struct GpuStrokeReference {
    uint32_t command_length;
    uint32_t mesh_size;
    uint32_t index_count;
    uint32_t mesh_hash;
    double position_sum;
    uint32_t flat_size;
    uint32_t flat_index_count;
    uint32_t flat_hash;
    double flat_position_sum;
};

static const GpuStrokeReference kGpuStrokeReferences[] = {
    { 171u, 32508u, 8127u, 0xe9d8d9beu, 6389401.8846509475,
      23724u, 5931u, 0xdbcbee26u, 4687663.989401544 },
    { 59u, 5388u, 1347u, 0xaf7cbbe0u, 13984.702997379005,
      4500u, 1125u, 0xec27cf43u, 13013.174391936045 },
    { 138u, 113424u, 28356u, 0x00000000u, 107882822.93163423,
      184656u, 46164u, 0x00000000u, 166431396.98698947 },
    { 185u, 115980u, 28995u, 0x00000000u, 26737633.677294478,
      208884u, 52221u, 0x00000000u, 46832032.4064891 },
    { 67u, 36132u, 9033u, 0x00000000u, 1793025.0223528359,
      56436u, 14109u, 0x00000000u, 3207785.2564084916 },
    { 23u, 13680u, 3420u, 0x00000000u, 10751411.392172933,
      62880u, 15720u, 0x00000000u, 48671554.55273663 },
    { 44u, 4656u, 1164u, 0x7b0a93beu, 1004028.9336182773,
      5664u, 1416u, 0x66611b32u, 1234108.0992830098 },
    { 194u, 44412u, 11103u, 0x33d9c0a2u, 1197656.632478382,
      40716u, 10179u, 0x485fd757u, 1459149.3715460482 },
    { 116u, 61788u, 15447u, 0x00000000u, 40527618.99198458,
      110412u, 27603u, 0x00000000u, 70520034.31284781 },
    { 130u, 89292u, 22323u, 0x8858681du, 17061539.14814651,
      146508u, 36627u, 0xb1bd1710u, 26640934.41180974 },
    { 32u, 14400u, 3600u, 0x9a6330d9u, 116686.09851513966,
      18696u, 4674u, 0x5f0b4be4u, 160237.41460592835 },
    { 77u, 112224u, 28056u, 0x00000000u, 108763767.04647014,
      567888u, 141972u, 0x00000000u, 416626296.82244706 },
    { 104u, 21828u, 5457u, 0x00000000u, 3980885.2050393596,
      14748u, 3687u, 0x00000000u, 2938455.5998081267 },
    { 84u, 14796u, 3699u, 0x00000000u, 400391.88316645916,
      11676u, 2919u, 0x00000000u, 557214.1459412139 },
    { 33u, 28836u, 7209u, 0x00000000u, 28033132.676075518,
      56508u, 14127u, 0x00000000u, 50598928.62299675 },
    { 109u, 78336u, 19584u, 0xc61c0cebu, 16038561.035269974,
      128424u, 32106u, 0xafffc139u, 25402218.960940465 },
    { 102u, 30816u, 7704u, 0x18731cd4u, 322686.64442586654,
      34104u, 8526u, 0xb01d5cebu, 447386.41554081533 },
    { 133u, 139164u, 34791u, 0x00000000u, 102877438.64939368,
      650268u, 162567u, 0x00000000u, 483768509.1975615 },
    { 43u, 5916u, 1479u, 0x583fbe8bu, 978181.4926432669,
      4668u, 1167u, 0x5bec32efu, 773303.2419675067 },
    { 111u, 20076u, 5019u, 0xf3a5b3edu, 482085.1997491298,
      16092u, 4023u, 0x22e13b45u, 522847.46224366757 },
    { 30u, 22860u, 5715u, 0x00000000u, 14877570.983139753,
      27540u, 6885u, 0x00000000u, 17950022.484054804 },
    { 72u, 24228u, 6057u, 0x00000000u, 6115957.277402811,
      31716u, 7929u, 0x00000000u, 8349992.4580690265 },
    { 77u, 23184u, 5796u, 0x00000000u, 279683.8557225382,
      29928u, 7482u, 0x00000000u, 410215.941920961 },
    { 124u, 248520u, 62130u, 0x00000000u, 153796432.40630308,
      897168u, 224292u, 0x00000000u, 570651654.9651463 },
    { 161u, 33564u, 8391u, 0x7f566827u, 8308874.653770946,
      30564u, 7641u, 0xd9d29ddbu, 7726766.193592044 },
    { 66u, 10404u, 2601u, 0xad0536ecu, 27428.427824741695,
      5556u, 1389u, 0xb0c2a65fu, 16348.322169210063 },
    { 120u, 90180u, 22545u, 0x00000000u, 73944740.15971753,
      168876u, 42219u, 0x00000000u, 135433947.5645585 },
    { 115u, 65352u, 16338u, 0x923ae7d0u, 14607533.890914321,
      141480u, 35370u, 0x9d1fee5eu, 28682167.00353665 },
    { 128u, 32304u, 8076u, 0x5ac3b7dau, 899377.1569028278,
      46440u, 11610u, 0xcfe0bf92u, 1648067.3950138777 },
    { 62u, 50592u, 12648u, 0x00000000u, 47989031.08865553,
      329880u, 82470u, 0x00000000u, 284778814.3448171 },
    { 17u, 1884u, 471u, 0x00000000u, 264922.71930891275,
      1044u, 261u, 0x00000000u, 156489.62228035927 },
    { 55u, 17916u, 4479u, 0x00000000u, 629888.1383887697,
      16620u, 4155u, 0x00000000u, 793055.8143225834 },
    { 50u, 38808u, 9702u, 0x00000000u, 30003313.434972614,
      59016u, 14754u, 0x00000000u, 45409318.25706023 },
    { 32u, 12048u, 3012u, 0xabbe838fu, 1819962.0845907927,
      15024u, 3756u, 0xc67b1bc6u, 2336701.8679942116 },
    { 94u, 43476u, 10869u, 0xdcf204c3u, 443357.4267754619,
      58548u, 14637u, 0x3fcd35dcu, 634241.293543692 },
    { 89u, 207420u, 51855u, 0x00000000u, 179517289.6075666,
      859500u, 214875u, 0x00000000u, 665734461.3001978 },
    { 122u, 21312u, 5328u, 0x87088848u, 3752965.298646883,
      17688u, 4422u, 0xfcd179f4u, 2834708.237727262 },
    { 171u, 30792u, 7698u, 0x94351016u, 201512.94645340383,
      15768u, 3942u, 0x42fb4bc6u, 222946.65086129296 },
    { 59u, 36732u, 9183u, 0x00000000u, 34540918.56587076,
      61908u, 15477u, 0x00000000u, 55623614.12408131 },
    { 150u, 103476u, 25869u, 0x00000000u, 21578838.06034378,
      170268u, 42567u, 0x00000000u, 35559298.54282129 },
    { 43u, 28788u, 7197u, 0x00000000u, 1061725.9718855126,
      45396u, 11349u, 0x00000000u, 1740233.3272142494 },
    { 91u, 58116u, 14529u, 0x00000000u, 30121841.76097384,
      498396u, 124599u, 0x00000000u, 257777089.96799448 },
    { 66u, 11244u, 2811u, 0x82a74ac9u, 2071676.4699050933,
      9300u, 2325u, 0xa6500ff7u, 1557417.0182373524 },
    { 23u, 6576u, 1644u, 0x9b8be53au, 43153.37866292801,
      3456u, 864u, 0xfbd9b873u, 23065.01239799708 },
    { 121u, 79236u, 19809u, 0x00000000u, 51655387.76691022,
      151788u, 37947u, 0x00000000u, 96979103.4189771 },
    { 79u, 40452u, 10113u, 0x5a1391f3u, 7074588.076109738,
      73188u, 18297u, 0x5d452d30u, 12919786.609882087 },
    { 85u, 40980u, 10245u, 0x81968dd1u, 1603821.5350507533,
      60972u, 15243u, 0xe750cfbcu, 2726285.8066833415 },
    { 179u, 358092u, 89523u, 0x00000000u, 308941864.6895232,
      1406148u, 351537u, 0x00000000u, 1072400856.3296926 },
};

static void TestGpuStrokeAgainstJavaScript()
{
    const double thicknesses[] = { 0.5, 1, 2.5, 10 };
    const size_t cases = sizeof(kGpuStrokeReferences) / sizeof(kGpuStrokeReferences[0]);
    for (size_t i = 0; i < cases; ++i) {
        const GpuStrokeReference& reference = kGpuStrokeReferences[i];
        const std::vector<float> commands = MakeCommands(i);
        CHECK(commands.size() == reference.command_length);

        float m[9];
        MakeMatrix(i, m);
        const double scale_x = std::sqrt(static_cast<double>(m[0]) * m[0] + static_cast<double>(m[1]) * m[1]);
        const double scale_y = std::sqrt(static_cast<double>(m[3]) * m[3] + static_cast<double>(m[4]) * m[4]);
        const double pixel_scale = scale_x > scale_y ? scale_x : scale_y;
        const int joints = static_cast<int>(i % 3);
        const int caps = static_cast<int>(i / 3 % 3);

        for (const bool flat : { false, true }) {
            const uint32_t expected_size = flat ? reference.flat_size : reference.mesh_size;
            const uint32_t expected_hash = flat ? reference.flat_hash : reference.mesh_hash;

            gpu::PathState state;
            CHECK(gpu::FeedPath(state, commands.data(), commands.size(), 0, pixel_scale) == commands.size());
            const size_t size = gpu::StrokeSize(state, thicknesses[i % 4] / 2, joints, caps, pixel_scale,
                kMiterLimits[i % 5], flat);
            CHECK(size == expected_size);
            if (size != expected_size) {
                std::printf("::error::webgpu stroke case %zu (flat %d): mesh size %zu, expected %u\n",
                    i, flat ? 1 : 0, size, expected_size);
                continue;
            }
            std::vector<float> mesh(size);
            CHECK(gpu::FillMesh(state, mesh.data(), mesh.size(), flat)
                == (flat ? reference.flat_index_count : reference.index_count));
            CHECK(NearSum(PositionSum(mesh, gpu::kVertexSize),
                flat ? reference.flat_position_sum : reference.position_sum));
            if (expected_hash == 0) {
                continue;
            }
            const uint32_t hash = FnvCanonical(mesh.data(), mesh.size());
            CHECK(hash == expected_hash);
            if (hash != expected_hash) {
                std::printf("::error::webgpu stroke case %zu (flat %d): mesh hash %08x, expected %08x\n",
                    i, flat ? 1 : 0, hash, expected_hash);
            }
        }
    }
}

// ---- 描画データのハッシュ値 ----------------------------------------------------------

// Next2D Player (display の DisplayObjectGenerateHashService) の JavaScript で求めた値。
// player のテストも同じ値で確かめている。
static void TestHash()
{
    auto ramp = [](size_t length) {
        std::vector<float> data(length);
        for (size_t i = 0; i < length; ++i) {
            data[i] = static_cast<float>(static_cast<double>(i) * 0.375 - 100);
        }
        return data;
    };
    auto hash = [](const std::vector<float>& data) {
        return HashFloat32(data.data(), data.size());
    };

    CHECK(HashFloat32(nullptr, 0) == 6141092u);
    CHECK(hash({ 0.0f }) == 15990438u);
    CHECK(hash({ 0.0f, 0.0f }) == 9344940u);
    CHECK(hash({ 1.5f, -2.25f, 3.0f }) == 7875761u);
    CHECK(hash({ -1.5f, 2.25f, 3.0f }) == 10177548u);
    CHECK(hash(ramp(4)) == 16577691u);
    CHECK(hash(ramp(5)) == 5381896u);
    CHECK(hash(ramp(7)) == 11206304u);
    CHECK(hash(ramp(1000)) == 3711294u);
    CHECK(hash(ramp(4097)) == 15450031u);
}

int main()
{
    TestFeedPath();
    TestFinalizePaths();
    TestTriangleMesh();
    TestCurveMesh();
    TestCubicSubdivision();
    TestAgainstJavaScript();
    TestGpuPath();
    TestGpuCurveMesh();
    TestGpuArc();
    TestGpuAgainstJavaScript();
    TestStrokeLine();
    TestStrokeJoins();
    TestStrokeCaps();
    TestStrokeCurve();
    TestStrokeAgainstJavaScript();
    TestGpuStrokeLine();
    TestGpuFlattenCurves();
    TestGpuStrokeCurve();
    TestGpuStrokeAgainstJavaScript();
    TestHash();
    if (g_failed) {
        std::printf("%d check(s) failed\n", g_failed);
        // 結果が食い違うのは、たいてい積和の融合 (FMA) が入ったとき。原因を切り分ける情報を出す
        const char* arch =
#if defined(__aarch64__) || defined(_M_ARM64)
            "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
            "x64";
#else
            "other";
#endif
        const char* compiler =
#if defined(__VERSION__)
            __VERSION__;
#elif defined(_MSC_FULL_VER)
            "msvc";
#else
            "unknown";
#endif
        int fast_fma = 0;
#if defined(__FP_FAST_FMA) || defined(__FMA__)
        fast_fma = 1;
#endif
        // 融合されていれば 0 以外になる (a * b を丸めてから引くと 0)
        volatile double a = 1.0 + 0x1p-30, b = 1.0 - 0x1p-30;
        const double product = a * b;
        const double residual = a * b - product;
        std::printf("::error::%d check(s) failed (%s, %s, fma available %d, contraction residual %g)\n",
            g_failed, arch, compiler, fast_fma, residual);
        return 1;
    }
    std::printf("shape accelerator tests passed\n");
    return 0;
}
