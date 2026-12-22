#include "window.h"
#include "app.h"
#include "config_service.h"
#include "i18n.h"
#include "win32_util.h"
#include "resource.h"
#include "ui_constants.h"
#include "profiler.h"
#include <windowsx.h>
#include <dwmapi.h>
#include <commctrl.h>
#include <imm.h>
#include <shellapi.h>
#include <algorithm>
#include <optional>

namespace {

constexpr wchar_t WINDOW_CLASS[] = L"mendoWindow";

// システムメニュー（タスクバー右クリック）のカスタムコマンドID
// 0xF000 以上はシステムのコマンド (SC_KEYMENU=0xF100 等) で、下位 4 bit はシステムが内部で使う (wParam & 0xFFF0 で比べる)
// ので、0xF000 未満で下位 4 bit が 0 の値にする
constexpr UINT SC_RESET_WINDOW = 0x0010;


// 自前の枠の太さ (px)。WM_DPICHANGED の中でも新しい DPI の値が要るので、持たずに毎回求める。
struct FrameMetrics {
    int border;
    int frame_y;
    int right_border;
};

FrameMetrics GetFrameMetrics(HWND hwnd) noexcept
{
    const UINT dpi = GetDpiForWindow(hwnd);
    const int padded = GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    return {
        .border = MulDiv(4, dpi, USER_DEFAULT_SCREEN_DPI),
        .frame_y = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + padded,
        .right_border = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + padded,
    };
}

// 最大化したウィンドウのクライアント領域 rc を、hwnd のモニタで自動的に隠れるタスクバーのある辺だけ内側へ寄せる。
// 「タスクバーを自動的に隠す」のモニタでは作業領域がモニタ全体なので、枠を除いたクライアント領域がモニタの矩形と一致する。
// シェルはそれを全画面のウィンドウとみなし、画面の端にポインタを当ててもタスクバーを出さない。標準の枠を持たない
// ウィンドウに共通の問題で、Chromium も同じ 2px を空けている。
void InsetForAutoHideTaskbar(HWND hwnd, RECT& rc) noexcept
{
    constexpr int kGapPx = 2;
    APPBARDATA state{ .cbSize = sizeof(state) };
    if ((SHAppBarMessage(ABM_GETSTATE, &state) & ABS_AUTOHIDE) == 0) {
        return;
    }
    MONITORINFO mi{ .cbSize = sizeof(mi) };
    if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
        return;
    }
    const auto has_bar = [&](UINT edge) noexcept {
        APPBARDATA bar{ .cbSize = sizeof(bar), .uEdge = edge, .rc = mi.rcMonitor };
        return SHAppBarMessage(ABM_GETAUTOHIDEBAREX, &bar) != 0;
    };
    if (has_bar(ABE_BOTTOM)) {
        rc.bottom -= kGapPx;
    }
    else if (has_bar(ABE_TOP)) {
        rc.top += kGapPx;
    }
    else if (has_bar(ABE_LEFT)) {
        rc.left += kGapPx;
    }
    else if (has_bar(ABE_RIGHT)) {
        rc.right -= kGapPx;
    }
}

// IME の変換の窓と候補の窓を、入力欄の下の x (edit のクライアント座標) に置く。EDIT は見えず、文字の幅も描いている
// 字形と違うので、EDIT のキャレット (EM_POSFROMCHAR) ではなく描いている位置 (App::GetSearchImeX) を渡す。
void PlaceImeWindows(HWND edit, LONG x)
{
    const HIMC himc = ImmGetContext(edit);
    if (!himc) {
        return;
    }
    RECT rc{};
    GetClientRect(edit, &rc);
    const POINT ime_pos = { x, rc.bottom - rc.top };
    COMPOSITIONFORM cf{};
    cf.dwStyle = CFS_POINT;
    cf.ptCurrentPos = ime_pos;
    ImmSetCompositionWindow(himc, &cf);
    CANDIDATEFORM cdf{};
    cdf.dwIndex = 0;
    cdf.dwStyle = CFS_CANDIDATEPOS;
    cdf.ptCurrentPos = ime_pos;
    ImmSetCandidateWindow(himc, &cdf);
    ImmReleaseContext(edit, himc);
}

// 確定前のコンポジション文字列 (D2D 描画用)。取得できなければ空。
std::wstring GetImeCompositionString(HIMC himc)
{
    const LONG bytes = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
    if (bytes <= 0) {
        return {};
    }
    std::wstring comp(static_cast<size_t>(bytes) / sizeof(wchar_t), L'\0');
    ImmGetCompositionStringW(himc, GCS_COMPSTR, comp.data(), static_cast<DWORD>(bytes));
    return comp;
}

