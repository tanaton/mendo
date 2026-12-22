#pragma once
// hit_test_service.h を app_state.h を読む全 TU へ広げないため分ける。
#include "app_events.h"
#include "app_state.h"
#include "document_utils.h"
#include "hit_test_service.h"
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

// イベント→アクション・コマンド変換と、ポインタの判定。App が実行する。状態は呼び出し側が持って渡す。
// ポインタの判定は、ホバーとクリックが同じ優先順位で判定するよう、AppState と確定したペイン配置だけから求める。
// px, py はクライアント座標 (物理 px)。
namespace app_controller {

// 割り当ての無いキーは nullopt。
std::optional<AppBinding> HandleKeyDown(const KeyDownEvent& event);

// タイトルバーのボタンの割り当て。ウィンドウの操作 (最小化・最大化・閉じる) と設定ダイアログは App が直接行うので nullopt。
std::optional<AppBinding> TitleBarClickBinding(TitleBarHitZone zone);

// 検索欄にフォーカスがあるときのキー。nullopt なら入力欄 (EDIT) に処理させる。
// 検索欄は開いている間フォーカスを持ち続けるので、入力欄が編集に使うキーだけ欄に任せ、それ以外は本体と同じ割り当てにする。
// search_has_selection は欄に選択があるか (SearchGroup::HasSelection)。無ければコピーを本文に回す。
std::optional<AppBinding> HandleSearchEditKeyDown(const KeyDownEvent& event, bool search_has_selection);

// 新しいウィンドウに渡す引数。path が空なら表示中の文書、ヘルプのようにファイルが無ければファイル一覧のフォルダを開く。
// anchor は開いた文書で飛ぶ見出し。戻り値は path・anchor・state の文字列を指す。
std::vector<std::wstring_view> NewWindowArgs(const AppState& state, std::wstring_view path, std::wstring_view anchor);

// window_dip は窓のクライアント座標 (DIP)。
MdPaneHitContext MakeMdPaneHitContext(const AppState& state, const PaneLayout& layout, DipPoint window_dip) noexcept;
std::optional<LinkHit> LinkAtHit(const AppState& state, const hit_test::HitResult& hit);
// hit の文字にある、描いている画像 (HitResult::on_image)。クリックで拡大表示に開く。リンクの中の画像は GitHub と同じくリンクを
// 開くので、呼ぶ側は LinkAtHit を先に見る (ホバーの手の形も同じ)。図のような右上のボタンは、行の中に並ぶ小さな画像 (バッジなど)
// に被るので、GitHub と同じくクリックで開く。
std::optional<ImageHit> ImageAtHit(const AppState& state, const hit_test::HitResult& hit);
bool IsOverMdScrollbar(const AppState& state, const PaneLayout& layout, float dip_x, float dip_y) noexcept;

// MD ペインで点が指す領域。
struct MdPaneHit {
    enum class Kind : uint8_t {
        SearchBar,
        NavButton,
        OverlayButton, // コピー / ダイアグラムコピー / 保存 / 拡大表示
        Scrollbar,
        Content,
        None, // 何も描いていない (読み込み中)
    };
    Kind kind = Kind::Content;
    SearchBarHitZone search_bar = SearchBarHitZone::None;
    NavDirection nav = NavDirection::None;
    OverlayButtonHit overlay_button{};
};
MdPaneHit ResolveMdPaneHit(const AppState& state, const MdPaneHitContext& hit_ctx, const PaneLayout& layout, float dip_x, float dip_y) noexcept;
// MD ペインの点にあるリンク。ボタン・スクロールバー・検索バーの上では、ホバーと同じくリンクとみなさない。
std::optional<LinkHit> LinkAtPoint(const AppState& state, const PaneLayout& layout, DipPoint window_dip);

// サイドペインで点が指すもの。
struct SidePaneHit {
    // ヘッダーの上。ボタンの外でもクリックは消費する。
    bool in_header = false;
    PaneHeaderButton button = PaneHeaderButton::None;
    // スクロールバーの上 (ヘッダーの外だけ見る)。
    bool scrollbar = false;
    // 点の高さにある項目。スクロールバーの上か、無ければ -1。
    int item = -1;
};
SidePaneHit ResolveSidePaneHit(const AppState& state, PaneTarget target, const PaneLayout& layout, float dip_x, float dip_y) noexcept;

// App が HCURSOR に写す。
enum class PointerCursor : uint8_t {
    Arrow,
    IBeam,
    Hand,
    SizeWE,
};
struct PointerHoverResult {
    // 各ゾーンは自分のホバーだけを書き、それ以外は既定値 (ホバー無し) のまま返して reducer に解除させる。
    PointerHoverAction hover;
    PointerCursor cursor = PointerCursor::Arrow;
};
// テキスト選択のドラッグ中、ポインタが本文の見えている範囲 visible の端か外にあるときに、SELECTION_SCROLL タイマーの 1 回で送る量。
// 離れるほど速い。中にあれば 0。
float SelectionScrollStep(const PaneRect& visible, float dip_y) noexcept;

// maximized は最大化ボタンの文言 (元に戻す) に使う。
PointerHoverResult ResolvePointerHover(const AppState& state, const PaneLayout& layout, int px, int py, bool maximized);

} // namespace app_controller
