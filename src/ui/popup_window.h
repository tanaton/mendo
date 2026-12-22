#pragma once
// 自前描画のポップアップ (右クリックメニュー・設定ダイアログ) の土台。
#include "d2d_util.h"
#include "i18n.h"
#include "theme.h"
#include "ui_constants.h"
#include "ui_types.h"
#include "win32_util.h"
#include <d2d1_1.h>
#include <dwrite.h>
#include <wrl/client.h>
#include <windows.h>
#include <algorithm>
#include <string_view>
#include <utility>

// Windows 11 が窓の角を丸める半径。
inline constexpr float POPUP_CORNER = 8.0f;
// 縁は背後の本文と同じような明るさになるので、区切り線より濃い文字色で描く。
inline constexpr float POPUP_FRAME_WIDTH = 2.0f;
inline constexpr float POPUP_FRAME_ALPHA = 0.45f;
// 見出しの文字。押せない文字 (DISABLED_UI_ALPHA) より濃くする。
inline constexpr float POPUP_SUB_TEXT_ALPHA = 0.7f;
inline constexpr float POPUP_HOVER_CORNER = 4.0f;
// 区切り線の行の高さ。線は行の中央に引く (整数の位置から並べると 100% で線が画素に収まる)。
inline constexpr float POPUP_SEPARATOR_HEIGHT = 9.0f;
inline constexpr wchar_t POPUP_GLYPH_CHECKMARK[] = L"\xE73E";

// 自前描画のポップアップ (右クリックメニュー・設定ダイアログ) を開くのに要るもの。どれも呼び出し側から借りる。
struct PopupEnv {
    // 本体の描画デバイス。ポップアップもこれで描き、無ければ開かない (SOFTWARE の描画先は WARP を読み込み、閉じた後も
    // その分のメモリが残る。本体は HARDWARE が作れなければ WARP に落とすので、無いのは作り直しを待つ間くらい)。
    ID3D11Device* d3d = nullptr;
    ID2D1Device* device = nullptr;
    IDWriteFactory* dwrite_factory = nullptr;
    const Theme* theme = nullptr;
    float dpi_scale = 1.0f;
    ModalLoop* modal_loop = nullptr;
};

// ポップアップはどれも同じ振る舞いにし、新しいポップアップは中身だけを書けば済むようにする。
// - 開くたびに作り、閉じたら捨てる (ウィンドウ・描画先・ブラシ・書式を開いている間だけ持つ)。
// - 本体の描画デバイスで描く。デバイスが無ければ開かず、開いている間に描けなくなったら閉じる。
// - オーナーの上に出して前面・フォーカス・キャプチャを取り、閉じたら前面をオーナーへ返す。
// - 開閉をオーナーへ WM_ENTERMENULOOP / WM_EXITMENULOOP で知らせる (本体はその間ホバーとツールチップを出さない)。
// - 範囲外の押下 (左・右・中)、キャプチャを取られる、非アクティブになる、Esc / Enter / Alt+F4 で閉じる。
// - ホイールはオーナーに渡し、開いたままポインタの下の本文やペインをスクロールできる。
// - 開いた瞬間からカーソルの下にホバーを出す。押した後も引き直して描き直す。DPI が変わったら大きさを合わせ直す。
// - 背景・縁・角丸・色・UI の文言の書式は共通。
//
// Derived は次を持つ。
//   static constexpr wchar_t kClassName[];       ウィンドウクラス名
//   void PaintContent();                         縁の内側を描く (BeginDraw / EndDraw は土台が行う)
//   T HitTest(float x, float y) const;           押せるものを返す (== で比べる値で、無ければ T{})
//   T hovered;                                   ポインタの下の押せるもの。土台が HitTest で引き直す
//   void OnPress(UINT msg, float x, float y);    範囲内の押下 (WM_LBUTTONDOWN / WM_RBUTTONDOWN / WM_MBUTTONDOWN)
//   bool OnKeyDown(WPARAM key);                  使ったら true。無ければ土台の OnKeyDown (使わない) になる
template <class Derived>
struct PopupWindow {
    // 描画先から作るので、描画先と一緒に捨てる。
    struct Brushes {
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> frame;
        // 区切り線。
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> border;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> text;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> sub;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> gray;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hover;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> check;
    };