std::wstring GetEditText(HWND edit)
{
    const int len = GetWindowTextLengthW(edit);
    std::wstring text(static_cast<size_t>(len), L'\0');
    text.resize(static_cast<size_t>(GetWindowTextW(edit, text.data(), len + 1)));
    return text;
}

} // namespace

Win32Window::Win32Window(ConfigService& config)
    : config_(config), app_(std::make_unique<App>(config, *this))
{
}
Win32Window::~Win32Window() = default;

bool Win32Window::Create(HINSTANCE hInstance, int nCmdShow)
{
    MENDO_PROFILE("Win32Window::Create");
    if (!RegisterWindowClass(WINDOW_CLASS, WndProc, LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON)), LoadCursorW(nullptr, IDC_ARROW), CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS)) {
        return false;
    }

    // 新しいウィンドウとして起動されたら、保存した配置より渡された位置と大きさを優先する。幅に CW_USEDEFAULT を渡すと
    // STARTUPINFO の値で作られる。作った後に動かすと別の DPI の画面へ移ったときに大きさが変わるので、最初からその位置に作る。
    const bool startup_placement = HasStartupPlacement();
    // 描画はフリップモデルのスワップチェーンが全面を覆うので、DWM のリダイレクト面 (クライアント領域分) は要らない。
    hwnd_ = CreateWindowExW(
        WS_EX_ACCEPTFILES | WS_EX_NOREDIRECTIONBITMAP,
        WINDOW_CLASS,
        L"mendo",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT,
        CW_USEDEFAULT, CW_USEDEFAULT,
        nullptr, nullptr, hInstance, this);

    if (!hwnd_) {
        return false;
    }
    const auto destroy = [this] {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
        return false;
    };

    if (!app_->Init(hwnd_)) {
        return destroy();
    }

    InitSystemMenu();
    UpdateDwmFrame();

    // 描画デバイスが無い間はクライアント領域が透けるので、最初のフレームを出すまで DWM に隠させる。
    SetCloaked(hwnd_, TRUE);
    // 新しいウィンドウの最大化は nCmdShow (STARTUPINFO の wShowWindow) で届く。
    if (startup_placement || !RestoreWindowPlacement(nCmdShow)) {
        if (!startup_placement) {
            PlaceAtDefault(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST));
        }
        ShowWindow(hwnd_, nCmdShow);
    }
    app_->LoadInitialDocument();
    AwaitInitialParseBeforeDevice();
    app_->TakeStartupMessages();
    if (!app_->CreateRenderDevice()) {
        return destroy();
    }
    // デバイスを待つ間に起動時の読み込みが終わっていれば、空のフレームを出さずに最初のフレームへ入れる。
    app_->TakeParseComplete();
    app_->TakeStartupMessages();
    UpdateWindow(hwnd_);
    SetCloaked(hwnd_, FALSE);

    return true;
}

void Win32Window::AwaitInitialParseBeforeDevice()
{
    // 読み込みが D3D デバイスの作成より先に終われば、可視範囲の計測を join 前 (作成の裏) で済ませる。
    // 作成が先に終わったら待たずに進み、結果は最初のフレームの直前に取り込む。
    if (!app_->IsLoadingInitialDocument()) {
        return;
    }
    const HANDLE device_ready = D3DPrefetchDoneEvent();
    for (;;) {
        // 先行作成が無くても、Attach の時点で出ていた結果はここで取り込む。
        if (app_->TakeParseComplete()) {
            return;
        }
        app_->TakeStartupMessages();
        // 確かめた後に届いたポストだけで起きる。他の通知 (画像の完了など) で起きたら確かめ直す。
        if (!device_ready || MsgWaitForMultipleObjects(1, &device_ready, FALSE, INFINITE, QS_POSTMESSAGE) != WAIT_OBJECT_0 + 1) {
            return;
        }
    }
}

