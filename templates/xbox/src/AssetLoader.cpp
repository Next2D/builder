#include "AssetLoader.h"
#include "platform/AssetIntegrity.h"
#include "EmbeddedAssets.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <sstream>

namespace fs = std::filesystem;

namespace next2d {

AssetLoader::AssetLoader(std::string root)
    : root_(std::move(root))
{
}

std::string AssetLoader::RelativeKey(const std::string& url) const
{
    // 先頭の "/" や "./"、絶対 URL のオリジンを剥がして assets/app 基準の相対パスにする。
    // 埋め込み pak のキー(フォワードスラッシュ相対)と一致させるためのもの。
    std::string path = url;

    // スキーム付き (file://, http://localhost/...) はパス部だけ取り出す
    const auto scheme = path.find("://");
    if (scheme != std::string::npos) {
        const auto slash = path.find('/', scheme + 3);
        path = (slash != std::string::npos) ? path.substr(slash) : "/";
    }

    // クエリ/ハッシュ除去
    const auto q = path.find_first_of("?#");
    if (q != std::string::npos) {
        path = path.substr(0, q);
    }

    while (!path.empty() && (path.front() == '/' || path.front() == '\\')) {
        path.erase(path.begin());
    }
    if (path.rfind("./", 0) == 0) {
        path = path.substr(2);
    }

    // バックスラッシュはフォワードスラッシュへ正規化 (pak キーと一致させる)。
    for (char& c : path) {
        if (c == '\\') c = '/';
    }
    return path;
}

std::string AssetLoader::Resolve(const std::string& url) const
{
    return (fs::path(root_) / RelativeKey(url)).string();
}

// base64 デコード (data: URI 用)。Image.cpp の同等実装と同じ仕様。
static bool DecodeBase64(const std::string& in, std::vector<uint8_t>* out)
{
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    out->clear();
    out->reserve(in.size() / 4 * 3);
    int buf = 0, bits = 0;
    for (char c : in) {
        if (c == '=' || c == '\r' || c == '\n' || c == ' ') continue;
        const int v = val(c);
        if (v < 0) return false;
        buf = buf << 6 | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out->push_back(static_cast<uint8_t>(buf >> bits & 0xFF));
        }
    }
    return true;
}

// data: URI を「%xx」percent-decode する (base64 でない稀なケース用)。
static std::vector<uint8_t> PercentDecode(const std::string& in)
{
    std::vector<uint8_t> out;
    out.reserve(in.size());
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            const int hi = hex(in[i + 1]);
            const int lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<uint8_t>(hi << 4 | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(static_cast<uint8_t>(in[i]));
    }
    return out;
}

std::optional<std::vector<uint8_t>> AssetLoader::ReadBinary(const std::string& url) const
{
    // data: URI (Vite の ?inline はアセットを data:<mime>;base64,<payload> に埋め込む)。
    // サウンドを ?inline で取り込むゲームでは、音源の実体が data URI になる。画像は Image.cpp が
    // 対応済みだが、音声 (new Audio / Sound の XHR fetch) もこの ReadBinary を通るので
    // ここで一括デコードする。未対応だと data: をファイルパス扱いして開けず、全 SFX/BGM が
    // 無音になる (XAudio2 の可否とは無関係に実機でも無音)。
    if (url.rfind("data:", 0) == 0) {
        const auto comma = url.find(',');
        if (comma == std::string::npos) {
            return std::nullopt;
        }
        const std::string meta = url.substr(5, comma - 5);  // 例: "audio/mpeg;base64"
        const std::string payload = url.substr(comma + 1);
        if (meta.find("base64") != std::string::npos) {
            std::vector<uint8_t> out;
            if (!DecodeBase64(payload, &out)) {
                return std::nullopt;
            }
            return out;
        }
        return PercentDecode(payload);
    }

    // 埋め込みモード優先: exe 内 pak に同じ相対キーがあれば実ファイルより先に返す。
    const std::string key = RelativeKey(url);
    if (const auto* embedded = GetEmbeddedAsset(key)) {
        // ビルドの後に書き換えられたファイルは使わない (platform/AssetIntegrity.h)
        if (!integrity::Verify(key, embedded->data(), embedded->size())) {
            return std::nullopt;
        }
        return *embedded;
    }

    const std::string path = Resolve(url);
    const auto started = std::chrono::steady_clock::now();
    // ファイル全体を 1 回の読み込みで受け取る。ストリームのバッファを通すと、バッファの大きさ
    // ごとに分けて読まれ、1 回の読み込みが高くつく保存先では、小さなファイルを多数読むときに
    // 響く (30 KB の画像 1 枚で、分けて読むと 6.5 ms、1 回で読むと 3.4 ms だった環境がある)。
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) {
        return std::nullopt;
    }
    std::setvbuf(file, nullptr, _IONBF, 0);
    long size = -1;
    if (std::fseek(file, 0, SEEK_END) == 0) {
        size = std::ftell(file);
    }
    if (size < 0 || std::fseek(file, 0, SEEK_SET) != 0) {
        std::fclose(file);
        return std::nullopt;
    }

    std::vector<uint8_t> buffer(static_cast<size_t>(size));
    const size_t got = size > 0 ? std::fread(buffer.data(), 1, buffer.size(), file) : 0;
    std::fclose(file);
    if (got != buffer.size()) {
        return std::nullopt;
    }
    // 環境変数 NEXT2D_HOST_PERF: 時間のかかった読み込みを出す (呼び出し元のスレッドを止めるため)
    static const bool perf = std::getenv("NEXT2D_HOST_PERF") != nullptr;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    if (perf && ms >= 10) {
        std::cerr << "[HostCore] slow read: " << ms << " ms, " << size << " bytes, "
                  << key << std::endl;
    }
    if (!integrity::Verify(key, buffer.data(), buffer.size())) {
        return std::nullopt;
    }
    return buffer;
}

