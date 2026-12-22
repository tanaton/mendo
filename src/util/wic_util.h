#pragma once
#include "win32_util.h"
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <utility>

namespace wic_util {

// CLSID_WICImagingFactory の CoCreateInstance。失敗したら context 付きで LogHrFailure を流し nullptr を返す。
inline Microsoft::WRL::ComPtr<IWICImagingFactory> CreateWicFactory(const char* context) noexcept
{
    Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
    if (!SucceededOrLog(context, CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
        return nullptr;
    }
    return factory;
}

// bytes をコピーせずに参照するストリーム (空や DWORD 超えなら nullptr)。bytes はデコード結果を使い終えるまで生かすこと。
inline Microsoft::WRL::ComPtr<IWICStream> CreateStreamOnMemory(IWICImagingFactory* wic, std::span<const uint8_t> bytes)
{
    if (!wic || bytes.empty() || bytes.size() > std::numeric_limits<DWORD>::max()) {
        return nullptr;
    }
    Microsoft::WRL::ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(bytes.data()), static_cast<DWORD>(bytes.size())))) {
        return nullptr;
    }
    return stream;
}

// IWICBitmapSource を pixel_format (既定は 32bppPBGRA) に変換する
inline Microsoft::WRL::ComPtr<IWICFormatConverter> ConvertBitmapSource(
    IWICImagingFactory* wic, IWICBitmapSource* source,
    const WICPixelFormatGUID& pixel_format = GUID_WICPixelFormat32bppPBGRA)
{
    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(source, pixel_format, WICBitmapDitherTypeNone, nullptr, 0.0f, WICBitmapPaletteTypeCustom))) {
        return nullptr;
    }
    return converter;
}

struct DecodeResult {
    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    Microsoft::WRL::ComPtr<IWICBitmapSource> opaque_frame;
    // 向きを直した後の大きさ。
    UINT pixel_width = 0;
    UINT pixel_height = 0;
    // 読んだ画素の向きを直す回転と反転 (JPEG の EXIF)。
    WICBitmapTransformOptions transform = WICBitmapTransformRotate0;
};

// 文書から指定された画像のコンテナ形式
inline const GUID* SniffImageContainer(std::span<const uint8_t> bytes) noexcept
{
    const auto starts_with = [bytes](std::initializer_list<uint8_t> sig, size_t at = 0) {
        return bytes.size() >= at && std::ranges::starts_with(bytes.subspan(at), sig);
    };
    if (starts_with({ 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A })) {
        return &GUID_ContainerFormatPng;
    }
    if (starts_with({ 0xFF, 0xD8, 0xFF })) {
        return &GUID_ContainerFormatJpeg;
    }
    if (starts_with({ 'G', 'I', 'F', '8' })) {
        return &GUID_ContainerFormatGif;
    }
    if (starts_with({ 'B', 'M' })) {
        return &GUID_ContainerFormatBmp;
    }
    if (starts_with({ 'R', 'I', 'F', 'F' }) && starts_with({ 'W', 'E', 'B', 'P' }, 8)) {
        return &GUID_ContainerFormatWebp;
    }
    if (starts_with({ 0x00, 0x00, 0x01, 0x00 })) {
        return &GUID_ContainerFormatIco;
    }
    return nullptr;
}

// 文書から指定された画像ファイルの最初のフレームを、bytes をコピーせずに参照して開く。SniffImageContainer で選んだ形式の
// デコーダだけを使う。ピクセルはまだデコードしない。
inline Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> DecodeFirstFrame(IWICImagingFactory* wic, std::span<const uint8_t> bytes)
{
    const GUID* container = SniffImageContainer(bytes);
    if (!container) {
        return nullptr;
    }
    const auto stream = CreateStreamOnMemory(wic, bytes);
    if (!stream) {
        return nullptr;
    }
    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    HRESULT hr = wic->CreateDecoder(*container, nullptr, &decoder);
    if (SUCCEEDED(hr)) {
        hr = decoder->Initialize(stream.Get(), WICDecodeMetadataCacheOnDemand);
    }
    if (FAILED(hr) || FAILED(decoder->GetFrame(0, &frame))) {
        return nullptr;
    }
    return frame;
}

// JPEG の EXIF の向き (Orientation) を直す回転と反転。ブラウザと同じく、向きを直して出す。
inline WICBitmapTransformOptions ReadJpegTransform(IWICBitmapFrameDecode* frame) noexcept
{
    GUID container{};
    Microsoft::WRL::ComPtr<IWICMetadataQueryReader> metadata;
    PROPVARIANT value;
    PropVariantInit(&value);
    if (FAILED(frame->GetMetadataQueryReader(&metadata)) || FAILED(metadata->GetContainerFormat(&container)) || container != GUID_ContainerFormatJpeg ||
        FAILED(metadata->GetMetadataByName(L"/app1/ifd/{ushort=274}", &value))) {
        return WICBitmapTransformRotate0;
    }
    const UINT orientation = value.vt == VT_UI2 ? value.uiVal : 1u;
    PropVariantClear(&value);
    // 1〜8 の順。WIC は反転してから回す。
    constexpr int kTransforms[]{
        WICBitmapTransformRotate0,
        WICBitmapTransformFlipHorizontal,
        WICBitmapTransformRotate180,
        WICBitmapTransformFlipVertical,
        WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal,
        WICBitmapTransformRotate90,
        WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal,
        WICBitmapTransformRotate270,
    };
    return static_cast<WICBitmapTransformOptions>(orientation >= 1 && orientation <= std::size(kTransforms) ? kTransforms[orientation - 1] : 0);
}