void Win32Window::UpdateDwmFrame()
{
    MENDO_PROFILE("Win32Window::UpdateDwmFrame");
    // DWM の影とアニメーションを出すため 1px だけ広げる。キャプションボタンは自前で描くので大きく広げなくてよい。
    const MARGINS margins = { 0, 0, 1, 0 };
    DwmExtendFrameIntoClientArea(hwnd_, &margins);
    SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

int Win32Window::RunMessageLoop()
{
    constexpr bool kNever = false;
    return *PumpMessages(kNever);
}

void Win32Window::RunUntil(const bool& done)
{
    if (const auto exit_code = PumpMessages(done)) {
        PostQuitMessage(*exit_code);
    }
}

std::optional<int> Win32Window::PumpMessages(const bool& done)
{
    MSG msg{};

    for (;;) {
        // ハンドルは DispatchMessageW 中に変わりうるため毎回取得
        HANDLE handles[App::kMaxFileWatchEvents + 1];
        DWORD count = static_cast<DWORD>(app_->GetFileWatchEvents(handles));
        // 前のフレームの表示待ちの間は WM_PAINT で起きず、フレームが取れるのを待つ。
        // 描画側と同じ期限を付け、GPU が止まっても抜けられるようにする。
        const HANDLE frame_evt = app_->GetFrameWaitHandle();
        if (frame_evt) {
            handles[count++] = frame_evt;
        }
        const DWORD wake_mask = frame_evt ? (QS_ALLINPUT & ~QS_PAINT) : QS_ALLINPUT;
        // 空き時間の仕事がある間は待たない。その間はフレーム待ちの期限を数えないが、仕事が尽きれば数え直す。
        const bool idle_work = app_->HasIdleWork();
        const DWORD timeout = idle_work ? 0 : frame_evt ? Renderer::kFrameWaitTimeoutMs
                                                        : INFINITE;
        const DWORD wait = MsgWaitForMultipleObjects(count, handles, FALSE, timeout, wake_mask);

        if (wait == WAIT_TIMEOUT) {
            if (idle_work) {
                app_->RunIdleWork();
            }
            else {
                app_->OnFrameReady();
            }
        }
        else if (wait == WAIT_FAILED) {
            // ハンドル無効時のビジーループ防止
            MsgWaitForMultipleObjects(0, nullptr, FALSE, INFINITE, QS_ALLINPUT);
        }
        else if (wait < WAIT_OBJECT_0 + count) {
            // 待ちが成立したのは返ったハンドル 1 つだけ (フレームの waitable はシグナルを消費済み)。
            if (handles[wait - WAIT_OBJECT_0] == frame_evt) {
                app_->OnFrameReady();
            }
            else {
                app_->OnFileWatchEvent();
            }
        }

        // フレームが取れるまで WM_PAINT は取り出さずに残し、入力などを先に配る。
        // 配っている間に Present されると表示待ちに戻るので、取り出すたびに確かめる。
        const auto peek_flags = [this] {
            return app_->GetFrameWaitHandle() ? (PM_REMOVE | PM_QS_INPUT | PM_QS_POSTMESSAGE | PM_QS_SENDMESSAGE) : PM_REMOVE;
        };
        while (!done && PeekMessageW(&msg, nullptr, 0, 0, peek_flags())) {
            if (msg.message == WM_QUIT) {
                return static_cast<int>(msg.wParam);
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (done) {
            return std::nullopt;
        }
        // 入力を配り終えてもフレームが取れていなければ、待つ間に次のフレームの計測を済ませておく。
        if (app_->GetFrameWaitHandle() && GetUpdateRect(hwnd_, nullptr, FALSE)) {
            app_->PrepareFrame();
        }
    }
}

LRESULT CALLBACK Win32Window::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* self = BindWindowInstance<Win32Window>(hwnd, msg, lParam);
    if (!self) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    if (msg == WM_NCCREATE) {
        self->hwnd_ = hwnd;
    }
    return self->HandleMessage(msg, wParam, lParam);
}

LRESULT Win32Window::OnNcCalcSize(WPARAM wParam, LPARAM lParam)
{
    if (wParam != TRUE) {
        return DefWindowProcW(hwnd_, WM_NCCALCSIZE, wParam, lParam);
    }
    // NC 領域を除き、クライアント領域 = ウィンドウ全体。最大化したウィンドウは枠の厚さだけ作業領域からはみ出し、
    // 画面の外やタスクバーの下に隠れるので、その分を内側へ縮める。
    if (IsZoomed(hwnd_)) {
        const auto [border, frame_y, right_border] = GetFrameMetrics(hwnd_);
        auto& rc = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam)->rgrc[0];
        rc.top += frame_y;
        rc.left += right_border;
        rc.right -= right_border;
        rc.bottom -= frame_y;
        InsetForAutoHideTaskbar(hwnd_, rc);
    }
    return 0;
}

LRESULT Win32Window::HitTestNonClient(POINT pt) const noexcept
{
    ScreenToClient(hwnd_, &pt);

    if (const LRESULT frame_hit = HitTestResizeFrame(pt); frame_hit != HTNOWHERE) {
        return frame_hit;
    }
    return HitTestTitleBar(pt);
}

LRESULT Win32Window::HitTestResizeFrame(POINT pt) const noexcept
{
    if (IsZoomed(hwnd_)) {
        return HTNOWHERE;
    }

    const auto [border, frame_y, right_border] = GetFrameMetrics(hwnd_);

    RECT rc{};
    if (!GetClientRect(hwnd_, &rc)) {
        return HTNOWHERE;
    }

    const bool left = pt.x < border;
    const bool right = pt.x >= rc.right - right_border;
    if (pt.y < frame_y) {
        return left ? HTTOPLEFT : (right ? HTTOPRIGHT : HTTOP);
    }
    if (pt.y >= rc.bottom - border) {
        return left ? HTBOTTOMLEFT : (right ? HTBOTTOMRIGHT : HTBOTTOM);
    }
    if (left) {
        return HTLEFT;
    }
    if (!right) {
        return HTNOWHERE;
    }
    // 右辺: スクロールバー領域は HTCLIENT を優先するが、最外側 border はリサイズを優先
    if (pt.x < rc.right - border) {
        const auto dip = PixelToDip(pt.x, pt.y, app_->GetDpiScale());
        if (app_->IsOverMdScrollbar(dip.x, dip.y)) {
            return HTCLIENT;
        }
    }
    return HTRIGHT;
}

LRESULT Win32Window::HitTestTitleBar(POINT pt) const noexcept
{
    const auto [dip_x, dip_y] = PixelToDip(pt.x, pt.y, app_->GetDpiScale());
    if (dip_y >= TitleBar::BASE_HEIGHT) {
        return HTCLIENT;
    }

    const auto zone = app_->TitleBarHitTest(dip_x, dip_y);
    if (zone == TitleBarHitZone::Icon) {
        return HTSYSMENU; // システムメニュー表示（ダブルクリックで閉じる）
    }
    // HTMAXBUTTON を返すと、Windows 11 がホバーでスナップレイアウトを出す。マウスは非クライアントのメッセージで届く。
    if (zone == TitleBarHitZone::Maximize && app_->HasSnapLayouts()) {
        return HTMAXBUTTON;
    }
    if (IsTitleBarButton(zone)) {
        return HTCLIENT; // カスタムボタンはWM_LBUTTONDOWNで処理
    }
    return HTCAPTION;
}

std::optional<LRESULT> Win32Window::TryHandleMouseMessage(UINT msg, WPARAM wParam, LPARAM lParam)
{
    // WM_MOUSEWHEEL / WM_CONTEXTMENU と非クライアントのメッセージではスクリーン座標、それ以外はクライアント座標。
    const int x = GET_X_LPARAM(lParam);
    const int y = GET_Y_LPARAM(lParam);

    switch (msg) {
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP: {
        if (app_->IsInModalLoop()) {
            return 0;
        }
        const bool handled = (msg == WM_RBUTTONDOWN) ? app_->OnRButtonDown(x, y) : app_->OnRButtonUp(x, y);
        return handled ? 0 : DefWindowProcW(hwnd_, msg, wParam, lParam);
    }

    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        app_->OnLButtonDown(x, y, msg == WM_LBUTTONDBLCLK);
        return 0;

    case WM_LBUTTONUP:
        app_->OnLButtonUp(x, y);
        return 0;

    case WM_MBUTTONDOWN:
        app_->OnMButtonDown(x, y);
        return 0;

    case WM_MOUSEMOVE:
        if (!tracking_mouse_) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd_;
            TrackMouseEvent(&tme);
            tracking_mouse_ = true;
        }
        over_maximize_ = false;
        if (wParam & MK_LBUTTON) {
            app_->OnMouseMove(x, y);
        }
        else if (wParam & MK_RBUTTON) {
            app_->OnRButtonMove(x, y);
        }
        else {
            app_->OnMouseHover(x, y);
        }
        return 0;

    case WM_NCMOUSEMOVE:
        if (wParam != HTMAXBUTTON) {
            LeaveMaximizeButton();
            return std::nullopt;
        }
        if (!std::exchange(over_maximize_, true)) {
            TRACKMOUSEEVENT tme{ .cbSize = sizeof(tme), .dwFlags = TME_LEAVE | TME_NONCLIENT, .hwndTrack = hwnd_ };
            TrackMouseEvent(&tme);
        }
        if (POINT pt{ x, y }; ScreenToClient(hwnd_, &pt)) {
            app_->OnMouseHover(pt.x, pt.y);
        }
        return 0;

    case WM_NCMOUSELEAVE:
        LeaveMaximizeButton();
        return std::nullopt;

    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONDBLCLK:
    case WM_NCLBUTTONUP:
        // DefWindowProc に渡すと、昔の見た目のボタンを描く。
        if (wParam != HTMAXBUTTON) {
            return std::nullopt;
        }
        if (POINT pt{ x, y }; msg != WM_NCLBUTTONUP && ScreenToClient(hwnd_, &pt)) {
            app_->OnLButtonDown(pt.x, pt.y, msg == WM_NCLBUTTONDBLCLK);
        }
        return 0;

    case WM_MOUSELEAVE:
        tracking_mouse_ = false;
        // 最大化ボタンへ移ったときは、そちらのホバーを消さない。
        if (!over_maximize_) {
            app_->Dispatch(MouseLeaveAction{});
        }
        return 0;

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            return TRUE;
        }
        return DefWindowProcW(hwnd_, msg, wParam, lParam);

    case WM_MOUSEWHEEL: {
        const short wheel_delta = GET_WHEEL_DELTA_WPARAM(wParam);
        const auto keys = LOWORD(wParam);
        POINT pt = { x, y };
        ScreenToClient(hwnd_, &pt);
        if (keys & MK_CONTROL) {
            // ズームは 1 段ごとに全体を組み直すので、その間に溜まったノッチをまとめて 1 回で反映する。
            // ズームする領域は最初のノッチの位置で決める。
            int total_delta = wheel_delta;
            for (MSG next; PeekMessageW(&next, hwnd_, WM_MOUSEWHEEL, WM_MOUSEWHEEL, PM_NOREMOVE) && (LOWORD(next.wParam) & MK_CONTROL);) {
                PeekMessageW(&next, hwnd_, WM_MOUSEWHEEL, WM_MOUSEWHEEL, PM_REMOVE);
                total_delta += GET_WHEEL_DELTA_WPARAM(next.wParam);
            }
            app_->OnMouseWheel(pt.x, pt.y, total_delta, true);
        }
        else if (keys & MK_SHIFT) {
            // Shift+Wheel は横スクロール扱い。Web ブラウザの慣習に合わせ wheel-down を右スクロールに反転する。
            app_->Dispatch(HWheelAction{ -wheel_delta, GetTickCount64(), /*swipe=*/false });
        }
        else {
            app_->OnMouseWheel(pt.x, pt.y, wheel_delta, false);
        }
        return 0;
    }

    case WM_MOUSEHWHEEL:
        app_->Dispatch(HWheelAction{ GET_WHEEL_DELTA_WPARAM(wParam), GetTickCount64() });
        return 0;

    case WM_CONTEXTMENU:
        OnContextMenu(x, y);
        return 0;

    case WM_XBUTTONDOWN: {
        const WORD button = GET_XBUTTON_WPARAM(wParam);
        if (button == XBUTTON1) {
            app_->Dispatch(NavigateHistoryAction{ .forward = false });
        }
        else if (button == XBUTTON2) {
            app_->Dispatch(NavigateHistoryAction{ .forward = true });
        }
        return TRUE;
    }

    default:
        return std::nullopt;
    }
}