    HWND hwnd = nullptr;
    HWND owner = nullptr;
    // 立ったらモーダルループを抜けて閉じる。
    bool done = false;
    // OS が角を丸めている (Windows 11)。丸めなければ、縁も四角に描く。
    bool rounded = false;
    // 最後にホバーを引いたカーソルの位置 (クライアントの px)。動いていない WM_MOUSEMOVE で、キーで選んだ項目を戻さない。
    POINT hover_at{ -1, -1 };
    float dpi_scale = 1.0f;
    // DIP。Derived がレイアウトで決める。
    float width = 0.0f;
    float height = 0.0f;

    IDWriteFactory* dwrite_factory = nullptr;
    // 本体の描画デバイス。開いている間も本体のメッセージは進み、本体がデバイスを作り直すと借りたデバイスは解放されうるので、
    // 使うのは開いたときに描画先を作るときだけにする (DropDevice も参照)。
    ID3D11Device* d3d = nullptr;
    ID2D1Device* device = nullptr;
    // 呼び出し側から借りる。
    const Theme* theme = nullptr;
    ModalLoop* modal_loop = nullptr;
    // 本体のデバイスに作る、この窓のスワップチェーンと描画先の DeviceContext。
    WindowSwapTarget swap_target;
    Brushes brushes;
    // UI の文言は表示中の言語のロケールで組む (OS と違う言語を選んでも漢字の字形をその言語に合わせる)。
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_text;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_text_center;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_icon;

    // 開く前に呼ぶ。描けない組み合わせなら false。本体のデバイスが無い間 (作り直しを待つ間) は開かない。開いて描けるまで
    // 待つより単純にした (待つなら、作り直しで解放されうる借りたデバイスを本体から取り直す仕組みが要る)。
    bool Setup(const PopupEnv& env) noexcept
    {
        dwrite_factory = env.dwrite_factory;
        d3d = env.d3d;
        device = env.device;
        theme = env.theme;
        dpi_scale = env.dpi_scale;
        modal_loop = env.modal_loop;
        return d3d && device && dwrite_factory && theme && modal_loop && dpi_scale > 0.0f;
    }

    // 文字は等倍のサイドペインの項目と同じ大きさにする。言語を切り替えたら呼び直す (アイコンはロケールに依らないので作り直さない)。
    void CreateBaseTextFormats(float icon_size)
    {
        const wchar_t* const family = theme->font_family.c_str();
        const wchar_t* const locale = i18n::S().lang_locale;
        constexpr auto CENTER = DWRITE_PARAGRAPH_ALIGNMENT_CENTER;
        fmt_text = CreateTextFormat(dwrite_factory, { .family = family, .size = theme->pane_font_size, .locale = locale, .para_align = CENTER, .no_wrap = true });
        fmt_text_center = CreateTextFormat(dwrite_factory, { .family = family, .size = theme->pane_font_size, .locale = locale, .text_align = DWRITE_TEXT_ALIGNMENT_CENTER, .para_align = CENTER, .no_wrap = true });
        if (!fmt_icon) {
            fmt_icon = CreateTextFormat(dwrite_factory, { .family = theme->icon_font.c_str(), .size = icon_size, .text_align = DWRITE_TEXT_ALIGNMENT_CENTER, .para_align = CENTER, .no_wrap = true });
        }
    }