namespace {

// メモリ上のバイト列を読むストリーム (埋め込み資材用)。データは複製しない。
class MemoryStreamBuffer : public std::streambuf {
public:
    MemoryStreamBuffer(const uint8_t* data, size_t size)
    {
        char* begin = const_cast<char*>(reinterpret_cast<const char*>(data));
        setg(begin, begin, begin + size);
    }

protected:
    pos_type seekoff(off_type offset, std::ios_base::seekdir direction,
                     std::ios_base::openmode which) override
    {
        if (!(which & std::ios_base::in)) {
            return pos_type(off_type(-1));
        }
        const off_type size = egptr() - eback();
        off_type base = 0;
        if (direction == std::ios_base::cur) {
            base = gptr() - eback();
        } else if (direction == std::ios_base::end) {
            base = size;
        }
        const off_type target = base + offset;
        if (target < 0 || target > size) {
            return pos_type(off_type(-1));
        }
        setg(eback(), eback() + target, egptr());
        return pos_type(target);
    }

    pos_type seekpos(pos_type position, std::ios_base::openmode which) override
    {
        return seekoff(off_type(position), std::ios_base::beg, which);
    }
};

class MemoryStream : public std::istream {
public:
    MemoryStream(const uint8_t* data, size_t size)
        : std::istream(nullptr), buffer_(data, size)
    {
        rdbuf(&buffer_);
    }

private:
    MemoryStreamBuffer buffer_;
};

} // namespace

std::unique_ptr<std::istream> AssetLoader::OpenStream(const std::string& url) const
{
    if (url.rfind("data:", 0) == 0) {
        return nullptr;
    }
    // 照合が要るファイルは、全体を読んでからでないと使えない (呼び出し側は ReadBinary へ回る)
    if (integrity::NeedsCheck(RelativeKey(url))) {
        return nullptr;
    }
    // 埋め込みモード優先 (ReadBinary と同じ順)。埋め込み資材は終了まで解放されない。
    if (const auto* embedded = GetEmbeddedAsset(RelativeKey(url))) {
        return std::make_unique<MemoryStream>(embedded->data(), embedded->size());
    }
    auto file = std::make_unique<std::ifstream>(Resolve(url), std::ios::binary);
    if (!*file) {
        return nullptr;
    }
    return file;
}

std::optional<std::string> AssetLoader::ReadText(const std::string& url) const
{
    const std::string key = RelativeKey(url);
    if (const auto* embedded = GetEmbeddedAsset(key)) {
        if (!integrity::Verify(key, embedded->data(), embedded->size())) {
            return std::nullopt;
        }
        return std::string(embedded->begin(), embedded->end());
    }

    const std::string path = Resolve(url);
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        return std::nullopt;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::string text = oss.str();
    if (!integrity::Verify(key, text)) {
        return std::nullopt;
    }
    return text;
}

std::optional<std::string> AssetLoader::ResolveEntryModule() const
{
    // vite が出力する index.html から <script type="module" src="..."> を抽出する。
    // 埋め込みモードでは pak から、無ければ実ファイルから読む。
    std::string html;
    if (const auto* embedded = GetEmbeddedAsset("index.html")) {
        html.assign(embedded->begin(), embedded->end());
    } else {
        const fs::path index = fs::path(root_) / "index.html";
        std::ifstream ifs(index, std::ios::binary);
        if (!ifs) {
            return std::nullopt;
        }
        std::ostringstream oss;
        oss << ifs.rdbuf();
        html = oss.str();
    }
    if (!integrity::Verify("index.html", html)) {
        return std::nullopt;
    }

    // type="module" を含む <script ... src="..."> を優先して拾う。
    // 返す値は assets/app 基準の絶対パス。モジュールローダ側で埋め込み/実ファイルを解決する。
    std::regex module_re(
        R"(<script[^>]*type=["']module["'][^>]*src=["']([^"']+)["'])",
        std::regex::icase);
    std::smatch m;
    if (std::regex_search(html, m, module_re)) {
        return Resolve(m[1].str());
    }

    // 逆順 (src が先) も試す
    std::regex module_re2(
        R"(<script[^>]*src=["']([^"']+)["'][^>]*type=["']module["'])",
        std::regex::icase);
    if (std::regex_search(html, m, module_re2)) {
        return Resolve(m[1].str());
    }

    return std::nullopt;
}

} // namespace next2d