void Win32Window::LeaveMaximizeButton()
{
    if (std::exchange(over_maximize_, false)) {
        app_->Dispatch(MouseLeaveAction{});
    }
}

void Win32Window::OnContextMenu(int screen_x, int screen_y)
{
    // システムメニューやポップアップのモーダルループ中に WM_CONTEXTMENU が届いても、独自メニューを重ねて開かない。
    if (app_->IsInModalLoop()) {
        return;
    }
    // キーボード起動 (VK_APPS / Shift+F10) は lParam が座標を持たない
    if (screen_x == -1 && screen_y == -1) {
        const POINT pt = KeyboardContextMenuPoint();
        app_->OnContextMenu(pt.x, pt.y);
        return;
    }
    POINT pt = { screen_x, screen_y };
    ScreenToClient(hwnd_, &pt);
    if (PixelToDip(static_cast<float>(pt.y), app_->GetDpiScale()) < TitleBar::BASE_HEIGHT) {
        return;
    }
    app_->OnContextMenu(screen_x, screen_y);
}

POINT Win32Window::KeyboardContextMenuPoint() const
{
    // カーソルがクライアント内にあればその位置、なければクライアント中央 (スクリーン座標)。
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    POINT pt{};
    if (GetCursorPos(&pt)) {
        POINT client = pt;
        ScreenToClient(hwnd_, &client);
        if (PtInRect(&rc, client)) {
            return pt;
        }
    }
    pt = { (rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2 };
    ClientToScreen(hwnd_, &pt);
    return pt;
}

LRESULT Win32Window::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (const auto result = TryHandleMouseMessage(msg, wParam, lParam)) {
        return *result;
    }

    switch (msg) {
    case WM_NCCALCSIZE:
        return OnNcCalcSize(wParam, lParam);

    case WM_NCHITTEST:
        return HitTestNonClient({ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) });

    case WM_PAINT:
        app_->OnPaint();
        return 0;

    case WM_SIZE:
        OnSize(wParam, lParam);
        return 0;

    case WM_ACTIVATE:
        app_->Dispatch(ActivateAction{ LOWORD(wParam) != WA_INACTIVE });
        return DefWindowProcW(hwnd_, msg, wParam, lParam);

    case WM_SETFOCUS:
        // 検索バーを開いたまま本体が再びアクティブになる (ほかのアプリやポップアップから戻る) と、DefWindowProc はフォーカスを
        // 本体に置く。入力欄へ渡さないと、キャレットは出ているのに文字が入らず、Ctrl+F はバーを閉じる。
        // 閉じるときの SetFocus(hwnd_) (UnfocusSearch) は、バーを非表示にした後なのでここを通らない。
        if (search_edit_ && app_->IsSearchBarVisible()) {
            SetFocus(search_edit_);
        }
        return 0;

    case WM_ACTIVATEAPP:
        app_->OnActivateApp(wParam != FALSE);
        return 0;

    case WM_ENTERSIZEMOVE:
        app_->Dispatch(EnterSizeMoveAction{});
        return 0;

    case WM_EXITSIZEMOVE:
        app_->Dispatch(ExitSizeMoveAction{});
        return 0;

    case WM_KEYDOWN:
        app_->OnKeyDown(wParam, lParam);
        return 0;

    case WM_SYSKEYDOWN:
        // Alt+←/→ は WM_KEYDOWN ではなくこちらで届く。割り当ての無いキーは Alt+F4 等のシステム処理に回す。
        if (app_->OnKeyDown(wParam, lParam)) {
            return 0;
        }
        break;

    case WM_COMMAND:
        if (HIWORD(wParam) == EN_CHANGE && reinterpret_cast<HWND>(lParam) == search_edit_) {
            OnSearchEditChanged();
            return 0;
        }
        break;

    case WM_DROPFILES:
        app_->OnDropFiles(reinterpret_cast<HDROP>(wParam));
        return 0;

    case WM_DPICHANGED:
        app_->Dispatch(DpiChangedAction{ HIWORD(wParam), *reinterpret_cast<const RECT*>(lParam) });
        UpdateDwmFrame();
        return 0;

    case WM_TIMER:
        app_->HandleTimer(wParam);
        return 0;

    case WM_ENTERMENULOOP:
    case WM_EXITMENULOOP:
        app_->OnModalLoop(msg == WM_ENTERMENULOOP);
        return 0;

    case WM_INITMENUPOPUP:
        // 設定で言語を切り替えても追従するよう、開くたびに今の言語の文言にする (ほかの文言も使うたびに引く)。
        if (HIWORD(lParam)) {
            ModifyMenuW(reinterpret_cast<HMENU>(wParam), SC_RESET_WINDOW, MF_BYCOMMAND | MF_STRING, SC_RESET_WINDOW, i18n::S().menu_reset_window.data());
        }
        break;

    case WM_SYSCOMMAND:
        if ((wParam & 0xFFF0) == SC_RESET_WINDOW) {
            ResetWindowPlacement();
            return 0;
        }
        break;

    case WM_CAPTURECHANGED:
        // 自分自身への SetCapture (ドラッグ開始) でも届くため、喪失時のみ処理する
        if (reinterpret_cast<HWND>(lParam) != hwnd_) {
            app_->Dispatch(CaptureChangedAction{});
        }
        return 0;

    case WM_CLOSE:
        // 起動時と揃えて DWM の閉じるアニメーションを出さない。DestroyWindow 内の非表示化より前に隠す必要がある。
        SetCloaked(hwnd_, TRUE);
        break;

    case WM_ENDSESSION:
        // ログオフ・シャットダウンでは WM_DESTROY が来ないままプロセスが終わるため、ここで終了処理 (設定保存) を通す。
        if (wParam) {
            DestroyWindow(hwnd_);
        }
        return 0;

    case WM_DESTROY:
        if (app_->IsInitialized()) {
            SaveWindowPlacement();
        }
        // dwRefData に this を渡しているので、破棄後の SearchEditProc が dangling pointer を踏まないよう先に外す。
        if (search_edit_) {
            RemoveWindowSubclass(search_edit_, SearchEditProc, 0);
        }
        app_->OnDestroy();
        PostQuitMessage(0);
        return 0;

    case WM_NCRBUTTONDOWN:
        // システムメニュー表示中に右クリックメニューが重なるのを防ぐ
        if (wParam == HTSYSMENU) {
            return 0;
        }
        break;

    default:
        // App のワーカーが仕事の終わりを知らせる app_msg。
        if (app_->OnAppMessage(msg)) {
            return 0;
        }
        break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

void Win32Window::OnSize(WPARAM wParam, LPARAM lParam)
{
    // Windows 11 は SIZE_MINIMIZED で (0,0) ではなくタスクバーのサムネイルの寸法 (例: 237×39) を通知する。そのまま
    // ResizeBuffers するとスワップチェーンがその大きさになり、DWM の合成でアプリの大きさへ引き伸ばされてフラッシュする。
    if (wParam == SIZE_MINIMIZED) {
        was_minimized_ = true;
        app_->OnMinimize();
        return;
    }
    app_->Dispatch(ResizeAction{ LOWORD(lParam), HIWORD(lParam) });
    RepositionSearchEdit();
    // ResizeBuffers 直後のバックバッファは未定義なので、DWM が復元アニメーションでそれを合成する前に同期的に
    // WM_PAINT を走らせて新しいフレームを Present する。対話的なリサイズでは要らないので、最小化からの復元に限る。
    // 最小化中の WM_PAINT は描かずに捨てているので、無効化してから描かせる。
    if (was_minimized_ && (wParam == SIZE_RESTORED || wParam == SIZE_MAXIMIZED)) {
        InvalidateRect(hwnd_, nullptr, FALSE);
        UpdateWindow(hwnd_);
        was_minimized_ = false;
    }
}

void Win32Window::InitSystemMenu()
{
    MENDO_PROFILE("Win32Window::InitSystemMenu");
    const HMENU menu = GetSystemMenu(hwnd_, FALSE);
    if (menu) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, SC_RESET_WINDOW, i18n::S().menu_reset_window.data());
    }
}