    // 1 行に組んだときの幅。ポップアップの幅を文言に合わせるのに使う。
    float Measure(std::wstring_view text, IDWriteTextFormat* fmt) const noexcept
    {
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        if (!fmt || FAILED(dwrite_factory->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), fmt, 10000.0f, 100.0f, &layout))) {
            return 0.0f;
        }
        DWRITE_TEXT_METRICS metrics{};
        layout->GetMetrics(&metrics);
        return metrics.width;
    }

    void DrawLabel(std::wstring_view text, IDWriteTextFormat* fmt, const DipRect& rect, ID2D1Brush* brush)
    {
        if (fmt && !text.empty()) {
            swap_target.dc()->DrawText(text.data(), static_cast<UINT32>(text.size()), fmt, rect, brush);
        }
    }

    void FillHover(const DipRect& rect)
    {
        swap_target.dc()->FillRoundedRectangle({ rect, POPUP_HOVER_CORNER, POPUP_HOVER_CORNER }, brushes.hover.Get());
    }

    void DrawCheck(const DipRect& rect)
    {
        DrawLabel(POPUP_GLYPH_CHECKMARK, fmt_icon.Get(), rect, brushes.check.Get());
    }

    // 高さ POPUP_SEPARATOR_HEIGHT の行 row の中央に、左右を margin_x ずつ空けて引く。
    void DrawSeparator(const DipRect& row, float margin_x)
    {
        const float cy = RectCenter(row).y;
        swap_target.dc()->DrawLine({ row.left + margin_x, cy }, { row.right - margin_x, cy }, brushes.border.Get(), 1.0f);
    }

    // ウィンドウを作って pos (左上、スクリーン座標) に置き、閉じるまで戻らない。title は読み上げ用のウィンドウ名で、
    // i18n の NUL 終端のリテラルを渡す。
    // 入力は前面・フォーカス・キャプチャでポップアップに来るので、本体のメッセージループ (ModalLoop) で本体宛ての描画・
    // タイマー・通知・ファイル監視・空き時間の仕事も進める (開いている間も図の描画や読み直しが進み、閉じた後にまとめて動かない)。
    // Dispatch は副作用の一覧を呼び出しごとに持つので、ポップアップを開いた Dispatch の途中で割り込まれても壊れない。
    void RunModal(HWND owner_hwnd, std::wstring_view title, POINT pos)
    {
        static const bool registered = RegisterWindowClass(Derived::kClassName, WndProc, nullptr, LoadCursorW(nullptr, IDC_ARROW));
        if (!registered) {
            return;
        }
        owner = owner_hwnd;
        done = false;
        const RECT r = BoundsAt(pos);
        hwnd = CreateWindowExW(0, Derived::kClassName, title.data(), WS_POPUP, r.left, r.top, r.right - r.left, r.bottom - r.top,
                               owner, nullptr, GetModuleHandleW(nullptr), static_cast<Derived*>(this));
        if (!hwnd) {
            return;
        }
        rounded = SetRoundCorners(hwnd, true);
        // 窓は置いた先のモニタの DPI で作られ、作るときは WM_DPICHANGED が来ない。本体が DPI の違うモニタにまたがると本体と違う。
        if (const UINT dpi = GetDpiForWindow(hwnd); dpi != 0) {
            dpi_scale = DpiScaleFrom(static_cast<float>(dpi));
        }
        Place(pos);
        if (CreateDeviceResources()) {
            RefreshHover();
            // システムメニューと同じ通知にする。wParam は TrackPopupMenu かどうかで、自前描画なので FALSE。
            SendMessageW(owner, WM_ENTERMENULOOP, FALSE, 0);
            RunLoop();
            SendMessageW(owner, WM_EXITMENULOOP, FALSE, 0);
        }
        // hwnd・描画先・ブラシは WM_NCDESTROY で手放す。
        if (hwnd) {
            DestroyWindow(hwnd);
        }
    }

    void Place(POINT pos)
    {
        const RECT r = BoundsAt(pos);
        const int pixel_w = r.right - r.left;
        const int pixel_h = r.bottom - r.top;
        SetWindowPos(hwnd, nullptr, r.left, r.top, pixel_w, pixel_h, SWP_NOZORDER | SWP_NOACTIVATE);
        // 描画先を大きさと DPI に合わせる (DPI の違うモニタへ移ったとき・設定ダイアログが言語を替えて大きさが変わったとき)。
        if (swap_target.dc() && !swap_target.Resize(static_cast<UINT>(pixel_w), static_cast<UINT>(pixel_h), dpi_scale * DEFAULT_DPI)) {
            DropDevice();
        }
    }

    bool OnKeyDown(WPARAM /*key*/) noexcept
    {
        return false;
    }

    POINT CenteredIn(const RECT& around) const noexcept
    {
        const int pixel_w = DipToPixelCeil(width, dpi_scale);
        const int pixel_h = DipToPixelCeil(height, dpi_scale);
        return { (around.left + around.right - pixel_w) / 2, (around.top + around.bottom - pixel_h) / 2 };
    }

    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam)
    {
        // マウスのメッセージの lParam はクライアント座標。キャプチャ中は窓の外で負にもなる。
        const auto client_dip = [&] { return PixelToDip(static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)), dpi_scale); };
        switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);
            Paint();
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_MOUSEMOVE: {
            const POINT at{ static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
            if (at.x != hover_at.x || at.y != hover_at.y) {
                HoverAt(at);
            }
            return 0;
        }

        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN: {
            // 押した時点で反応する。タイトルバーのボタンは押した時点で開くので、
            // 離す側 (WM_LBUTTONUP) は開いた後にキャプチャ経由で届く。それを押したことにしない。
            const auto [x, y] = client_dip();
            if (!PointInRect(x, y, DipRect{ 0.0f, 0.0f, width, height })) {
                done = true;
                return 0;
            }
            derived().OnPress(msg, x, y);
            // 押して中身が変わっても (行が動く・押せなくなる)、止まったままのカーソルで引き直して描き直す。
            // テストはウィンドウを作らずに呼ぶ。
            if (!done && hwnd) {
                RefreshHover();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
            // 座標はスクリーン座標のまま渡せる。渡さないとホイールは本体のキューに溜まらず消える。
            SendMessageW(owner, msg, wParam, lParam);
            // Ctrl+ホイールで本体の倍率が変わると、メニューの倍率と押せるボタンも変わる。
            if (hwnd) {
                RefreshHover();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;

        case WM_CAPTURECHANGED:
            // 取られたままでは範囲外のクリックが届かない。
            if (reinterpret_cast<HWND>(lParam) != hwnd) {
                done = true;
            }
            return 0;

        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE) {
                done = true;
                return 0;
            }
            break;

        case WM_ACTIVATEAPP:
            if (wParam == FALSE) {
                done = true;
            }
            return 0;

        case WM_KEYDOWN:
            if (derived().OnKeyDown(wParam)) {
                if (!done && hwnd) {
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            // 何も選んでいないか、選んだ時点で反映済みなので、Enter も閉じるだけ。
            if (wParam == VK_ESCAPE || wParam == VK_RETURN) {
                done = true;
            }
            return 0;

        case WM_SYSKEYDOWN:
            if (wParam == VK_F4) {
                done = true;
                return 0;
            }
            break;

        case WM_CLOSE:
            done = true;
            return 0;

        case WM_DPICHANGED: {
            dpi_scale = DpiScaleFrom(static_cast<float>(HIWORD(wParam)));
            const RECT& suggested = *reinterpret_cast<const RECT*>(lParam);
            Place({ suggested.left, suggested.top });
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_NCDESTROY: {
            // オーナーと一緒に壊されたときもループを抜ける。
            const HWND destroyed = std::exchange(hwnd, nullptr);
            ReleaseTarget();
            done = true;
            return DefWindowProcW(destroyed, msg, wParam, lParam);
        }

        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

private:
    Derived& derived() noexcept
    {
        return static_cast<Derived&>(*this);
    }

    void HoverAt(POINT client)
    {
        hover_at = client;
        const auto [x, y] = PixelToDip(client.x, client.y, dpi_scale);
        if (const auto hit = derived().HitTest(x, y); hit != derived().hovered) {
            derived().hovered = hit;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    // カーソルの位置からホバーを引き直す。キャプチャしているので窓の外の動きも届き、外では何にも当たらずに消える。
    void RefreshHover()
    {
        POINT pt{};
        if (!GetCursorPos(&pt) || !ScreenToClient(hwnd, &pt)) {
            return;
        }
        HoverAt(pt);
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        auto* self = BindWindowInstance<Derived>(hwnd, msg, lParam);
        if (!self) {
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
        if (msg == WM_NCCREATE) {
            self->hwnd = hwnd;
        }
        return self->HandleMessage(msg, wParam, lParam);
    }

    // pos (左上) に width / height で置くときの外形。作業領域からはみ出すなら収める。
    RECT BoundsAt(POINT pos) const noexcept
    {
        const int pixel_w = DipToPixelCeil(width, dpi_scale);
        const int pixel_h = DipToPixelCeil(height, dpi_scale);
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfoW(MonitorFromPoint(pos, MONITOR_DEFAULTTONEAREST), &mi);
        // 作業領域より大きいときは左上端を優先する (std::clamp は lo > hi で使えない)。
        const int x = std::max(std::min(static_cast<int>(pos.x), static_cast<int>(mi.rcWork.right) - pixel_w), static_cast<int>(mi.rcWork.left));
        const int y = std::max(std::min(static_cast<int>(pos.y), static_cast<int>(mi.rcWork.bottom) - pixel_h), static_cast<int>(mi.rcWork.top));
        return { x, y, x + pixel_w, y + pixel_h };
    }

    void RunLoop() noexcept
    {
        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
        SetForegroundWindow(hwnd);
        SetFocus(hwnd);
        SetCapture(hwnd);

        modal_loop->RunUntil(done);

        if (GetCapture() == hwnd) {
            ReleaseCapture();
        }
        // 壊すときに前面が他のアプリへ移らないよう、まだ前面にいればオーナーへ返す (他のアプリへ移って閉じたときは奪わない)。
        if (hwnd && GetForegroundWindow() == hwnd) {
            SetForegroundWindow(owner);
        }
    }

    void ReleaseTarget() noexcept
    {
        swap_target.Reset();
        brushes = {};
    }

    // 本体のデバイスで描けなくなったら閉じる。借りたデバイスは本体が作り直すと解放されうるので、描画先は作り直さない。
    void DropDevice() noexcept
    {
        ReleaseTarget();
        done = true;
    }

    bool CreateDeviceResources()
    {
        // 本体のデバイスに窓のスワップチェーンを作って描く。
        if (!swap_target.Create(d3d, device, hwnd, dpi_scale * DEFAULT_DPI)) {
            return false;
        }
        const auto with_alpha = [](D2D1_COLOR_F c, float a) static noexcept {
            c.a = a;
            return c;
        };
        ID2D1DeviceContext* const dc = swap_target.dc();
        CreateSolidColorBrushOrFallback(dc, with_alpha(theme->Color(BrushId::Text), POPUP_FRAME_ALPHA), brushes.frame);
        CreateSolidColorBrushOrFallback(dc, theme->Color(BrushId::Splitter), brushes.border);
        CreateSolidColorBrushOrFallback(dc, theme->Color(BrushId::Text), brushes.text);
        CreateSolidColorBrushOrFallback(dc, with_alpha(theme->Color(BrushId::Text), POPUP_SUB_TEXT_ALPHA), brushes.sub);
        CreateSolidColorBrushOrFallback(dc, with_alpha(theme->Color(BrushId::Text), DISABLED_UI_ALPHA), brushes.gray);
        CreateSolidColorBrushOrFallback(dc, theme->Color(BrushId::PaneItemHover), brushes.hover);
        CreateSolidColorBrushOrFallback(dc, theme->Color(BrushId::Link), brushes.check);
        return true;
    }

    void Paint()
    {
        // 描画先を捨てた後 (デバイスロスト) は閉じるのを待つ。
        ID2D1DeviceContext* const dc = swap_target.dc();
        if (!dc) {
            return;
        }
        dc->BeginDraw();
        dc->Clear(theme->Color(BrushId::PaneBg));
        constexpr float half = POPUP_FRAME_WIDTH * 0.5f;
        const float corner = rounded ? POPUP_CORNER - half : 0.0f;
        const D2D1_ROUNDED_RECT frame{
            { half, half, width - half, height - half },
            corner,
            corner
        };
        dc->DrawRoundedRectangle(frame, brushes.frame.Get(), POPUP_FRAME_WIDTH);
        derived().PaintContent();
        if (!swap_target.EndDrawAndPresent()) {
            DropDevice();
        }
    }
};
