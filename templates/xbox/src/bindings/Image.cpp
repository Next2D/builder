#include "Bindings.h"

#include "HostContext.h"
#include "AssetLoader.h"
#include "EventTarget.h"
#include "ImageSource.h"
#include "RasterCore.h"
#include "platform/DecodeQueue.h"
#include "platform/ImageDecoder.h"
#include "v8/V8Util.h"
#include "v8/WeakHandle.h"

#ifdef _WIN32
#include <objbase.h>   // WIC フォールバック用の COM 初期化
#endif

#include <cstring>
#include <iostream>
#include <memory>
#include <utility>
#include <vector>

namespace next2d {

using v8util::Str;
using v8util::ToStdString;

namespace {

// base64 デコード (data: URL 用。Vite は小さい画像をインライン化する)
bool ImageDecodeBase64(const std::string& in, std::vector<uint8_t>* out)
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
        if (c == '=' || c == '\r' || c == '\n') continue;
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

// src に指定された URL (assets 相対 / data:) を読み込み、WIC デコードを
// バックグラウンドスレッド (DecodeQueue) へ逃がす。完了はメインループの
// decodequeue::Pump() から反映される (ブラウザ同様、src 設定後に非同期で
// load イベントが届く。img.src = url; img.onload = fn の順でも拾える)。
// 同期デコードは画面遷移時に 1 秒超のフレームヒッチになる (--perf で計測済み)。
void LoadImageFromSrc(v8::Isolate* isolate, v8::Local<v8::Object> self, const std::string& url)
{
    // 読み込み (ファイル / data: の base64) もデコードと一緒にプールスレッドで行う。
    // 資材をファイルから読む構成では、ストレージが遅いとメインスレッドでの読み込みが
    // そのままフレームの停止になる。
    AssetLoader* assets = HostContext::From(isolate)->assets;

    auto image_ref = std::make_shared<v8::Global<v8::Object>>(isolate, self);
    auto decoded = std::make_shared<DecodedImage>();
    auto ok = std::make_shared<bool>(false);

    decodequeue::AddSceneLoad(+1);
    decodequeue::Submit(
        // プールスレッド: 読み込みとデコード (V8 に触れない)
        [url, assets, decoded, ok]() {
            std::vector<uint8_t> input;
            if (url.rfind("data:", 0) == 0) {
                const auto comma = url.find(',');
                if (comma != std::string::npos) {
                    const std::string meta = url.substr(5, comma - 5);
                    const std::string payload = url.substr(comma + 1);
                    if (meta.find(";base64") != std::string::npos) {
                        ImageDecodeBase64(payload, &input);
                    }
                }
            } else if (assets) {
                auto bytes = assets->ReadBinary(url);
                if (bytes) {
                    input = std::move(*bytes);
                }
            }
            *ok = DecodeImage(input, *decoded);
            // 画像を canvas へ写して全体を読む (getImageData) ときの結果を、ここで先に作っておく
            const size_t pixel_count = static_cast<size_t>(decoded->width) * decoded->height;
            if (*ok && pixel_count > 0 && decoded->rgba.size() == pixel_count * 4) {
                decoded->composite.reset(new uint8_t[pixel_count * 4]);
                decoded->composite_bytes = pixel_count * 4;
                raster::CompositeOntoTransparent(decoded->composite.get(), decoded->rgba.data(), pixel_count);
            }
        },
        // メインスレッド: 結果を image オブジェクトへ反映し load を発火
        [isolate, image_ref, decoded, ok]() {
            decodequeue::AddSceneLoad(-1);
            v8::HandleScope hs(isolate);
            v8::Local<v8::Object> img_obj = image_ref->Get(isolate);
            v8::Local<v8::Context> ctx = img_obj->GetCreationContextChecked();
            v8::Context::Scope cs(ctx);

            // «堅牢化» デコード失敗時の扱い。
            // player の ShapeLoadSrcUseCase は image に "load" ハンドラのみ登録し
            // "error" を監視しない。"error" だと Event.COMPLETE が来ず ImageShapeAtom
            // .load() の Promise が永久未解決になり、ページ build (=画面遷移) が
            // ローディングのままフリーズする。失敗時は 1x1 透明のプレースホルダを
            // 割り当てて "load" として扱う (該当画像だけが空になる)。
            auto* img = new DecodedImage(std::move(*decoded));
            if (!*ok) {
                img->width = 1;
                img->height = 1;
                img->rgba.assign(4, 0);
            }

            img_obj->SetInternalField(0, v8::External::New(isolate, img));
            v8util::AttachWeak(isolate, img_obj, img);
            v8util::SetValue(isolate, img_obj, "width",
                             v8::Integer::NewFromUnsigned(isolate, img->width));
            v8util::SetValue(isolate, img_obj, "height",
                             v8::Integer::NewFromUnsigned(isolate, img->height));
            v8util::SetValue(isolate, img_obj, "naturalWidth",
                             v8::Integer::NewFromUnsigned(isolate, img->width));
            v8util::SetValue(isolate, img_obj, "naturalHeight",
                             v8::Integer::NewFromUnsigned(isolate, img->height));
            v8util::SetValue(isolate, img_obj, "complete", v8::Boolean::New(isolate, true));

            // 常に "load" を発火し、遷移を進行させる
            v8::Local<v8::Object> ev = v8::Object::New(isolate);
            v8util::SetValue(isolate, ev, "type", Str(isolate, "load"));
            v8util::SetValue(isolate, ev, "target", img_obj);
            DispatchEvent(isolate, img_obj, ev);

            image_ref->Reset();
        });
}

// Image コンストラクタ: src セッターで読み込み+デコードし load イベントを発火する。
// プロパティの初期値・メソッド・src の読み書きは InstallImage で雛形 (InstanceTemplate /
// PrototypeTemplate) に一度だけ設定しておく。ここで 1 つずつ設定すると、画像を作るたびに
// 関数 4 つと src の読み書き用の仕組みを新しく作ることになり、実機では new Image() 1 回に
// 約 150 µs かかっていた (画像を次々と読み込む場面で効いてくる)。
void ImageConstructor(const v8::FunctionCallbackInfo<v8::Value>& args)
{
    v8::Isolate* isolate = args.GetIsolate();
    if (!args.IsConstructCall()) {
        v8util::ThrowTypeError(isolate, "Image must be called with new");
        return;
    }
    args.GetReturnValue().Set(args.This());
}

void ImageSrcGetter(const v8::FunctionCallbackInfo<v8::Value>& args)
{
    v8::Isolate* iso = args.GetIsolate();
    v8::Local<v8::Value> v;
    if (args.This()->Get(iso->GetCurrentContext(), Str(iso, "__src")).ToLocal(&v) &&
        !v->IsUndefined()) {
        args.GetReturnValue().Set(v);
    } else {
        args.GetReturnValue().Set(Str(iso, ""));
    }
}

void ImageSrcSetter(const v8::FunctionCallbackInfo<v8::Value>& args)
{
    v8::Isolate* iso = args.GetIsolate();
    v8::Local<v8::Value> value = args.Length() > 0 ? args[0] : v8::Undefined(iso).As<v8::Value>();
    v8util::SetValue(iso, args.This(), "__src", value);
    LoadImageFromSrc(iso, args.This(), ToStdString(iso, value));
}

// decode(): 読み込み済みなら resolve、未読み込みでも resolve (簡易)
void ImageDecode(const v8::FunctionCallbackInfo<v8::Value>& args)
{
    v8::Isolate* iso = args.GetIsolate();
    auto r = v8::Promise::Resolver::New(iso->GetCurrentContext()).ToLocalChecked();
    r->Resolve(iso->GetCurrentContext(), v8::Undefined(iso)).Check();
    args.GetReturnValue().Set(r->GetPromise());
}

// createImageBitmap(source) -> Promise<ImageBitmap>
// source は Blob / Response.arrayBuffer 結果(ArrayBuffer/TypedArray) を想定。
void CreateImageBitmap(const v8::FunctionCallbackInfo<v8::Value>& args)
{
    v8::Isolate* isolate = args.GetIsolate();
    v8::Local<v8::Context> ctx = isolate->GetCurrentContext();

    v8::Local<v8::Promise::Resolver> resolver =
        v8::Promise::Resolver::New(ctx).ToLocalChecked();
    args.GetReturnValue().Set(resolver->GetPromise());

    if (args.Length() < 1) {
        resolver->Reject(ctx, v8::Exception::TypeError(Str(isolate, "source required"))).Check();
        return;
    }

    std::vector<uint8_t> input;
    if (args[0]->IsArrayBuffer()) {
        auto ab = args[0].As<v8::ArrayBuffer>();
        auto store = ab->GetBackingStore();
        input.assign(static_cast<uint8_t*>(store->Data()),
                     static_cast<uint8_t*>(store->Data()) + store->ByteLength());
    } else if (args[0]->IsArrayBufferView()) {
        auto view = args[0].As<v8::ArrayBufferView>();
        input.resize(view->ByteLength());
        view->CopyContents(input.data(), input.size());
    } else if (args[0]->IsString()) {
        // URL 文字列: assets から読み込む
        AssetLoader* assets = HostContext::From(isolate)->assets;
        auto bytes = assets->ReadBinary(ToStdString(isolate, args[0]));
        if (bytes) {
            input = std::move(*bytes);
        }
    } else if (args[0]->IsObject()) {
        v8::Local<v8::Object> obj = args[0].As<v8::Object>();

        // 1) ImageData ({ data: Uint8ClampedArray, width, height }):
        //    デコード不要でそのまま RGBA として取り込む
        //    (webgpu レンダラのキャプチャ/フィルタ→ImageBitmap 化の経路)。
        v8::Local<v8::Value> data_v, w_v, h_v;
        if (obj->Get(ctx, Str(isolate, "data")).ToLocal(&data_v) && data_v->IsArrayBufferView() &&
            obj->Get(ctx, Str(isolate, "width")).ToLocal(&w_v) && w_v->IsNumber() &&
            obj->Get(ctx, Str(isolate, "height")).ToLocal(&h_v) && h_v->IsNumber()) {
            const auto w = static_cast<uint32_t>(w_v.As<v8::Number>()->Value());
            const auto h = static_cast<uint32_t>(h_v.As<v8::Number>()->Value());
            auto view = data_v.As<v8::ArrayBufferView>();
            if (view->ByteLength() < static_cast<size_t>(w) * h * 4) {
                resolver->Reject(ctx, v8::Exception::TypeError(
                    Str(isolate, "ImageData size mismatch"))).Check();
                return;
            }
            auto* raw = new DecodedImage();
            raw->width = w;
            raw->height = h;
            raw->rgba.resize(static_cast<size_t>(w) * h * 4);
            view->CopyContents(raw->rgba.data(), raw->rgba.size());
            resolver->Resolve(ctx, WrapImageBitmap(isolate, raw)).Check();
            return;
        }

        // 2) ImageBitmap / 2D 済み canvas / video: ピクセルを複製して新規 ImageBitmap
        const uint8_t* px = nullptr;
        uint32_t sw = 0, sh = 0;
        if (GetImageSourcePixels(isolate, obj, &px, &sw, &sh) && px) {
            auto* raw = new DecodedImage();
            raw->width = sw;
            raw->height = sh;
            raw->rgba.assign(px, px + static_cast<size_t>(sw) * sh * 4);
            resolver->Resolve(ctx, WrapImageBitmap(isolate, raw)).Check();
            return;
        }

        // 3) Blob: 内包バイト列 (エンコード済み画像) を WIC デコードへ回す
        v8::Local<v8::Value> blob_v;
        if (obj->Get(ctx, Str(isolate, "__blobData")).ToLocal(&blob_v) && blob_v->IsArrayBuffer()) {
            auto store = blob_v.As<v8::ArrayBuffer>()->GetBackingStore();
            input.assign(static_cast<uint8_t*>(store->Data()),
                         static_cast<uint8_t*>(store->Data()) + store->ByteLength());
        }
    }

    if (input.empty()) {
        resolver->Reject(ctx, v8::Exception::Error(Str(isolate, "Image decode failed"))).Check();
        return;
    }

    // WIC デコードはバックグラウンドスレッドへ (Promise なので元々非同期契約)
    auto resolver_ref =
        std::make_shared<v8::Global<v8::Promise::Resolver>>(isolate, resolver);
    auto decoded = std::make_shared<DecodedImage>();
    auto ok = std::make_shared<bool>(false);

    decodequeue::Submit(
        [input = std::move(input), decoded, ok]() {
            *ok = DecodeImage(input, *decoded);
        },
        [isolate, resolver_ref, decoded, ok]() {
            v8::HandleScope hs(isolate);
            v8::Local<v8::Promise::Resolver> r = resolver_ref->Get(isolate);
            v8::Local<v8::Context> c = r->GetCreationContextChecked();
            v8::Context::Scope cs(c);
            if (*ok) {
                auto* img = new DecodedImage(std::move(*decoded));
                r->Resolve(c, WrapImageBitmap(isolate, img)).Check();
            } else {
                r->Reject(c, v8::Exception::Error(
                    Str(isolate, "Image decode failed"))).Check();
            }
            resolver_ref->Reset();
        });
}

} // namespace

// ImageBitmap をラップ (内部フィールド0=External<DecodedImage>, __isImageBitmap=true)。
v8::Local<v8::Object> WrapImageBitmap(v8::Isolate* isolate, DecodedImage* image)
{
    v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
    v8::Local<v8::ObjectTemplate> tmpl = v8::ObjectTemplate::New(isolate);
    tmpl->SetInternalFieldCount(1);
    v8::Local<v8::Object> obj = tmpl->NewInstance(ctx).ToLocalChecked();
    obj->SetInternalField(0, v8::External::New(isolate, image));

    v8util::SetValue(isolate, obj, "__isImageBitmap", v8::Boolean::New(isolate, true));
    v8util::SetValue(isolate, obj, "width", v8::Integer::NewFromUnsigned(isolate, image->width));
    v8util::SetValue(isolate, obj, "height", v8::Integer::NewFromUnsigned(isolate, image->height));
    v8util::SetMethod(isolate, obj, "close", [](const v8::FunctionCallbackInfo<v8::Value>&) {});

    v8util::AttachWeak(isolate, obj, image);
    return obj;
}

// 画像ソース(ImageBitmap / 2Dコンテキストを持つ canvas) から RGBA を取得する。
bool GetImageSourcePixels(v8::Isolate* isolate, v8::Local<v8::Value> source,
                          const uint8_t** out_rgba, uint32_t* out_width, uint32_t* out_height)
{
    if (!source->IsObject()) {
        return false;
    }
    v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
    v8::Local<v8::Object> obj = source.As<v8::Object>();

    // ImageBitmap
    v8::Local<v8::Value> is_bitmap;
    if (obj->Get(ctx, Str(isolate, "__isImageBitmap")).ToLocal(&is_bitmap) &&
        is_bitmap->IsBoolean() && is_bitmap.As<v8::Boolean>()->Value()) {
        auto* img = static_cast<DecodedImage*>(
            obj->GetInternalField(0).As<v8::External>()->Value());
        *out_rgba = img->rgba.data();
        *out_width = img->width;
        *out_height = img->height;
        return true;
    }

    // Image 要素 (new Image() + src): 読み込み完了後は内部フィールドに DecodedImage
    v8::Local<v8::Value> is_image;
    if (obj->Get(ctx, Str(isolate, "__isImageElement")).ToLocal(&is_image) &&
        is_image->IsBoolean() && is_image.As<v8::Boolean>()->Value()) {
        if (obj->InternalFieldCount() < 1) {
            return false;
        }
        v8::Local<v8::Data> field = obj->GetInternalField(0);
        if (!field->IsValue() || !field.As<v8::Value>()->IsExternal()) {
            return false;   // 未読み込み
        }
        auto* img = static_cast<DecodedImage*>(
            field.As<v8::Value>().As<v8::External>()->Value());
        *out_rgba = img->rgba.data();
        *out_width = img->width;
        *out_height = img->height;
        return true;
    }

    // video 要素: 現在フレームを返す
    v8::Local<v8::Value> is_video;
    if (obj->Get(ctx, Str(isolate, "__isVideoElement")).ToLocal(&is_video) &&
        is_video->IsBoolean() && is_video.As<v8::Boolean>()->Value()) {
        return GetVideoFramePixels(isolate, obj, out_rgba, out_width, out_height);
    }

    // canvas / OffscreenCanvas: getContext('2d') 済みなら __ctx2d を持つ
    v8::Local<v8::Value> ctx2d;
    if (obj->Get(ctx, Str(isolate, "__ctx2d")).ToLocal(&ctx2d) && ctx2d->IsObject()) {
        return GetCanvas2DPixels(ctx2d.As<v8::Object>(), out_rgba, out_width, out_height);
    }
    return false;
}

void InstallImage(v8::Isolate* isolate, v8::Local<v8::Object> global, HostContext* /*host*/)
{
    v8::Local<v8::Context> ctx = isolate->GetCurrentContext();

    // COM (WIC 用) 初期化
#ifdef _WIN32
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif

    v8::Local<v8::FunctionTemplate> image_tmpl =
        v8::FunctionTemplate::New(isolate, ImageConstructor);
    image_tmpl->SetClassName(Str(isolate, "Image"));
    // 内部フィールド0: デコード済み DecodedImage* (src セッターが設定)
    v8::Local<v8::ObjectTemplate> instance = image_tmpl->InstanceTemplate();
    instance->SetInternalFieldCount(1);
    // 読み込みで書き換わる値は、画像ごとの値として持たせる (読み込み完了時に上書きされる)
    instance->Set(isolate, "complete", v8::False(isolate));
    instance->Set(isolate, "width", v8::Integer::New(isolate, 0));
    instance->Set(isolate, "height", v8::Integer::New(isolate, 0));
    instance->Set(isolate, "naturalWidth", v8::Integer::New(isolate, 0));
    instance->Set(isolate, "naturalHeight", v8::Integer::New(isolate, 0));

    // 変わらない値・メソッド・src の読み書きは prototype に置き、全画像で共有する
    v8::Local<v8::ObjectTemplate> proto = image_tmpl->PrototypeTemplate();
    proto->Set(isolate, "__isImageElement", v8::True(isolate));
    proto->Set(isolate, "tagName", Str(isolate, "IMG"));
    proto->Set(isolate, "localName", Str(isolate, "img"));
    InstallEventTargetTemplate(isolate, proto);   // addEventListener("load"/"error")
    proto->Set(isolate, "decode", v8::FunctionTemplate::New(isolate, ImageDecode));
    // src の読み書きは Image で作ったものだけが受け付ける (内部フィールドを持たない
    // オブジェクトに読み込み結果を書き込まないよう、受け手を Signature で確かめる)
    v8::Local<v8::Signature> signature = v8::Signature::New(isolate, image_tmpl);
    proto->SetAccessorProperty(Str(isolate, "src"),
        v8::FunctionTemplate::New(isolate, ImageSrcGetter, v8::Local<v8::Value>(), signature),
        v8::FunctionTemplate::New(isolate, ImageSrcSetter, v8::Local<v8::Value>(), signature));
    global->Set(ctx, Str(isolate, "Image"),
                image_tmpl->GetFunction(ctx).ToLocalChecked()).Check();

    v8util::SetMethod(isolate, global, "createImageBitmap", CreateImageBitmap);
}

} // namespace next2d