void Win32Window::ResetWindowPlacement()
{
    if (IsZoomed(hwnd_) || IsIconic(hwnd_)) {
        ShowWindow(hwnd_, SW_RESTORE);
    }

    PlaceAtDefault(MonitorFromPoint({}, MONITOR_DEFAULTTOPRIMARY));
}

void Win32Window::PlaceAtDefault(HMONITOR monitor)
{
    MONITORINFO mi{ .cbSize = sizeof(mi) };
    if (!GetMonitorInfoW(monitor, &mi)) {
        return;
    }
    constexpr UINT kFlags = SWP_NOZORDER | SWP_NOACTIVATE;
    // DPI の違う画面へ移ると大きさが変わるので、先に移して、その画面の DPI で大きさを決める。
    SetWindowPos(hwnd_, nullptr, mi.rcWork.left, mi.rcWork.top, 0, 0, kFlags | SWP_NOSIZE);
    const RECT r = DefaultWindowRect(mi.rcWork, GetDpiForWindow(hwnd_));
    SetWindowPos(hwnd_, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, kFlags | SWP_FRAMECHANGED);
}

void Win32Window::SaveWindowPlacement()
{
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (!GetWindowPlacement(hwnd_, &wp)) {
        return;
    }
    const auto& rc = wp.rcNormalPosition;
    session::SaveWindowPlacement(
        config_,
        {
            .x = rc.left,
            .y = rc.top,
            .width = rc.right - rc.left,
            .height = rc.bottom - rc.top,
            // 最小化中に閉じた場合も、元が最大化だったかを正しく保存する
            .maximized = (wp.showCmd == SW_SHOWMAXIMIZED) || ((wp.showCmd == SW_SHOWMINIMIZED) && (wp.flags & WPF_RESTORETOMAXIMIZED)),
        });
}

