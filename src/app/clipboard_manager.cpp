#include "clipboard_manager.h"
#include "clipboard_util.h"
#include "diagram_raster.h"
#include "document.h"
#include "file_io.h"
#include "i18n.h"
#include "selection_html.h"
#include "string_convert.h"
#include "wic_util.h"
#include <objidl.h>

namespace {

// source を 32bpp BGRA の PNG にして path に書く。
bool SavePng(IWICImagingFactory* wic, IWICBitmapSource* source, const std::filesystem::path& path)
{
    const auto bgra = wic_util::ConvertBitmapSource(wic, source, GUID_WICPixelFormat32bppBGRA);
    Microsoft::WRL::ComPtr<IStream> stream;
    Microsoft::WRL::ComPtr<IWICBitmapEncoder> encoder;
    Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frame;
    UINT width = 0;
    UINT height = 0;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    STATSTG stat{};
    HGLOBAL mem = nullptr;
    if (!bgra || FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || FAILED(bgra->GetSize(&width, &height)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) || FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) || FAILED(frame->SetSize(width, height)) ||
        FAILED(frame->SetPixelFormat(&format)) || format != GUID_WICPixelFormat32bppBGRA || FAILED(frame->WriteSource(bgra.Get(), nullptr)) ||
        FAILED(frame->Commit()) || FAILED(encoder->Commit()) || FAILED(stream->Stat(&stat, STATFLAG_NONAME)) ||
        FAILED(GetHGlobalFromStream(stream.Get(), &mem))) {
        return false;
    }
    const auto size = static_cast<size_t>(stat.cbSize.QuadPart);
    const void* data = size != 0 && size <= GlobalSize(mem) ? GlobalLock(mem) : nullptr;
    if (!data) {
        return false;
    }
    // 既存ファイルの上書きを選んでも失敗時に原本を壊さないよう、tmp+rename のアトミック書き込みを使う。
    const bool ok = AtomicWriteUserFile(path, data, size);
    GlobalUnlock(mem);
    return ok;
}

} // namespace

void ClipboardManager::Init(HWND hwnd, IMermaidRenderer* mermaid_renderer, IWICImagingFactory* wic, ToastCallback show_toast) noexcept
{
    hwnd_ = hwnd;
    mermaid_renderer_ = mermaid_renderer;
    wic_ = wic;
    show_toast_ = std::move(show_toast);
}

void ClipboardManager::CopySelection(const Document& doc, const TextSelection& selection, bool formatted, bool dark) const
{
    const auto& nodes = doc.GetNodes();
    // 載ったときは知らせない (いつもの操作なので)。ほかのプロセスが開いたままなどで載らなかったときだけ知らせる。
    if (!WriteClipboardHtml(hwnd_, formatted ? ExtractSelectedTextAsHtml(nodes, selection, dark) : std::string{}, ExtractSelectedText(nodes, selection))) {
        show_toast_(i18n::S().toast_copy_failed);
    }
}

bool ClipboardManager::CopyPlainText(std::wstring_view text) const
{
    if (!WriteClipboardHtml(hwnd_, {}, string_convert::WideToUtf8(text))) {
        show_toast_(i18n::S().toast_copy_failed);
        return false;
    }
    return true;
}

void ClipboardManager::CopyCodeBlock(const Document& doc, int node_index, bool dark) const
{
    const Node* node = NodeOfType(doc.GetNodes(), node_index, NodeType::CodeBlock);
    if (!node) {
        return;
    }

    // 区切ったコードブロックは並び全体をコピーする。選択コピーと同じく、プレーンテキストの改行は CRLF にする。
    const auto& nodes = doc.GetNodes();
    const auto last = static_cast<int>(ChunkRunLast(nodes, static_cast<size_t>(node_index)));
    CopySelection(doc, TextSelection::MakeOrdered(node_index, 0, last, static_cast<uint32_t>(nodes[last].GetText().size())), /*formatted=*/true, dark);
}

void ClipboardManager::SaveDiagramAsPng(std::shared_ptr<const mermaid_util::DiagramDrawing> drawing, float md_width) const
{
    if (!drawing) {
        return;
    }

    const auto filename = file_dialog::SavePngFile(hwnd_, L"diagram.png");
    if (filename.empty()) {
        return;
    }

    const auto bitmap = mermaid_renderer_->DiagramBitmap(*drawing, md_width);
    const bool ok = bitmap && SavePng(wic_, bitmap.Get(), filename);
    show_toast_(ok ? i18n::S().toast_image_saved : i18n::S().toast_image_save_failed);
}

UniqueGlobalMem ClipboardManager::BuildDib(IWICBitmapSource* bitmap) const
{
    if (!bitmap) {
        return {};
    }
    // BI_RGB の DIB なので非プリマルチプライの 32bpp BGRA にする。
    const auto bgra = wic_util::ConvertBitmapSource(wic_, bitmap, GUID_WICPixelFormat32bppBGRA);
    UINT w = 0;
    UINT h = 0;
    if (!bgra || FAILED(bgra->GetSize(&w, &h)) || w == 0 || h == 0) {
        return {};
    }
    const size_t total = DibTotalBytes(w, h);
    if (total == 0) {
        return {};
    }
    return AllocGlobalFilled(total, [&](void* p) {
        auto* base = static_cast<uint8_t*>(p);
        WriteDibHeader(base, w, h);
        const UINT stride = w * 4;
        return SUCCEEDED(bgra->CopyPixels(nullptr, stride, stride * h, base + sizeof(BITMAPINFOHEADER)));
    });
}

void ClipboardManager::CopyDiagramToClipboard(std::shared_ptr<const mermaid_util::DiagramDrawing> drawing, float md_width) const
{
    if (!drawing) {
        return;
    }
    // SVG は描画命令を書き直すだけで軽いので、画像と同じくその場で作る。
    const auto bitmap = mermaid_renderer_->DiagramBitmap(*drawing, md_width);
    const bool ok = WriteClipboardDiagram(hwnd_, BuildDib(bitmap.Get()), DrawingToSvg(*drawing));
    show_toast_(ok ? i18n::S().toast_diagram_copied : i18n::S().toast_copy_failed);
}
