#pragma once
#include "ui_types.h"
#include <windows.h>
#include <memory>
#include <optional>

class App;
class ConfigService;

class Win32Window final : public ModalLoop {
public:
    explicit Win32Window(ConfigService& config);
    ~Win32Window();

    bool Create(HINSTANCE hInstance, int nCmdShow);
    int RunMessageLoop();
    void RunUntil(const bool& done) override;
    // 以下はどれも呼び出し中に App::Dispatch へ入り直しうる (フォーカスの移動や入力欄の書き換えの通知)。
    // 検索の入力欄 (非表示の EDIT) にフォーカスを移し、[anchor, caret) を選択する。caret が -1 なら末尾まで。
    void FocusSearchEdit(int anchor, int caret);
    // 本体にフォーカスを戻す。clear_text なら入力欄を空にする (文書の切り替え)。
    void UnfocusSearch(bool clear_text);

    // 起動時の準備 (preload・スクロール位置・ファイルペインのフォルダ) は Create より前に App へ直接頼む。
    App& app() noexcept
    {
        return *app_;
    }

private:
    // WM_QUIT を受けたら終了コードを、done が立ったら nullopt を返す。
    std::optional<int> PumpMessages(const bool& done);
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT OnNcCalcSize(WPARAM wParam, LPARAM lParam);
    // スクリーン座標 pt での WM_NCHITTEST の結果。
    LRESULT HitTestNonClient(POINT pt) const noexcept;
    // 最大化時は HTNOWHERE を返す。
    LRESULT HitTestResizeFrame(POINT pt) const noexcept;
    LRESULT HitTestTitleBar(POINT pt) const noexcept;
    // マウス系のメッセージでなければ nullopt。
    std::optional<LRESULT> TryHandleMouseMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    // ホバーを出している場所。最大化ボタンは HTMAXBUTTON なので、非クライアントのメッセージで動く。
    enum class HoverArea : uint8_t {
        None,
        Client,
        MaximizeButton,
    };
    void EnterHover(HoverArea area);
    void LeaveHover(HoverArea area);
    void OnContextMenu(int screen_x, int screen_y);
    POINT KeyboardContextMenuPoint() const;
    void OnSize(WPARAM wParam, LPARAM lParam);
    void UpdateDwmFrame();
    void InitSystemMenu();
    void ResetWindowPlacement();
    // monitor の作業領域の中央に、既定の大きさで置く。
    void PlaceAtDefault(HMONITOR monitor);
    void SaveWindowPlacement();
    bool RestoreWindowPlacement(int nCmdShow);

    static LRESULT CALLBACK SearchEditProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData);
    LRESULT OnSearchEditKeyDown(HWND edit, UINT msg, WPARAM wParam, LPARAM lParam);
    void OnSearchEditChanged();
    bool EnsureSearchEdit();
    // EDIT は見えないので、置き場所は IME の変換窓の位置にしか効かない。
    void RepositionSearchEdit();
    // EDIT の選択を描画用の状態へ写す。向き (後ろ向きか) が分からなければ reducer に推定させる。
    void SyncSearchCaretFromEdit(std::optional<bool> backward = std::nullopt);

    void AwaitInitialParseBeforeDevice();

    HWND hwnd_ = nullptr;
    HWND search_edit_ = nullptr;
    HoverArea hover_area_ = HoverArea::None;
    bool was_minimized_ = false; // 直前が最小化状態だったかのフラグ（復元時の同期描画ガード用）

    ConfigService& config_;
    std::unique_ptr<App> app_;
};