bool Win32Window::RestoreWindowPlacement(int nCmdShow)
{
    const auto saved = session::LoadWindowPlacement(config_);
    // 未保存ならデフォルト表示へフォールバックさせる
    if (saved.width == 0) {
        return false;
    }
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    wp.rcNormalPosition = { saved.x, saved.y, saved.x + saved.width, saved.y + saved.height };
    const auto show = PlacementShowFor(nCmdShow, saved.maximized);
    wp.showCmd = show.show_cmd;
    wp.flags = show.flags;

    SetWindowPlacement(hwnd_, &wp);
    return true;
}

LRESULT CALLBACK Win32Window::SearchEditProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR /*uIdSubclass*/, DWORD_PTR dwRefData)
{
    auto* self = reinterpret_cast<Win32Window*>(dwRefData);

    switch (msg) {
    case WM_CHAR:
        // 単行EDITは\rを受け取るとビープ音を鳴らすので抑制
        if (wParam == L'\r') {
            return 0;
        }
        // 欄のコピーと切り取り (Ctrl+C・Ctrl+X の文字と WM_COPY・WM_CUT) は EDIT に任せる。ほかのプロセスがクリップボードを
        // 開いていると黙って失敗するが、押し直せば済むので、本文のコピーのように開き直して知らせる横取りはしない。
        break;

    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: // Alt+←/→
        return self->OnSearchEditKeyDown(hwnd, msg, wParam, lParam);

    case WM_IME_STARTCOMPOSITION:
        // 開いた後のペインの開閉やスプリッタのドラッグで入力欄は動くので、変換を始めるたびに置き直す。
        self->RepositionSearchEdit();
        PlaceImeWindows(hwnd, self->app_->GetSearchImeX());
        // DefSubclassProcに渡すと非表示EDITのデフォルト処理で位置が上書きされるため、ここでreturn
        return 0;

    case WM_IME_COMPOSITION: {
        if (!(lParam & GCS_COMPSTR)) {
            break;
        }
        if (const HIMC himc = ImmGetContext(hwnd)) {
            self->app_->Dispatch(ImeCompositionAction{ GetImeCompositionString(himc) });
            ImmReleaseContext(hwnd, himc);
        }
        const LRESULT result = DefSubclassProc(hwnd, msg, wParam, lParam);
        // 長い変換は欄の中で左へずれるので、描いている変換の左端へ置き直す (EDIT の既定の処理の後に上書きする)。
        PlaceImeWindows(hwnd, self->app_->GetSearchImeX());
        return result;
    }

    case WM_IME_ENDCOMPOSITION:
        self->app_->Dispatch(ImeCompositionAction{});
        break;

    default:
        break;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT Win32Window::OnSearchEditKeyDown(HWND edit, UINT msg, WPARAM wParam, LPARAM lParam)
{
    // 検索欄を閉じたときのフォーカスは、閉じる副作用 (UnfocusSearch) が本体へ戻す。
    if (app_->OnSearchEditKeyDown(wParam, lParam)) {
        return 0;
    }
    const LRESULT result = DefSubclassProc(edit, msg, wParam, lParam);
    // キャレットは D2D 側で描くので、EDIT が動かしたキャレット位置を描画用の状態へ写す。
    SyncSearchCaretFromEdit();
    return result;
}

void Win32Window::OnSearchEditChanged()
{
    app_->Dispatch(SearchTextChangedAction{ GetEditText(search_edit_) });
    SyncSearchCaretFromEdit();
}

// IME のため検索の入力は非表示の EDIT で受ける。EDIT は comctl32 を読み込ませるので、初めて検索するときに作る。
bool Win32Window::EnsureSearchEdit()
{
    if (!search_edit_) {
        search_edit_ = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 1, 1, hwnd_, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (search_edit_) {
            SetWindowSubclass(search_edit_, SearchEditProc, 0, reinterpret_cast<DWORD_PTR>(this));
        }
    }
    return search_edit_ != nullptr;
}

void Win32Window::FocusSearchEdit(int anchor, int caret)
{
    if (!EnsureSearchEdit()) {
        return;
    }
    // 入力欄のドラッグ選択ではマウスが動くたびに呼ばれるので、フォーカス済みなら選択を変えるだけにする。
    if (GetFocus() != search_edit_) {
        RepositionSearchEdit();
        SetFocus(search_edit_);
    }
    SendMessageW(search_edit_, EM_SETSEL, anchor, caret);
    // 向きは呼び出し側が知っている (caret -1 は末尾で前向き)。
    SyncSearchCaretFromEdit(caret >= 0 && caret < anchor);
}

void Win32Window::UnfocusSearch(bool clear_text)
{
    // 入力欄の外のフォーカス (開いているポップアップ) は動かさない。SetFocus は本体を活性化し、ポップアップを閉じる。
    if (search_edit_ && GetFocus() == search_edit_) {
        SetFocus(hwnd_);
    }
    // 呼び出し側が先に検索を空にしているので、EN_CHANGE の SearchTextChangedAction は何もせず終わる。
    if (clear_text && search_edit_) {
        SetWindowTextW(search_edit_, L"");
    }
}

void Win32Window::RepositionSearchEdit()
{
    if (!search_edit_ || !app_->IsSearchBarVisible()) {
        return;
    }
    const RECT rc = app_->GetSearchEditRect();
    SetWindowPos(search_edit_, nullptr, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, SWP_NOZORDER | SWP_NOACTIVATE);
}

void Win32Window::SyncSearchCaretFromEdit(std::optional<bool> backward)
{
    DWORD sel_start = 0;
    DWORD sel_end = 0;
    SendMessageW(search_edit_, EM_GETSEL, reinterpret_cast<WPARAM>(&sel_start), reinterpret_cast<LPARAM>(&sel_end));
    const int lo = static_cast<int>(sel_start);
    const int hi = static_cast<int>(sel_end);
    if (!backward) {
        app_->Dispatch(SearchSelectionAction{ lo, hi, /*ordered=*/true });
    }
    else {
        app_->Dispatch(*backward ? SearchSelectionAction{ hi, lo } : SearchSelectionAction{ lo, hi });
    }
}