// 90 度か 270 度回すので、縦横が入れ替わるか。
constexpr bool SwapsAxes(WICBitmapTransformOptions transform) noexcept
{
    return (transform & WICBitmapTransformRotate90) != 0;
}

// 文書から指定された画像ファイルを、bytes をコピーせずに参照してデコードし、32bpp PBGRA の FormatConverter とピクセルサイズを返す。
inline std::optional<DecodeResult> DecodeImageFileFromMemory(IWICImagingFactory* wic, std::span<const uint8_t> bytes)
{
    const auto frame = DecodeFirstFrame(wic, bytes);
    if (!frame) {
        return std::nullopt;
    }

    auto converter = ConvertBitmapSource(wic, frame.Get());
    if (!converter) {
        return std::nullopt;
    }

    DecodeResult result{ std::move(converter) };
    if (FAILED(frame->GetSize(&result.pixel_width, &result.pixel_height))) {
        return std::nullopt;
    }
    result.transform = ReadJpegTransform(frame.Get());
    if (SwapsAxes(result.transform)) {
        std::swap(result.pixel_width, result.pixel_height);
    }
    WICPixelFormatGUID frame_format{};
    if (SUCCEEDED(frame->GetPixelFormat(&frame_format)) &&
        (frame_format == GUID_WICPixelFormat24bppBGR || frame_format == GUID_WICPixelFormat8bppGray)) {
        result.opaque_frame = frame;
    }
    return result;
}

struct PixelSize {
    UINT width = 0;
    UINT height = 0;
    constexpr bool operator==(const PixelSize&) const = default;
};

inline std::optional<PixelSize> ReadImageFileSizeFromMemory(IWICImagingFactory* wic, std::span<const uint8_t> bytes)
{
    const auto frame = DecodeFirstFrame(wic, bytes);
    PixelSize size;
    if (!frame || FAILED(frame->GetSize(&size.width, &size.height))) {
        return std::nullopt;
    }
    return SwapsAxes(ReadJpegTransform(frame.Get())) ? PixelSize{ size.height, size.width } : size;
}

// 表示に要る解像度までアスペクト比を保って縮小したサイズ。拡大はしない。
constexpr PixelSize ComputeDecodeSize(UINT width, UINT height, UINT max_width, UINT max_dim) noexcept
{
    if (width == 0 || height == 0) {
        return { width, height };
    }
    double scale = 1.0;
    if (max_width > 0 && width > max_width) {
        scale = static_cast<double>(max_width) / width;
    }
    if (max_dim > 0) {
        scale = std::min(scale, static_cast<double>(max_dim) / std::max(width, height));
    }
    if (scale >= 1.0) {
        return { width, height };
    }
    const auto scaled = [scale](UINT v) {
        const auto s = static_cast<UINT>(v * scale + 0.5);
        return s > 0 ? s : 1u;
    };
    return { scaled(width), scaled(height) };
}

// PBGRA へのデコードをこのスレッドで確定させた、向きを直した IWICBitmap を作る。target は向きを直した後の大きさ。
inline Microsoft::WRL::ComPtr<IWICBitmap> DecodeToWicBitmap(IWICImagingFactory* wic, const DecodeResult& decoded, PixelSize target)
{
    Microsoft::WRL::ComPtr<IWICBitmapSource> src = decoded.converter;
    if (target != PixelSize{ decoded.pixel_width, decoded.pixel_height }) {
        const auto [width, height] = SwapsAxes(decoded.transform) ? PixelSize{ target.height, target.width } : target;
        // 縮小できなければ失敗扱いにする。原寸へ倒すとサイズ上限を素通りしてメモリが跳ねる。
        IWICBitmapSource* scale_src = decoded.opaque_frame ? decoded.opaque_frame.Get() : decoded.converter.Get();
        Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
        if (FAILED(wic->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(scale_src, width, height, WICBitmapInterpolationModeFant))) {
            return nullptr;
        }
        src = scaler;
        if (decoded.opaque_frame) {
            src = ConvertBitmapSource(wic, scaler.Get());
            if (!src) {
                return nullptr;
            }
        }
    }
    Microsoft::WRL::ComPtr<IWICBitmap> bitmap;
    if (FAILED(wic->CreateBitmapFromSource(src.Get(), WICBitmapCacheOnLoad, &bitmap)) || decoded.transform == WICBitmapTransformRotate0) {
        return bitmap;
    }
    // 回転は行をまたいで読むので、デコードを終えたビットマップに掛ける。
    Microsoft::WRL::ComPtr<IWICBitmapFlipRotator> rotator;
    Microsoft::WRL::ComPtr<IWICBitmap> rotated;
    if (FAILED(wic->CreateBitmapFlipRotator(&rotator)) || FAILED(rotator->Initialize(bitmap.Get(), decoded.transform)) ||
        FAILED(wic->CreateBitmapFromSource(rotator.Get(), WICBitmapCacheOnLoad, &rotated))) {
        return nullptr;
    }
    return rotated;
}

} // namespace wic_util
