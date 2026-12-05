#include "app.h"
#include "app_constants.h"
#include "ascii_util.h"
#include "document_utils.h"
#include "file_io.h"
#include "i18n.h"
#include "layout_computer.h"
#include "layout.h"
#include "context_menu.h"
#include "chrome_layout.h"
#include "pane_layout.h"
#include "settings_dialog.h"
#include "profiler.h"
#include "resource.h"
#include "string_convert.h"
#include "titlebar.h"
#include "tooltip.h"
#include "ui_constants.h"
#include "win32_util.h"
#include "window.h"
#include <psapi.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <functional>
#include <memory_resource>
#include <thread>
#include <tuple>
#include <utility>

namespace {

// クリック判定距離の二乗（ドラッグ選択とクリックを区別するための閾値）
constexpr int CLICK_DISTANCE_THRESHOLD_SQ = 25;
constexpr float SPINNER_ROTATION_INCREMENT = 0.15f;

bool IsEditableTextFile(std::wstring_view path)
{
    return path_util::IsMarkdownFile(path) || ascii_util::iequal(path_util::ExtensionView(path), L".txt");
}

// flags は WM_KEYDOWN の lParam。
KeyDownEvent CurrentKeyDownEvent(WPARAM key, LPARAM flags) noexcept
{
    constexpr LPARAM kPreviousKeyState = 1 << 30;
    return { static_cast<int>(key), IsKeyDown(VK_CONTROL), IsKeyDown(VK_SHIFT), IsKeyDown(VK_MENU), (flags & kPreviousKeyState) != 0 };
}

// ズームの対象。ペインの指定が無ければ本文 (スプリッタの上も本文)。
ZoomLevel& ZoomOf(AppState& state, std::optional<PaneTarget> pane) noexcept
{
    return pane ? state.view.panes.SidePaneZoom(*pane) : state.view.viewport.Zoom();
}

// ワーカーが仕事の終わりを知らせる関数。msg を窓に投げ、UI スレッドの OnAppMessage で受け取る。
// コピーできるように、move_only_function にせずラムダのまま返す (列挙のたびに作るスレッドへ渡す)。
auto PostTo(HWND hwnd, UINT msg)
{
    return [hwnd, msg] { ::PostMessageW(hwnd, msg, 0, 0); };
}

} // namespace

bool App::Init(HWND hwnd)
{
    hwnd_ = hwnd;

    // 書式とブラシを 1 回で作るため、保存済みテーマ/ズームを Renderer 初期化前に読む。
    state_.view.viewport.Zoom() = session::LoadZoomLevel(config_);
    theme_service_.Init(session::LoadDarkMode(config_), state_.view.viewport.Zoom());
    const Theme& theme = theme_service_.GetTheme();
    if (!renderer_.Init(hwnd_, theme)) {
        return false;
    }
    measurer_.SetFactory(renderer_.GetDWriteFactory());
    measurer_.SetInlineMath(&inline_math_);
    measurer_.SetInlineImages(&inline_images_);
    inline_math_.SetWake(PostTo(hwnd_, app_msg::INLINE_MATH_REQUESTED));
    if (!layout_engine_.Init(&measurer_, theme)) {
        return false;
    }
    layout_engine_.SetTableJobs(&table_jobs_);
    table_jobs_.SetWake(PostTo(hwnd_, app_msg::TABLE_MEASURED));
    renderer_.SetPaneItemFonts(&measurer_.BodyFonts());

    measurer_.SetScheduler(&layout_scheduler_);

    // PixelToDip 用に DPI スケールをキャッシュ（DpiChangedAction でも更新する）。
    state_.window.cached_dpi_scale = DpiScaleFrom(static_cast<float>(GetDpiForWindow(hwnd_)));

    clipboard_manager_.Init(hwnd_, &mermaid_renderer_, renderer_.GetWICFactory(), [this](std::wstring_view m) { ShowToast(m); });

    // 結果を待っていた図と、拡大表示に出す図を要求し直して反映する。
    const auto request_diagrams = [this] { resource_manager_.RequestMermaidRenders(); };
    mermaid_renderer_.Init(hwnd_, renderer_.GetD2DFactory(), renderer_.GetWICFactory(), renderer_.GetDWriteFactory(), scheduler_,
                           &MermaidRenderer::CreateBundledPele,
                           {
                               .on_update = request_diagrams,
                               .wake = PostTo(hwnd_, app_msg::MERMAID_JOB_DONE),
                               .set_trim_timer = [this](UINT ms) { SetTimer(app_timer::Id::PELE_TRIM, ms); },
                               .kill_trim_timer = [this] { KillTimer(app_timer::Id::PELE_TRIM); },
                           });
    zoom_viewer_.Init(hwnd_, renderer_.GetDWriteFactory(), renderer_.GetWICFactory(), scheduler_, &ZoomWindow::Open,
                      {
                          .on_update = request_diagrams,
                          .wake = PostTo(hwnd_, app_msg::VIEWER_IMAGE_DECODED),
                          .on_failed = [this](std::wstring_view message) { ShowToast(message); },
                      });

    image_loader_.Init(renderer_.GetWICFactory(), hwnd_, scheduler_, PostTo(hwnd_, app_msg::IMAGE_LOADED));

    if (theme_service_.IsDarkMode()) {
        ApplyDarkModeToWindow(hwnd_, true);
    }

    cursors_.Load();

    state_.window.titlebar.UpdateLayout(renderer_.GetSize().width);

    session::LoadPanes(config_, state_.view.panes);

    // フォルダの列挙はネットワークドライブなどで数百 ms かかるので、描画を待たせずに別スレッドで行う。
    // 共有 scheduler の画像デコード待ちの後ろに並ばないよう専用スレッドにする。
    state_.file_explorer.SetAsyncLister([wake = PostTo(hwnd_, app_msg::FILE_LISTED), slot = file_listing_](std::wstring dir, uint32_t request) {
        std::thread([wake, slot, dir = std::move(dir), request] {
            auto entries = FileExplorer::List(dir);
            {
                // 先に始めた遅い列挙が、まだ受け取っていない新しい結果を上書きしないようにする。
                const std::lock_guard lock(slot->mutex);
                if (!slot->result || slot->result->first < request) {
                    slot->result.emplace(request, std::move(entries));
                }
            }
            wake();
        }).detach();
    });
    // 起動時に表示するなら、D3D デバイスの作成と並行して列挙を始めておく。
    if (state_.view.panes.IsSidePaneVisible(PaneTarget::File)) {
        state_.file_explorer.EnsureListed();
    }

    tooltip_.Init(hwnd_, std::to_underlying(app_timer::Id::TOOLTIP));
    tooltip_.ApplyDarkMode(theme_service_.IsDarkMode());

    initialized_ = true;
    return true;
}

bool App::CreateRenderDevice()
{
    renderer_.PrepareChrome(BuildTitleBarRenderState(), BuildSidePaneState(ComputePaneLayout(state_)));
    AwaitImageFoldersBeforeDevice();
    if (!renderer_.CreateDevice()) {
        return false;
    }
    // 作成前に始めたデコードは WIC ビットマップなので、取り消さずに新しい RT で使う。
    ShareRenderTarget();
    // デバイスを待つ間に終わった読み込みを、完了通知を待たずに最初のフレームへ入れる。
    // 届いた後で入ると高さが変わって表示が跳ねるので、時間予算で切らずに全部入れる。
    constexpr auto kNoDeadline = std::chrono::steady_clock::time_point::max();
    resource_manager_.OnImagesDecoded(kNoDeadline);
    mermaid_renderer_.ProcessJobResults(kNoDeadline);
    return true;
}

void App::AwaitImageFoldersBeforeDevice()
{
    // 文書の画像は、画像のフォルダの監視を worker で開き終えてから頼む (ResourceManager)。開き終えるのを D3D の作成の裏で
    // 待って頼めば、デコードも作成の裏で進んで最初のフレームに入る。待たないと頼むのが最初のフレームの後になり、画像が
    // 幅 0 で出てから寸法が届いて本文が動く
    const HANDLE device_ready = D3DPrefetchDoneEvent();
    while (device_ready && resource_manager_.IsOpeningImageFolders()) {
        HANDLE handles[kMaxFileWatchEvents + 1]{ device_ready };
        const auto count = static_cast<DWORD>(1 + GetFileWatchEvents(std::span{ handles }.subspan(1)));
        // 作成が先に終われば待たない (画像は最初のフレームの後に頼む)。
        const DWORD wait = WaitForMultipleObjects(count, handles, FALSE, INFINITE);
        if (wait == WAIT_OBJECT_0 || wait >= WAIT_OBJECT_0 + count) {
            return;
        }
        OnFileWatchEvent();
    }
}

void App::ShareRenderTarget()
{
    auto* const rt = renderer_.GetRenderTarget();
    mermaid_renderer_.SetRenderTarget(rt);
    zoom_viewer_.SetRenderTarget(rt, renderer_.GetD3DDevice(), renderer_.GetD2DDevice());
    image_loader_.SetRenderTarget(rt);
}

void App::OnRenderDeviceRecreated()
{
    ShareRenderTarget();
    resource_manager_.OnRenderDeviceRecreated();
    // インライン数式の描画命令はデバイスに依らないので残す。待たせた読み込みの結果を受け取る。
    mermaid_renderer_.ProcessJobResults();
}

void App::LoadInitialDocument()
{
    // 窓の大きさが決まったので、先読みに本文の幅を渡す (パースが終わる前なら、推定がこの幅で済む)。
    load_coordinator_.SetContentWidth(MdContentWidth(state_));
    // 結果は出ていても通知で届く。Win32Window::Create が最初のフレームより前に取り込む。
    if (load_coordinator_.Attach(PostTo(hwnd_, app_msg::PARSE_COMPLETE))) {
        ScheduleLoadingAnimation();
    }
    else {
        ShowEmbeddedResource(HELP_PATH);
    }
}

DipPoint App::PixelToDip(int px, int py) const noexcept
{
    return ::PixelToDip(px, py, state_.window.cached_dpi_scale);
}

void App::UpdateTitleBar()
{
    auto title = BuildTitleString(state_.document.doc.GetFilePath(), state_.view.viewport.Zoom().Percent());
    if (title == title_text_) {
        return;
    }
    SetWindowTextW(hwnd_, title.c_str());
    title_text_ = std::move(title);
    Invalidate();
}

PaneZone App::PaneAtPoint(float dip_x)
{
    return DetectPaneZone(dip_x, ComputePaneLayout(state_), theme_service_.GetTheme().splitter_width);
}

bool App::IsOverMdPane(DipPoint dip)
{
    return dip.y >= TitleBar::BASE_HEIGHT && PaneAtPoint(dip.x) == PaneZone::MdPane;
}

SidePaneState App::BuildSidePaneState(const PaneLayout& layout)
{
    const auto& panes = state_.view.panes;
    if (panes.IsSidePaneVisible(PaneTarget::File)) {
        state_.file_explorer.EnsureListed();
    }
    const auto make_side_pane = [this, &panes](PaneTarget t, PaneRect rect) {
        return SidePaneInstance{
            .rect = rect,
            .scroll_y = panes.SidePaneScroll(t),
            .hovered_index = state_.view.hover.side_index[std::to_underlying(t)],
            .show = panes.IsSidePaneVisible(t),
            .hovered_button = state_.view.hover.side_button[std::to_underlying(t)],
            .reveal_enabled = SidePaneRevealEnabled(state_, t),
            .zoom = panes.SidePaneZoom(t).Value(),
            .item_height = SidePaneItemHeight(state_, t),
        };
    };
    return SidePaneState{
        .panes = {
                  make_side_pane(PaneTarget::File, layout.file_rect),
                  make_side_pane(PaneTarget::Toc, layout.toc_rect),
                  },
        .file_entries = state_.file_explorer.GetEntries(),
        .toc_entries = state_.document.doc.GetToc(),
        .nodes = state_.document.doc.GetNodes(),
        .active_toc_index = state_.view.active_toc_index,
    };
}

TitleBarRenderState App::BuildTitleBarRenderState() const
{
    const auto& panes = state_.view.panes;
    return TitleBarRenderState{
        .bar = state_.window.titlebar,
        .title_text = title_text_,
        .window_width = state_.window.WidthDip(),
        .hovered_zone = state_.view.hover.titlebar,
        .search_active = state_.search.search_state.IsVisible(),
        .file_pane_visible = panes.IsSidePaneVisible(PaneTarget::File),
        .toc_pane_visible = panes.IsSidePaneVisible(PaneTarget::Toc),
        .is_maximized = IsZoomed(hwnd_) != FALSE,
        .window_active = state_.window.window_active,
    };
}

void App::OnPaint()
{
    MENDO_PROFILE("OnPaint");

    PAINTSTRUCT ps;
    // 最小化中は見えないので描かない。描くと TrimForMinimize で手放したキャッシュを作り直してしまう。
    // 復元時は Win32Window::OnSize が描き直させる。
    if (IsIconic(hwnd_)) {
        BeginPaint(hwnd_, &ps);
        EndPaint(hwnd_, &ps);
        return;
    }

    const auto layout = ComputePaneLayout(state_);
    const bool show_loading = state_.view.loading_shown;
    if (!show_loading) {
        EnsureFrameLayout(layout);
        // 計測で見出しの Y が決まった後、目次ペインを組む前に決め直す。
        SyncActiveTocIndex(state_);
        // スクロール・リフロー・ズーム・ペイン開閉などで、止まったカーソルの下の内容が変わる。経路ごとに引き直しを要求させず、
        // 描く前に毎回引き直す。変化で出た再描画の要求は下の BeginPaint が消し、このフレームに描く (描いた後に引くと、
        // もう 1 枚描き直すうえにホバーの表示が 1 フレーム遅れる)。変化が無ければ reducer が何もしない。
        // ロード中の本文ペインは何にも当たらず、スピナーのフレームごとに引き直しても変わらないので省く。
        RefreshHoverAtCursor();
    }
    BeginPaint(hwnd_, &ps);

    const auto gs = ResolveGestureOverlay(state_.interaction.gesture, state_.interaction.swipe_detector);
    const SidePaneState sp = BuildSidePaneState(layout);
    const TitleBarRenderState tb = BuildTitleBarRenderState();

    const auto& ss = state_.search.search_state;
    const bool highlight = ss.IsVisible() && ss.IsHighlightEnabled();
    const auto sb = BuildSearchBarRenderState(state_);
    const BlockHScrollContext h_scroll{
        .scroll_x = &state_.view.block_scroll_x,
        .hovered_block = state_.view.hover.h_block,
        .drag_block = state_.view.HDragNode(),
    };
    using FrameResult = Renderer::FrameResult;
    const FrameResult result = renderer_.Render({
        .md = {
               .nodes = state_.document.doc.GetNodes(),
               .cache = state_.document.layout_cache,
               .selection = state_.view.viewport.GetSelection(),
               .md_pane_rect = layout.md_rect,
               .scroll_y = state_.view.viewport.GetScrollY(),
               .hovered = state_.view.hover.overlay_button,
               .hovered_diagram = state_.view.hover.diagram,
               .block_h_scroll = h_scroll,
               .search_matches = highlight ? std::span<const SearchMatch>{ ss.GetMatches() } : std::span<const SearchMatch>{},
               .current_match_index = highlight ? ss.GetCurrentMatchIndex() : -1,
               },
        .inline_drawings = inline_drawings_,
        .side_panes = sp,
        .titlebar = tb,
        .gesture = gs,
        .toast_message = toast_message_,
        .search_bar = sb,
        .nav_hovered = state_.view.hover.nav,
        .can_go_back = state_.view.nav_history.CanGoBack(),
        .can_go_forward = state_.view.nav_history.CanGoForward(),
        .link_status = state_.view.hover.link.StatusText(),
        .link_status_dock = state_.view.hover.link.dock,
        .loading_angle = SpinnerAngle(),
    });

    EndPaint(hwnd_, &ps);
    switch (result) {
    case FrameResult::Done:
        break;
    case FrameResult::RedrawNow:
        Invalidate();
        break;
    case FrameResult::DeviceRecreated:
        OnRenderDeviceRecreated();
        Invalidate();
        break;
    case FrameResult::RetryLater:
        // CreateDevice は作り直す前に RT を解放する。再試行までの入力で解放済みの RT を触らせない。
        ShareRenderTarget();
        SetTimer(app_timer::Id::DEVICE_RECREATE_RETRY, app_timer::DEVICE_RECREATE_RETRY_MS);
        break;
    }
    MENDO_FRAME_MARK();
}

void App::EnsureFrameLayout(const PaneLayout& layout)
{
    if (layout_service_.EnsureVisibleLayout(state_.document.doc, state_.document.layout_cache, layout.md_rect.width, layout.md_rect.height)) {
        FinishLayout(LayoutChange::Reflowed, LayoutCaller::Paint);
    }
}

void App::PrepareFrame()
{
    if (!IsRenderReady() || IsIconic(hwnd_) || state_.view.loading_shown) {
        return;
    }
    EnsureFrameLayout(ComputePaneLayout(state_));
}

void App::OnMinimize()
{
    renderer_.TrimForMinimize();
}

void App::OnActivateApp(bool active)
{
    if (active) {
        KillTimer(app_timer::Id::TRIM_WORKING_SET);
    }
    else {
        // JS のランタイムは捨てるときに全オブジェクトをたどり、ヒープは遅れて decommit するので、ワーキングセットを空にする前に
        // 捨てる
        mermaid_renderer_.TrimIdleRuntimes();
        renderer_.TrimForInactive();
        SetTimer(app_timer::Id::TRIM_WORKING_SET, app_timer::TRIM_WORKING_SET_DELAY_MS);
    }
}

bool App::OnAppMessage(UINT msg)
{
    switch (msg) {
    case app_msg::IMAGE_LOADED:
        resource_manager_.OnImagesDecoded();
        return true;
    case app_msg::PARSE_COMPLETE:
        OnParseComplete();
        return true;
    case app_msg::MERMAID_JOB_DONE:
        mermaid_renderer_.ProcessJobResults();
        return true;
    case app_msg::FILE_LISTED:
        OnFileListed();
        return true;
    case app_msg::INLINE_MATH_REQUESTED:
        OnInlineMathRequested();
        return true;
    case app_msg::TABLE_MEASURED:
        OnTableMeasured();
        return true;
    case app_msg::VIEWER_IMAGE_DECODED:
        zoom_viewer_.OnImageDecoded();
        return true;
    default:
        return false;
    }
}

bool App::DispatchPosted(UINT msg)
{
    MSG posted;
    if (!::PeekMessageW(&posted, hwnd_, msg, msg, PM_REMOVE)) {
        return false;
    }
    OnAppMessage(msg);
    return true;
}

bool App::TakeParseComplete()
{
    return DispatchPosted(app_msg::PARSE_COMPLETE);
}

void App::TakeStartupMessages()
{
    DispatchPosted(app_msg::FILE_LISTED);
    DispatchPosted(app_msg::INLINE_MATH_REQUESTED);
}

void App::OnInlineMathRequested()
{
    const std::vector<uint64_t> keys = inline_math_.TakeRequests();
    if (keys.empty()) {
        return;
    }
    if (!inline_math_plan_) {
        const Document& doc = state_.document.doc;
        inline_math_plan_.emplace(doc.GetNodes(), doc.GetMathNodeIndices(), theme_service_.GetTheme());
    }
    for (auto& items : inline_math_.TakeUnsentChunks(*inline_math_plan_, keys)) {
        mermaid_renderer_.RequestMathBatch(std::move(items), [this](InlineMathBatchResult result) { OnInlineMathRendered(std::move(result)); });
    }
}

void App::OnTableMeasured()
{
    const auto placed = layout_service_.PlaceMeasuredTables(state_.document.doc, state_.document.layout_cache, ComputePaneLayout(state_).md_rect.width,
                                                            table_jobs_.TakeResults());
    if (!placed.placed) {
        return;
    }
    // 届く前の寸法で組んだかもしれない表は、先に組み直す印を付けて、後始末を 1 回で済ませる。
    const bool remeasure = placed.stale_inline && InvalidatePendingInline(/*force_tables=*/false);
    FinishLayout(remeasure ? LayoutChange::Remeasure : LayoutChange::Reflowed, LayoutCaller::Message);
}

void App::OnInlineMathRendered(InlineMathBatchResult result)
{
    table_jobs_.NoteInlineChanged();
    std::vector<uint64_t> arrived;
    arrived.reserve(result.items.size());
    for (auto& item : result.items) {
        // ForgetInlineMath の前に頼んだ数式は、もう誰も使わない。
        if (!inline_math_.Resolve(item.key, item.metrics)) {
            continue;
        }
        arrived.push_back(item.key);
        if (item.drawing) {
            *inline_drawings_.math.TryEmplace(item.key).first = std::move(item.drawing);
        }
    }
    std::ranges::sort(arrived);
    // 段落は組の結果が続けて届いても、まとめずに結果ごとに組み直す (表と違い 1 件が軽い)。組み直すのは、届いた組の数式を
    // 待つ段落だけ (ほかの組を待つ段落は組み直しても仮のまま)。
    RelayoutPendingInline(/*force_tables=*/false, &arrived);
}

bool App::InvalidatePendingInline(bool force_tables, const std::vector<uint64_t>* arrived)
{
    // 数式や画像の大きさで見ている段落の高さが変わっても、見ている位置を動かさない。間引いた表を組み直すタイマーからも通る。
    state_.view.viewport.EnsureScrollTarget(state_.document.layout_cache);
    // 表は全セルを組み直すので、頼んだ数式が揃ったときか、前に表を組み直してから一定時間たったときだけにする。間引いた表は、
    // 次の結果が届かなくても間隔の後で組み直す。数式を待つ間は画像の結果でも組み直さない (画像だけなら結果は 1〜2 回にまとまる)。
    const auto now = std::chrono::steady_clock::now();
    const auto since = now - last_inline_table_relayout_;
    const bool tables = force_tables || !inline_math_.HasUnresolved() || since >= kInlineTableRelayoutInterval;
    if (tables) {
        KillTimer(app_timer::Id::INLINE_TABLES);
        last_inline_table_relayout_ = now;
    }
    else {
        SetTimer(app_timer::Id::INLINE_TABLES,
                 static_cast<UINT>(std::chrono::ceil<std::chrono::milliseconds>(kInlineTableRelayoutInterval - since).count()));
    }
    std::function<bool(size_t)> affected;
    if (arrived) {
        affected = [nodes = state_.document.doc.GetNodes(), &theme = theme_service_.GetTheme(), arrived](size_t i) {
            return HasInlineMathKey(nodes[i], theme, *arrived);
        };
    }
    return state_.document.layout_cache.InvalidatePendingInlineLayouts(state_.document.doc.GetTableNodeIndices(), tables, affected);
}

void App::RelayoutPendingInline(bool force_tables, const std::vector<uint64_t>* arrived)
{
    if (InvalidatePendingInline(force_tables, arrived)) {
        FinishLayout(LayoutChange::Remeasure, LayoutCaller::Message);
    }
    else {
        Invalidate();
    }
}

void App::ForgetInlineMath()
{
    inline_math_.Clear();
    inline_drawings_.math = {};
    mermaid_renderer_.DropQueuedMath();
}

void App::OnFileListed()
{
    std::optional<std::pair<uint32_t, std::vector<FileEntry>>> listed;
    {
        const std::lock_guard lock(file_listing_->mutex);
        listed.swap(file_listing_->result);
    }
    if (!listed || !state_.file_explorer.ApplyListing(listed->first, std::move(listed->second))) {
        return;
    }
    if (state_.file_explorer.TakeDeferredReveal()) {
        Dispatch(FilePaneRevealCurrentFileAction{});
    }
    Invalidate();
}

bool App::OnKeyDown(WPARAM key, LPARAM flags)
{
    return RunBinding(app_controller::HandleKeyDown(CurrentKeyDownEvent(key, flags)));
}

bool App::OnSearchEditKeyDown(WPARAM key, LPARAM flags)
{
    return RunBinding(app_controller::HandleSearchEditKeyDown(CurrentKeyDownEvent(key, flags), state_.search.HasSelection()));
}

bool App::RunBinding(const std::optional<AppBinding>& binding)
{
    if (!binding) {
        return false;
    }
    if (const auto* command = std::get_if<AppCommand>(&*binding)) {
        RunCommand(*command);
    }
    else {
        Dispatch(std::get<AppAction>(*binding));
    }
    return true;
}

void App::RunCommand(AppCommand command)
{
    switch (command) {
    case AppCommand::OpenFile:
        OpenFileDialog();
        return;
    case AppCommand::Reload:
        if (state_.document.doc.HasBackingFile()) {
            RunReloadCommand(reload_.OnReloadRequested(state_.view.IsSelectingText()));
        }
        return;
    case AppCommand::NewWindow:
        OpenInNewWindow({});
        return;
    case AppCommand::ToggleDarkMode:
        ToggleDarkMode();
        return;
    case AppCommand::Copy:
    case AppCommand::CopyFormatted:
        if (const auto& selection = state_.view.viewport.GetSelection(); selection.active()) {
            clipboard_manager_.CopySelection(state_.document.doc, selection, command == AppCommand::CopyFormatted, theme_service_.IsDarkMode());
        }
        return;
    case AppCommand::SearchSelectAll:
        window_.FocusSearchEdit(0, -1);
        return;
    }
    std::unreachable();
}

void App::Dispatch(const AppAction& action)
{
    // マウスの移動・ホイール・ドラッグは 1 イベントごとに副作用を積む。一覧の確保と解放が Reduce の 3〜4 割を占めていた
    // (BM_ReduceEvents) ので、スタックの領域から取る。
    alignas(std::max_align_t) std::array<std::byte, 1024> buffer;
    std::pmr::monotonic_buffer_resource arena(buffer.data(), buffer.size());
    auto effects = Reduce(state_, action, *this, &arena);
    Execute(effects);
}

void App::OnDropFiles(HDROP hDrop)
{
    const UINT required = DragQueryFileW(hDrop, 0, nullptr, 0);
    if (required > 0) {
        std::wstring path(required, L'\0');
        if (DragQueryFileW(hDrop, 0, path.data(), required + 1)) {
            // フォルダは読み込みに回すとファイルとして開けずに失敗する。ドロップした項目はエクスプローラーが触ったばかりなので、
            // ネットワーク上でも UI スレッドで確かめてよい。
            const DWORD attrs = GetFileAttributesW(path.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                Dispatch(OpenDirectoryAction{ std::move(path) });
            }
            else {
                Dispatch(OpenPathAction{ std::move(path) });
            }
        }
    }
    DragFinish(hDrop);
}

void App::OnFileWatchEvent()
{
    // どのイベントが立ったかは見分けず、両方を確かめる (届いていなければ何もしない)。
    file_watcher_.CheckForChanges();
    resource_manager_.OnImageFolderEvent();
}

// AppState を更新するタイマーだけ reducer に渡し、サービスを進めるだけのものはここで直接呼ぶ。
void App::HandleTimer(UINT_PTR timer_id)
{
    using enum app_timer::Id;
    const auto id = static_cast<app_timer::Id>(timer_id);
    switch (id) {
    case SWIPE_OVERLAY:
        Dispatch(SwipeOverlayTimeoutAction{});
        return;
    case TOAST:
        KillTimer(id);
        toast_message_.clear();
        Invalidate();
        return;
    case TOOLTIP:
        tooltip_.OnTimer();
        return;
    case LOADING_ANIM:
        if (auto* spinning = std::get_if<SpinnerSpinning>(&spinner_)) {
            spinning->angle += SPINNER_ROTATION_INCREMENT;
            if (spinning->angle > TWO_PI) {
                spinning->angle -= TWO_PI;
            }
            Invalidate();
        }
        else if (std::holds_alternative<SpinnerDelayed>(spinner_) && load_coordinator_.IsActive()) {
            StartLoadingAnimation();
        }
        else {
            spinner_ = SpinnerOff{};
            KillTimer(id);
        }
        return;
    case RESOURCE_MANAGE:
        resource_manager_.OnResourceManageTimer();
        return;
    case PELE_TRIM:
        mermaid_renderer_.TrimIdleRuntimes();
        return;
    case DEVICE_RECREATE_RETRY:
        KillTimer(id);
        Invalidate();
        return;
    case INLINE_TABLES:
        RelayoutPendingInline(/*force_tables=*/true);
        return;
    case TRIM_WORKING_SET:
        // 読み込み・再読み込みの worker が使っているページを外すと、すぐ触り直させる。終わるまで次の周期へ回す。
        if (load_coordinator_.IsActive()) {
            return;
        }
        KillTimer(id);
        // 待っているだけのワーカーのスタックと thread_local の DirectWrite のファクトリは、EmptyWorkingSet では commit が戻らない
        // ので、スレッドごと畳む。戻った最初の計測と描画でスレッドとファクトリを作り直すが、メモリを返すほうを選んだ。
        scheduler_.ReleaseIdleWorkers();
        layout_scheduler_.ReleaseIdleWorkers();
        // 空の文書でも private WS の大半はドライバが一度触ったきりのページ。使うページは soft fault で戻り、commit は変わらない。
        EmptyWorkingSet(GetCurrentProcess());
        return;
    case FILE_RELOAD:
        RunReloadCommand(reload_.OnTimer(state_.view.IsSelectingText()));
        return;
    case IMAGE_RELOAD:
        zoom_viewer_.OnImageFilesChanged(resource_manager_.OnImageReloadTimer());
        return;
    case SCROLL_SETTLE:
        KillTimer(id);
        // 止まった画面は、図をくっきりしたベクタで描き直す。
        if (renderer_.SetScrollingDiagrams(false)) {
            Invalidate();
        }
        return;
    }
}

void App::ShowToast(std::wstring_view message)
{
    if (message.empty()) {
        return;
    }
    toast_message_ = message;
    SetTimer(app_timer::Id::TOAST, app_timer::TOAST_DURATION_MS);
    Invalidate();
}

void App::ShellOpenAsync(std::wstring target)
{
    // シェル拡張が COM で動くので STA に入る。共有 scheduler の worker は MTA なので専用スレッドで開く。
    std::thread([target = std::move(target)] {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        // 戻ったらすぐスレッドを畳むので、起動の受け渡しを非同期に残させない。
        SHELLEXECUTEINFOW info{
            .cbSize = sizeof(info),
            .fMask = SEE_MASK_NOASYNC,
            .lpVerb = L"open",
            .lpFile = target.c_str(),
            .nShow = SW_SHOWNORMAL,
        };
        ShellExecuteExW(&info);
        if (SUCCEEDED(hr)) {
            CoUninitialize();
        }
    }).detach();
}

void App::StartLoadingAnimation()
{
    spinner_ = SpinnerSpinning{};
    SetTimer(app_timer::Id::LOADING_ANIM, app_timer::FRAME_INTERVAL_MS);
    Dispatch(LoadingShownAction{ true });
}

void App::ScheduleLoadingAnimation()
{
    // 回っている最中に次の読み込みが始まったら、そのまま回し続ける。
    if (!std::holds_alternative<SpinnerSpinning>(spinner_)) {
        spinner_ = SpinnerDelayed{};
        SetTimer(app_timer::Id::LOADING_ANIM, app_timer::LOADING_SPINNER_DELAY_MS);
    }
}

void App::StopLoadingAnimation()
{
    // 出す前のスピナーの遅延もここで止める。
    spinner_ = SpinnerOff{};
    KillTimer(app_timer::Id::LOADING_ANIM);
    // 出ていれば消すために描き直させる。後続が描き直さない経路 (同じファイルを開き直して NoChange) もある。
    Dispatch(LoadingShownAction{ false });
}

void App::ShowEmbeddedResource(std::wstring_view path)
{
    const auto rc = LoadRcData(IsHelpPath(path) ? i18n::S().help_resource_id : IDR_THIRD_PARTY_LICENSES_MD);
    if (rc.empty()) {
        return;
    }

    StopLoadingAnimation();
    load_coordinator_.Cancel();

    std::string utf8(reinterpret_cast<const char*>(rc.data()), rc.size());
    Document doc = Document::FromMarkdown(std::move(utf8), path);
    LayoutCache estimated = layout::MakeEstimatedLayoutCache(doc.GetNodes(), theme_service_.GetTheme(), MdContentWidth(state_));
    OpenDocument(std::move(doc), std::move(estimated), /*follow_file_pane=*/false, {});
}

void App::DisposeReleasedLayouts()
{
    if (auto released = state_.document.layout_cache.TakeReleasedLayouts(); !released.empty()) {
        DisposeOnWorker(scheduler_, std::move(released));
    }
}

void App::ReplaceDocument(Document next, LayoutCache estimated)
{
    // 以降、doc のノードと layout_cache のエントリは常に同数 (描画・ヒットテスト等はこれを前提にする)。
    assert(estimated.size() == next.GetNodes().size());
    Document old = std::exchange(state_.document.doc, std::move(next));
    // 旧文書は下で worker に破棄させるので、組みが持つ参照はその前に外す。
    table_jobs_.SetDocument(state_.document.doc.ShareData());
    LayoutCache old_cache = std::exchange(state_.document.layout_cache, std::move(estimated));
    old_cache.ReleaseDiagrams();
    DisposeOnWorker(scheduler_, std::tuple{ std::move(old), std::move(old_cache), std::exchange(inline_math_plan_, std::nullopt) });
}

void App::BeginAsyncLoad(std::wstring path, bool show_animation)
{
    MENDO_PROFILE("App::BeginAsyncLoad");
    if (show_animation) {
        ScheduleLoadingAnimation();
    }
    ReloadBase reload_base = ReloadBaseFor(state_.document.doc, path, reload_.AcceptPrefixShrink(), reload_.AcceptGrowing());
    load_started_ = std::chrono::steady_clock::now();
    // 進行中の読み込み (preload を含む) は置き換える。
    load_coordinator_.Start(std::move(path), theme_service_.GetTheme(), MdContentWidth(state_), std::move(reload_base));
}

void App::RunReloadCommand(const ReloadCommand& cmd)
{
    if (cmd.kill_timer) {
        KillTimer(app_timer::Id::FILE_RELOAD);
    }
    if (cmd.set_timer_ms != 0) {
        SetTimer(app_timer::Id::FILE_RELOAD, cmd.set_timer_ms);
    }
    if (cmd.notify_locked) {
        ShowToast(FileLoadErrorMessage(FileLoadError::Locked, i18n::S()));
    }
    if (cmd.resume_resources) {
        // 読み込み中は頼まない (IsLoadingOtherDocument) が、reload_ はもう読み込み中を抜けている。
        resource_manager_.ScheduleResourceManage();
    }
    if (cmd.start_reload) {
        // 編集中の差分リロードでスピナーが点滅すると見づらいため、旧コンテンツを表示したまま差し替える。
        BeginAsyncLoad(state_.document.doc.GetFilePath(), /*show_animation=*/false);
    }
}

// 読み込みとパースは大きさによらず worker で行い、UI スレッドではファイルに触れない (ネットワーク上のファイルで止まらない)。
void App::LoadMarkdownFile(std::wstring_view path)
{
    MENDO_PROFILE("App::LoadMarkdownFile");
    // 仮想パスはファイルとして読めないので、埋め込みリソースから開く。
    if (IsEmbeddedPath(path)) {
        ShowEmbeddedResource(path);
        return;
    }
    // 旧文書の画像・図の待ちはもう要らないので捨て、読み込みの間は新たに頼まない
    const bool same_file = path_util::iequal(path, state_.document.doc.GetFilePath());
    if (!same_file) {
        resource_manager_.DropQueues();
    }
    RunReloadCommand(reload_.OnLoadStarted(same_file));
    BeginAsyncLoad(std::wstring{ path }, /*show_animation=*/true);
}

// 同じファイルの再読み込みは止めない。
void App::CancelOtherFileLoad()
{
    if (!reload_.IsLoadingOther()) {
        return;
    }
    StopLoadingAnimation();
    load_coordinator_.Cancel();
    RunReloadCommand(reload_.OnOtherLoadCancelled());
}

// Init より前に呼ばれるため、推定用のテーマは設定から直接作る。
// 推定に使う寸法はライト/ダーク共通でズームだけに依存するので、ダークモード未読込でも結果は同じ。
void App::StartPreloadAsync(std::wstring path)
{
    // 文書もタイマーもまだ無いので、指示は空。
    RunReloadCommand(reload_.OnLoadStarted(/*same_file=*/false));
    load_coordinator_.Start(std::move(path), theme_service_.CreateTheme(session::LoadZoomLevel(config_)));
}

void App::HandleLoadFailureFallback(FileLoadError error)
{
    ShowToast(FileLoadErrorMessage(error, i18n::S()));
    // ファイル一覧から開いたファイルが消えていたなら、一覧を今の中身に直す。
    if (error == FileLoadError::NotFound) {
        RefreshFilePane();
    }
    Dispatch(LoadFailedAction{});
    // 何も開いていない (起動時の文書が読めなかった) ときだけヘルプを出す。ノードの数で見ると、空のファイルを表示中の失敗でも
    // ヘルプに差し替わり、表示していたファイルの監視も止まる。
    if (state_.document.doc.GetFilePath().empty()) {
        ShowEmbeddedResource(HELP_PATH);
    }
}

void App::OnParseComplete()
{
    MENDO_PROFILE("OnParseComplete");

    auto outcome = load_coordinator_.Take();
    const ParseCompleteStep step = PlanParseComplete(outcome, state_.document.doc);

    if (step == ParseCompleteStep::IgnoreStale) {
        MENDO_TRACE("OnParseComplete: stale message ignored (new load in progress)");
        return;
    }

    StopLoadingAnimation();

    // 間隔の掛け算があふれないよう、1 分で頭打ちにする (それより長くても間隔は十分に空く)。
    const auto read_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - load_started_).count();
    const ReloadCommand reload = reload_.OnLoadFinished(step, state_.view.IsSelectingText(), static_cast<UINT>(std::min<int64_t>(read_ms, 60'000)));
    RunReloadCommand(reload);

    // Fail のときだけ結果が無い。
    AsyncLoadResult* const result = (outcome && *outcome) ? &**outcome : nullptr;
    // 差し替えに使わない文書を捨てる。worker が作った推定済み LayoutCache は D2D 由来の参照を持たないので、文書ごと worker で捨てられる。
    const auto dispose_result = [&] {
        DisposeOnWorker(scheduler_, std::move(outcome));
    };
    switch (step) {
    case ParseCompleteStep::IgnoreStale:
    case ParseCompleteStep::RetryLocked:
    case ParseCompleteStep::ReloadUnchanged:
    case ParseCompleteStep::DeferPrefixShrink:
        break;
    case ParseCompleteStep::Fail:
        MENDO_TRACE("OnParseComplete: load failed");
        HandleLoadFailureFallback(outcome->error());
        break;
    case ParseCompleteStep::Retry:
    case ParseCompleteStep::RetryGrowing:
        dispose_result();
        break;
    case ParseCompleteStep::ApplyReload: {
        if (!reload.apply_result) {
            dispose_result();
            break;
        }
        const ReloadCheck& check = *result->reload;
        MENDO_TRACEF("OnParseComplete: reload node_count={} diff_pos={} new_size={}", result->doc.GetNodes().size(),
                     check.decision.diff_pos, result->doc.GetRawText().size());
        ReloadDocument(std::move(result->doc), std::move(result->cache), check.ends, check.decision.diff_pos);
        break;
    }
    case ParseCompleteStep::ReplaceWithResult: {
        // 起動直後の最初の文書はペインのフォルダを起動引数から決めているため追従しない。
        // 同じ文書の開き直しはリロードになるのでここへ来ず (ReloadBaseFor)、ユーザーがペインで移動した先は保たれる。
        const bool follow_file_pane = !state_.document.doc.GetFilePath().empty();
        OpenDocument(std::move(result->doc), std::move(result->cache), follow_file_pane, std::move(result->watch));
        break;
    }
    }
}

void App::OpenDocument(Document next, LayoutCache estimated, bool follow_file_pane, FileWatchTarget watch)
{
    MENDO_PROFILE("OpenDocument");

    NavEntry left = CurrentNavEntry(state_);
    ReplaceDocument(std::move(next), std::move(estimated));
    // 監視は新しい文書で始め直すので、前の文書の読み直しはやめる
    RunReloadCommand(reload_.OnDocumentReplaced());
    resource_manager_.DropQueues();
    // 拡大表示は前の文書の図か画像なので一緒に閉じる
    zoom_viewer_.Close();
    // 前の文書の図のコマンドリストは、下の FinishLayout の要求の回の終わりに手放す (新しい文書に同じ図があれば、手放す前に
    // 受け取って記録し直さない)。
    // 前の文書の数式を描いた型は、新しい文書ではほとんど使わない。同じファイルの読み直しは組んだレイアウトを
    // 引き継ぐので残す (ReloadDocument)。
    ForgetInlineMath();
    resource_manager_.ForgetInlineImages();

    // スクロール復元先の Y がずれないよう、推定高さを図のキャッシュの実測値で補正し、画像の寸法も入れてから reducer に渡す。
    if (state_.view.HasPendingScroll()) {
        MENDO_TRACE("OpenDocument: pending scroll");
        if (resource_manager_.ApplyCachedHeights({ 0, state_.document.doc.GetNodes().size() })) {
            layout::RecomputeYPositions(state_.document.doc.GetNodes(), state_.document.layout_cache, theme_service_.GetTheme());
        }
    }
    Dispatch(DocumentOpenedAction{ follow_file_pane, std::move(left) });

    FinishLayout(LayoutChange::Remeasure, LayoutCaller::Message);

    MENDO_TRACEF("OpenDocument: scroll_y={:.1f} max_scroll={:.1f}", state_.view.viewport.GetScrollY(), MdMaxScroll(state_));

    UpdateTitleBar();
    StartFileWatch(std::move(watch));
}

void App::ReloadDocument(Document next, LayoutCache estimated, const UnchangedEnds& ends, size_t diff_pos)
{
    MENDO_PROFILE("ReloadDocument");

    // 保存のたびに可視範囲を作り直さず、実測の高さも推定値に戻さない (スクロール位置の計算と表示の跳ねを防ぐ)。
    const size_t carried = layout::CarryOverUnchanged(state_.document.doc.GetNodes(), state_.document.layout_cache, next.GetNodes(), estimated, ends);
    FollowViewerNode(next, ends);
    // 描いた数式は残すので、描くのは新しい数式と、その組のまだ描いていない数式だけ。
    ReplaceDocument(std::move(next), std::move(estimated));

    // 図と画像はコードやパスがキーなので、描画・デコード待ちも結果もそのまま使える。
    // 編集で画像が置かれた可能性があるので失敗記録は消す。
    image_loader_.ResetFailedPaths();

    const PaneRect md = ComputePaneLayout(state_).md_rect;

    // 図の推定高さを前に描いた寸法で上書きし、CalcScrollYForDiff の Y 計算がずれないようにする
    const bool applied = resource_manager_.ApplyCachedHeights({ ends.head, ends.NewTailBegin() });
    if (applied || carried > 0) {
        layout::RecomputeYPositions(state_.document.doc.GetNodes(), state_.document.layout_cache, theme_service_.GetTheme());
    }

    const double desired_scroll = layout::CalcScrollYForDiff(
        state_.document.doc.GetNodes(), state_.document.layout_cache,
        state_.document.doc.GetRawText().size(),
        diff_pos, md.height, state_.view.viewport.GetScrollY());

    MENDO_TRACEF("ReloadDocument: desired_scroll={:.1f} diff_pos={}", desired_scroll, diff_pos);

    // スクロール位置を先に設定してから測り直すことで、変更箇所周辺の可視ノードが優先的に計測される。
    Dispatch(DocumentReloadedAction{ ends, desired_scroll });

    FinishLayout(LayoutChange::Remeasure, LayoutCaller::Message);

    MENDO_TRACEF("ReloadDocument: after-relayout scroll_y={:.1f} max_scroll={:.1f}", state_.view.viewport.GetScrollY(), MdMaxScroll(state_));

    Dispatch(ReloadSettledAction{});

    if (const Node* node = NodeOfType(state_.document.doc.GetNodes(), zoom_viewer_.DiagramNode(), NodeType::Diagram)) {
        zoom_viewer_.UpdateDiagramCode(node->GetText());
    }
}

void App::FollowViewerNode(const Document& next, const UnchangedEnds& ends)
{
    const std::optional<std::string_view> shown = zoom_viewer_.DiagramCode();
    if (!shown) {
        return;
    }
    int node = zoom_viewer_.DiagramNode();
    if (node >= 0) {
        node = MapDiagramAcrossReload(state_.document.doc.GetNodes(), next.GetNodes(), ends, static_cast<size_t>(node));
    }
    // 図を見失っている間は最後の絵を残す。フェンスを壊した保存や切り取りの後で、同じコードの図が戻れば追い直す。
    if (node < 0) {
        const auto& nodes = next.GetNodes();
        const auto& diagrams = next.GetDiagramNodeIndices();
        const auto it = std::ranges::find(diagrams, *shown, [&](size_t i) { return std::string_view{ nodes[i].GetText() }; });
        node = it != diagrams.end() ? static_cast<int>(*it) : -1;
    }
    zoom_viewer_.SetDiagramNode(node);
}

void App::StartFileWatch(FileWatchTarget target)
{
    file_watcher_.StartWatching(std::move(target), [this] {
        RunReloadCommand(reload_.OnFileChanged());
    });
}

void App::OpenFileDialog()
{
    if (auto path = file_dialog::OpenMarkdownFile(hwnd_); !path.empty()) {
        Dispatch(OpenPathAction{ std::move(path) });
    }
}

void App::OpenInNewWindow(std::wstring_view path, std::string_view anchor)
{
    const std::wstring wide_anchor = string_convert::Utf8ToWide(anchor);
    const auto args = app_controller::NewWindowArgs(state_, path, wide_anchor);
    // 元のウィンドウのタイトルバーが隠れないだけずらす。
    LaunchSelfInNewWindow(hwnd_, args, DipToPixel(TitleBar::BASE_HEIGHT, state_.window.cached_dpi_scale));
}

void App::Execute(const SideEffect& effect)
{
    // clang-format off
    std::visit(overloaded{
        // ---- Ui ----
        [this](const effect::InvalidateWindow&) {
            Invalidate();
        },
        [this](const effect::SetCapture&) {
            ::SetCapture(hwnd_);
        },
        [this](const effect::ReleaseCapture&) {
            // ポップアップ (設定ダイアログなど) が持っているキャプチャまで外さない。奪われた通知からも届く。
            if (::GetCapture() == hwnd_) {
                ::ReleaseCapture();
            }
        },
        [this](const effect::SetTooltip& ev) {
            tooltip_.Arm(ev.text);
        },
        [this](const effect::ShowContextMenu& ev) {
            OnContextMenu(ev.screen_x, ev.screen_y);
        },
        [](const effect::Beep&) static {
            MessageBeep(MB_OK);
        },
        // ---- Window ----
        [this](const effect::SearchFocus& ev) {
            window_.FocusSearchEdit(ev.anchor, ev.caret);
        },
        [this](const effect::SearchUnfocus& ev) {
            window_.UnfocusSearch(ev.clear_text);
        },
        [this](const effect::ApplyZoom&) {
            ApplyZoom();
        },
        [this](const effect::SettleViewport&) {
            state_.view.viewport.EnsureScrollTarget(state_.document.layout_cache);
            FinishLayout(LayoutChange::Remeasure, LayoutCaller::Message);
        },
        [this](const effect::RendererResize& ev) {
            renderer_.Resize(ev.width, ev.height, ev.live);
        },
        [this](const effect::ApplyDpi& ev) {
            renderer_.SetDpi(ev.dpi);
            const RECT& r = ev.suggested;
            SetWindowPos(hwnd_, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
        },
        // ---- Navigation ----
        [this](const effect::LoadFile& ev) {
            LoadMarkdownFile(ev.path);
        },
        [this](const effect::CancelOtherFileLoad&) {
            CancelOtherFileLoad();
        },
        // ---- Layout ----
        [this](const effect::ResourceManage&) {
            // 先読みは可視範囲で何かを組んだときにしか起きず、先読み済みの範囲を読み進めると境目で描画の中の同期の計測になる。
            // スクロールのたびに空き時間で先読みの範囲を確かめさせる。
            state_.document.layout_cache.SetHasDirtyNodes(true);
            resource_manager_.ScheduleResourceManage();
            // スクロールの間は、見えている図をビットマップで描く。止まったらベクタに戻す。
            renderer_.SetScrollingDiagrams(true);
            SetTimer(app_timer::Id::SCROLL_SETTLE, app_timer::SCROLL_SETTLE_MS);
        },
        // ---- Timer ----
        [this](const effect::SetTimer& ev) {
            SetTimer(ev.id, ev.ms);
        },
        [this](const effect::KillTimer& ev) {
            KillTimer(ev.id);
        },
    }, effect);
    // clang-format on
}

void App::SaveSession()
{
    // SaveScrollPosition だけガード外に置くと、Help 表示中に終了したとき
    // 前回 LastFilePath に Help の node index が紐付き、次回起動時に誤位置へジャンプする。
    const auto& doc = state_.document.doc;
    if (doc.HasBackingFile()) {
        session::SaveLastFilePath(config_, doc.GetFilePath());
        // ノードの無い文書でも書く。残すと前のファイルの位置がこのファイルの位置として復元される。
        const auto t = SnapshotVisibleTarget(state_);
        session::SaveScrollPosition(config_, t.IsValid() ? t.node : -1, t.IsValid() ? t.offset : 0.0);
    }

    session::SavePanes(config_, state_.view.panes);
    session::SaveLanguage(config_, i18n::ConfigLangKey());
    // 切り替えのたびでなくここで写す。切り替えて戻した値は読んだ値と同じなので書かず、ほかの窓の値を上書きしない。
    session::SaveDarkMode(config_, theme_service_.IsDarkMode());
    session::SaveZoomLevel(config_, state_.view.viewport.Zoom());
    // Save* はメモリに写すだけ。変えた値をここで 1 回のトランザクションでレジストリに書く。
    config_.Flush();
}

void App::OnDestroy()
{
    // ログオフ時は OS に打ち切られる前に済ませたいので、スレッドの join より先に保存する。
    if (initialized_) {
        SaveSession();
    }

    zoom_viewer_.Shutdown();
    mermaid_renderer_.Shutdown();
    // 計測ワーカーが measurer_ を参照したまま走らないよう、表の組みを待ってから参照を外して join する。
    table_jobs_.CancelAll();
    measurer_.SetScheduler(nullptr);
    layout_scheduler_.Shutdown();
    // Shutdown はキューを最後まで処理するので、結果を使わないタスクは先に空振りさせる。
    image_loader_.CancelPending();
    load_coordinator_.Cancel();
    scheduler_.Shutdown();
}

int App::SearchInputPosAt(float dip_x)
{
    const auto sbl = SearchBarLayoutFor(state_, ComputePaneLayout(state_).md_rect);
    return renderer_.HitTestSearchInput(state_.search.query_wide, dip_x - sbl.text_left(), sbl.text_width());
}

int App::GetSearchImeX()
{
    const auto sbl = SearchBarLayoutFor(state_, ComputePaneLayout(state_).md_rect);
    const float x = sbl.text_left() + renderer_.SearchImeX(BuildSearchBarRenderState(state_), sbl.text_width());
    const float s = state_.window.cached_dpi_scale;
    // EDIT は GetSearchEditRect に置くので、同じ丸めの左端から数える。
    return DipToPixel(x, s) - DipToPixel(sbl.input_rect.left, s);
}

RECT App::GetSearchEditRect()
{
    const auto sbl = SearchBarLayoutFor(state_, ComputePaneLayout(state_).md_rect);
    const float s = state_.window.cached_dpi_scale;
    return {
        DipToPixel(sbl.input_rect.left, s),
        DipToPixel(sbl.input_rect.top, s),
        DipToPixel(sbl.input_rect.right, s),
        DipToPixel(sbl.input_rect.bottom, s),
    };
}

void App::SetInitialDirectory(std::wstring_view dir_path)
{
    state_.file_explorer.SetDirectory(dir_path);
}

void App::RestoreScrollPosition()
{
    const auto pos = session::LoadScrollPosition(config_);
    if (pos.node >= 0) {
        state_.view.pending_scroll = ScrollTarget{ pos.node, static_cast<double>(pos.offset) };
    }
}

void App::SetInitialAnchor(std::wstring_view anchor)
{
    state_.view.pending_scroll = string_convert::WideToUtf8(anchor);
}

void App::ApplyZoom()
{
    // 表を組むワーカーはテーマと書式を読むので、変える前に止めて待つ。表は下で全部組み直しになる。
    table_jobs_.CancelAll();
    state_.document.layout_cache.InvalidateAllLayouts(state_.document.doc.GetNodes());
    theme_service_.ApplyZoom(state_.view.viewport.Zoom());
    measurer_.RecreateFormats();
    renderer_.OnThemeMetricsChanged();
    // 数式はズーム前の大きさで組んであるので、捨てずに倍率を掛けて置き直す。分数線などの 1px の下限もズームと一緒に太る・
    // 細る (ブラウザのズームと同じ) が、ズームのたびに組み直して行の高さが揺れるより、こちらを選んだ。
    FinishLayout(LayoutChange::Remeasure, LayoutCaller::Message);
    UpdateTitleBar();
}

void App::ToggleDarkMode()
{
    // 色のみの変更なのでテキストレイアウトは残す
    const bool dark = theme_service_.ToggleDarkMode();
    renderer_.OnThemeColorsChanged();
    ApplyDarkModeToWindow(hwnd_, dark);
    tooltip_.ApplyDarkMode(dark);
    FinishLayout(LayoutChange::Remeasure, LayoutCaller::Message);
    zoom_viewer_.SetDarkMode(dark);
}

App::HitResult App::HitTest(int px, int py)
{
    return hit_test::HitTest(app_controller::MakeMdPaneHitContext(state_, ComputePaneLayout(state_), PixelToDip(px, py)));
}

void App::OnLButtonDown(int px, int py, bool is_double_click)
{
    const auto dip = PixelToDip(px, py);

    if (HandleTitleBarClick(dip.x, dip.y)) {
        return;
    }

    const auto zone = PaneAtPoint(dip.x);
    switch (zone) {
    case PaneZone::None:
        return;
    case PaneZone::FilePane:
    case PaneZone::TocPane:
        HandleSidePaneClick(*ToPaneTarget(zone), dip.x, dip.y, is_double_click);
        return;
    case PaneZone::Splitter1:
        Dispatch(SplitterDragStartedAction{ PaneTarget::File });
        return;
    case PaneZone::Splitter2:
        Dispatch(SplitterDragStartedAction{ PaneTarget::Toc });
        return;
    case PaneZone::MdPane:
        HandleMdPaneClick(dip.x, dip.y, px, py, is_double_click);
        return;
    }
    std::unreachable();
}

void App::OnMButtonDown(int px, int py)
{
    const auto dip = PixelToDip(px, py);
    if (const FileEntry* entry = FileEntryAt(dip.x, dip.y)) {
        OpenInNewWindow(entry->full_path);
        return;
    }
    // 本文のリンクも、ブラウザと同じく中クリックで新しいウィンドウに開く。
    if (!IsOverMdPane(dip)) {
        return;
    }
    if (const auto link = app_controller::LinkAtPoint(state_, ComputePaneLayout(state_), dip)) {
        HandleLinkClick(link->url, /*new_window=*/true);
    }
}

void App::OnLButtonUp(int px, int py)
{
    if (!state_.view.IsDragging()) {
        return;
    }
    const auto* select = std::get_if<left_drag::TextSelect>(&state_.view.drag);
    if (!select) {
        Dispatch(LeftDragEndedAction{});
        return;
    }
    const int dx = px - select->click_x;
    const int dy = py - select->click_y;
    const auto hit = HitTest(px, py);
    const bool small_click = (dx * dx + dy * dy) < CLICK_DISTANCE_THRESHOLD_SQ;
    Dispatch(LeftDragEndedAction{ hit.node_index, hit.text_pos });
    if (!small_click || state_.view.viewport.GetSelection().active()) {
        return;
    }
    if (const auto link = app_controller::LinkAtHit(state_, hit)) {
        // ファイル一覧の項目と同じく Ctrl+クリックは新しいウィンドウ。
        HandleLinkClick(link->url, IsKeyDown(VK_CONTROL));
    }
    // GitHub と同じく、リンクの外の画像はクリックで原寸の画像を開く。
    else if (const auto image = app_controller::ImageAtHit(state_, hit)) {
        if (const std::wstring* path = resource_manager_.ImagePath(image->src)) {
            zoom_viewer_.OpenImage(*path, theme_service_.GetTheme().dark);
        }
    }
}

void App::OnMouseMove(int px, int py)
{
    const auto dip = PixelToDip(px, py);
    LeftDragMovedAction action{ .dip_x = dip.x, .dip_y = dip.y };
    // 入力欄とテキスト選択だけは、ポインタの位置を文字の位置に直して渡す。
    if (!state_.view.IsDragging()) {
        return;
    }
    if (std::holds_alternative<left_drag::SearchInput>(state_.view.drag)) {
        action.search_caret = SearchInputPosAt(dip.x);
    }
    else if (state_.view.IsSelectingText()) {
        const auto hit = HitTest(px, py);
        action.node_index = hit.node_index;
        action.text_pos = hit.text_pos;
    }
    Dispatch(action);
}

void App::OnMouseWheel(int px, int py, int delta, bool ctrl)
{
    const auto dip = PixelToDip(px, py);
    Dispatch(MouseWheelAction{ delta, ctrl, PaneAtPoint(dip.x), GetTickCount64(), WheelScrollLines() });
}

bool App::OnRButtonDown(int px, int py)
{
    // 左ドラッグ中の移動は OnMouseMove にしか届かずジェスチャが進まない。離すとメニューが出てドラッグも切れる。
    if (state_.view.IsDragging()) {
        return false;
    }
    const auto dip = PixelToDip(px, py);
    // タイトルバーのボタンは HTCLIENT なので届く。WM_CONTEXTMENU と同じく、タイトルバーの上では何も出さない。
    if (!IsOverMdPane(dip)) {
        return false;
    }
    Dispatch(RightClickGestureStartedAction{ dip.x, dip.y });
    return true;
}

bool App::OnRButtonUp(int px, int py)
{
    if (state_.interaction.gesture.GetPhase() == GesturePhase::Idle) {
        return false;
    }
    POINT pt{ px, py };
    ClientToScreen(hwnd_, &pt);
    Dispatch(RightClickGestureCompletedAction{ pt.x, pt.y });
    return true;
}

void App::OnRButtonMove(int px, int py)
{
    const auto dip = PixelToDip(px, py);
    Dispatch(RightClickGestureMovedAction{ dip.x, dip.y });
}

void App::HandleLinkClick(std::string_view url, bool new_window)
{
    const auto& doc = state_.document.doc;
    auto result = ClassifyLinkClick(url, doc.GetFilePath());
    switch (result.type) {
    case LinkClickResult::Type::None:
        return;
    case LinkClickResult::Type::Anchor:
        // 埋め込みの文書は引数で開けないので、新しいウィンドウにせずその場で飛ぶ。
        if (new_window && doc.HasBackingFile()) {
            OpenInNewWindow(doc.GetFilePath(), result.target);
            return;
        }
        Dispatch(NavigateAnchorAction{ std::move(result.target) });
        return;
    case LinkClickResult::Type::ExternalUrl:
        ShellOpenAsync(string_convert::Utf8ToWide(result.target));
        return;
    case LinkClickResult::Type::Embedded:
        Dispatch(OpenPathAction{ std::move(result.path) });
        return;
    case LinkClickResult::Type::LocalFile:
        if (new_window) {
            OpenInNewWindow(result.path, result.target);
            return;
        }
        Dispatch(OpenPathAction{ std::move(result.path), std::move(result.target) });
        return;
    }
    std::unreachable();
}

bool App::HandleTitleBarClick(float dip_x, float dip_y)
{
    if (dip_y >= TitleBar::BASE_HEIGHT) {
        return false;
    }

    const TitleBarHitZone zone = state_.window.titlebar.HitTest(dip_x, dip_y);
    if (RunBinding(app_controller::TitleBarClickBinding(zone))) {
        return true;
    }
    switch (zone) {
    case TitleBarHitZone::Settings:
        ShowSettingsDialog();
        break;
    case TitleBarHitZone::Minimize:
        ShowWindow(hwnd_, SW_MINIMIZE);
        break;
    case TitleBarHitZone::Maximize:
        ShowWindow(hwnd_, IsZoomed(hwnd_) ? SW_RESTORE : SW_MAXIMIZE);
        break;
    case TitleBarHitZone::Close:
        PostMessageW(hwnd_, WM_CLOSE, 0, 0);
        break;
    default:
        // タイトルバーのドラッグ領域などは WM_NCHITTEST で処理済み。
        break;
    }
    return true;
}

void App::HandleSearchBarClick(SearchBarHitZone zone, float dip_x, bool is_double_click)
{
    switch (zone) {
    case SearchBarHitZone::None:
        if (!is_double_click) {
            RunCommand(AppCommand::SearchSelectAll);
        }
        return;
    case SearchBarHitZone::Up:
        Dispatch(SearchStepAction{ .forward = false });
        return;
    case SearchBarHitZone::Down:
        Dispatch(SearchStepAction{ .forward = true });
        return;
    case SearchBarHitZone::CaseSensitive:
        Dispatch(ToggleCaseSensitiveAction{});
        return;
    case SearchBarHitZone::Highlight:
        Dispatch(ToggleHighlightAction{});
        return;
    case SearchBarHitZone::Close:
        Dispatch(CloseSearchBarAction{});
        return;
    case SearchBarHitZone::Input: {
        const int pos = SearchInputPosAt(dip_x);
        if (is_double_click) {
            Dispatch(SearchSelectWordAction{ pos });
        }
        else {
            Dispatch(SearchInputDragStartedAction{ pos });
        }
        return;
    }
    }
    std::unreachable();
}

void App::HandleOverlayButtonClick(const OverlayButtonHit& hit)
{
    const bool dark = theme_service_.GetTheme().dark;
    switch (hit.kind) {
    case OverlayButton::CodeCopy:
        clipboard_manager_.CopyCodeBlock(state_.document.doc, hit.node, dark);
        return;
    case OverlayButton::DiagramView:
        if (const Node* node = NodeOfType(state_.document.doc.GetNodes(), hit.node, NodeType::Diagram)) {
            zoom_viewer_.OpenDiagram(node->GetText(), hit.node, dark);
        }
        return;
    case OverlayButton::DiagramCopy:
    case OverlayButton::DiagramSave: {
        // ボタンは保存・コピーの元 (DiagramEntry::CanExport) があるときだけ出す。保存先を選ぶ間に文書が読み直されても
        // 描けるよう、描画命令を持って渡す。
        const auto* diagram = state_.document.layout_cache.FindDiagram(hit.node);
        auto drawing = diagram ? diagram->drawing : nullptr;
        if (hit.kind == OverlayButton::DiagramCopy) {
            clipboard_manager_.CopyDiagramToClipboard(std::move(drawing), MdContentWidth(state_));
        }
        else {
            clipboard_manager_.SaveDiagramAsPng(std::move(drawing), MdContentWidth(state_));
        }
        return;
    }
    case OverlayButton::None:
        return;
    }
    std::unreachable();
}

bool App::TryStartBlockHScrollDrag(const MdPaneHitContext& hit_ctx, float dip_x)
{
    const int hover = state_.view.hover.h_block;
    const auto geom = ResolveBlockHScrollGeometry(state_, hover);
    if (!geom.can_scroll() || !hit_test::BlockHScrollbarHitTest(hit_ctx, hover, geom.visible_width)) {
        return false;
    }
    Dispatch(BlockHScrollDragStartedAction{ hover, dip_x });
    return true;
}

void App::HandleMdPaneClick(float dip_x, float dip_y, int px, int py, bool is_double_click)
{
    using Kind = app_controller::MdPaneHit::Kind;
    const auto layout = ComputePaneLayout(state_);
    const auto hit_ctx = app_controller::MakeMdPaneHitContext(state_, layout, { dip_x, dip_y });
    const auto target = app_controller::ResolveMdPaneHit(state_, hit_ctx, layout, dip_x, dip_y);
    switch (target.kind) {
    case Kind::SearchBar:
        HandleSearchBarClick(target.search_bar, dip_x, is_double_click);
        return;
    case Kind::NavButton:
        Dispatch(NavigateHistoryAction{ .forward = target.nav == NavDirection::Forward });
        return;
    case Kind::OverlayButton:
        HandleOverlayButtonClick(target.overlay_button);
        return;
    case Kind::Scrollbar:
        Dispatch(MdScrollbarDragStartedAction{ dip_y });
        return;
    case Kind::None:
        return;
    case Kind::Content: {
        // テキスト選択より優先する。
        if (TryStartBlockHScrollDrag(hit_ctx, dip_x)) {
            return;
        }
        const auto hit = hit_test::HitTest(hit_ctx);
        if (is_double_click) {
            // 単語はカーソル下の文字で決める。文字の上でない (行末より右等) ときはキャレット位置で決める。
            Dispatch(SelectWordAction{ hit.node_index, hit.char_pos != hit_test::HitResult::kNoChar ? hit.char_pos : hit.text_pos });
            return;
        }
        Dispatch(TextSelectionStartedAction{ hit.node_index, hit.text_pos, px, py });
        return;
    }
    }
    std::unreachable();
}

void App::RefreshFilePane()
{
    state_.file_explorer.Refresh();
    Invalidate();
}

void App::HandleFileEntryClick(const FileEntry& entry)
{
    // ブラウザのリンクと同じく Ctrl+クリックは新しいウィンドウ。
    if (IsKeyDown(VK_CONTROL)) {
        OpenInNewWindow(entry.full_path);
        return;
    }
    if (entry.is_directory) {
        Dispatch(FilePaneDirectoryClickedAction{ entry.full_path });
        return;
    }
    if (entry.is_current) {
        return;
    }
    // 消えていたら読み込みの失敗 (HandleLoadFailureFallback) で知らせて一覧を直す。
    Dispatch(OpenPathAction{ entry.full_path });
}

const FileEntry* App::FileEntryAt(float dip_x, float dip_y)
{
    if (PaneAtPoint(dip_x) != PaneZone::FilePane) {
        return nullptr;
    }
    const auto hit = app_controller::ResolveSidePaneHit(state_, PaneTarget::File, ComputePaneLayout(state_), dip_x, dip_y);
    if (hit.scrollbar || hit.item < 0) {
        return nullptr;
    }
    return &state_.file_explorer.GetEntries()[hit.item];
}

void App::HandleSidePaneClick(PaneTarget target, float dip_x, float dip_y, bool is_double_click)
{
    const auto hit = app_controller::ResolveSidePaneHit(state_, target, ComputePaneLayout(state_), dip_x, dip_y);
    if (hit.in_header) {
        switch (hit.button) {
        case PaneHeaderButton::None:
            return;
        case PaneHeaderButton::Close:
            Dispatch(TogglePaneAction{ target });
            return;
        case PaneHeaderButton::Refresh:
            RefreshFilePane();
            return;
        case PaneHeaderButton::Reveal:
            Dispatch(FilePaneRevealCurrentFileAction{});
            return;
        }
        std::unreachable();
    }
    if (hit.scrollbar) {
        Dispatch(PaneScrollbarDragStartedAction{ target, dip_y });
        return;
    }
    // 1 回目のクリックで一覧が変わりうる (フォルダに入る) ので、2 回目を別の項目に当てない。
    if (hit.item < 0 || is_double_click) {
        return;
    }
    if (target == PaneTarget::File) {
        HandleFileEntryClick(state_.file_explorer.GetEntries()[hit.item]);
    }
    else {
        Dispatch(TocItemClickedAction{ state_.document.doc.GetToc()[hit.item].node_index });
    }
}

bool App::IsOverMdScrollbar(float dip_x, float dip_y)
{
    return app_controller::IsOverMdScrollbar(state_, ComputePaneLayout(state_), dip_x, dip_y);
}

void App::RefreshHoverAtCursor()
{
    // ボタンを押している間は WM_MOUSEMOVE でもホバーを引かない (ドラッグ側が扱う)。
    if (IsKeyDown(VK_LBUTTON) || IsKeyDown(VK_RBUTTON)) {
        return;
    }
    if (in_modal_loop_) {
        return;
    }
    POINT pt{};
    if (!GetCursorPos(&pt) || WindowFromPoint(pt) != hwnd_) {
        return;
    }
    // リサイズ枠やキャプションの上でカーソルを矢印に戻さない。
    if (SendMessageW(hwnd_, WM_NCHITTEST, 0, MAKELPARAM(pt.x, pt.y)) != HTCLIENT) {
        return;
    }
    ScreenToClient(hwnd_, &pt);
    OnMouseHover(pt.x, pt.y);
}

void App::OnMouseHover(int px, int py)
{
    auto [hover, cursor] = app_controller::ResolvePointerHover(state_, ComputePaneLayout(state_), px, py, IsZoomed(hwnd_));
    SetCursor(cursors_.Get(cursor));
    Dispatch(std::move(hover));
}

void App::OnContextMenu(int screen_x, int screen_y)
{
    POINT client_pt{ screen_x, screen_y };
    ScreenToClient(hwnd_, &client_pt);
    const auto dip = PixelToDip(client_pt.x, client_pt.y);

    const auto& selection = state_.view.viewport.GetSelection();
    const auto& panes = state_.view.panes;
    const PaneZone zone = PaneAtPoint(dip.x);
    const std::optional<PaneTarget> zoom_pane = ToPaneTarget(zone);
    // メニューを開いている間に一覧が変わりうるので、項目ではなくパスを持っておく。
    std::wstring entry_path;
    if (const FileEntry* entry = FileEntryAt(dip.x, dip.y)) {
        entry_path = entry->full_path;
    }
    const ContextMenuParams params{
        .env = MakePopupEnv(),
        .screen_x = screen_x,
        .screen_y = screen_y,
        .can_go_back = state_.view.nav_history.CanGoBack(),
        .can_go_forward = state_.view.nav_history.CanGoForward(),
        // 埋め込みの仮想パス (ヘルプ) は拡張子を持たないので、エディタで開けない。
        .can_edit_file = IsEditableTextFile(state_.document.doc.GetFilePath()),
        .has_selection = selection.active(),
        .dark_mode_checked = theme_service_.IsDarkMode(),
        .file_pane_checked = panes.IsSidePaneVisible(PaneTarget::File),
        .toc_pane_checked = panes.IsSidePaneVisible(PaneTarget::Toc),
        .show_file_items = zone == PaneZone::MdPane,
        .on_file_entry = !entry_path.empty(),
        .zoom = &ZoomOf(state_, zoom_pane),
        .on_zoom = [this, zoom_pane](ZoomDirection direction) { Dispatch(ZoomAction{ direction, 1, zoom_pane }); },
    };

    switch (const int cmd = ContextMenu::Show(hwnd_, params); cmd) {
    case IDM_NEW_WINDOW:
        // 項目の外なら空のまま渡し、表示中の文書を開かせる。
        OpenInNewWindow(entry_path);
        break;
    case IDM_NAV_BACK:
    case IDM_NAV_FORWARD:
        Dispatch(NavigateHistoryAction{ .forward = cmd == IDM_NAV_FORWARD });
        break;
    case IDM_EDIT_FILE: {
        // メニューを開いている間もメッセージは回り、文書が差し替わりうるので確かめ直す。
        const auto& file_path = state_.document.doc.GetFilePath();
        if (IsEditableTextFile(file_path)) {
            ShellOpenAsync(file_path);
        }
        break;
    }
    case IDM_COPY:
    case IDM_COPY_FORMATTED:
        RunCommand(cmd == IDM_COPY_FORMATTED ? AppCommand::CopyFormatted : AppCommand::Copy);
        break;
    case IDM_TOGGLE_DARK_MODE:
        RunCommand(AppCommand::ToggleDarkMode);
        break;
    case IDM_TOGGLE_FILE_PANE:
        Dispatch(TogglePaneAction{ PaneTarget::File });
        break;
    case IDM_TOGGLE_TOC_PANE:
        Dispatch(TogglePaneAction{ PaneTarget::Toc });
        break;
    default:
        break;
    }
}

PopupEnv App::MakePopupEnv() const noexcept
{
    return {
        .d2d_factory = renderer_.GetD2DFactory(),
        .d3d = renderer_.GetD3DDevice(),
        .device = renderer_.GetD2DDevice(),
        .dwrite_factory = renderer_.GetDWriteFactory(),
        .theme = &theme_service_.GetTheme(),
        .dpi_scale = state_.window.cached_dpi_scale,
        .modal_loop = &window_,
    };
}

void App::ShowSettingsDialog()
{
    const SettingsDialogParams params{
        .env = MakePopupEnv(),
        .on_language = [this](const i18n::Strings* chosen) { ApplyLanguage(chosen); },
    };
    SettingsDialog::Show(hwnd_, params);
}

void App::ApplyLanguage(const i18n::Strings* chosen)
{
    // 表示する文言が変わらなければ、選んだ値を保存するだけ。
    if (!i18n::SetLanguage(chosen)) {
        return;
    }
    renderer_.OnLanguageChanged();
    zoom_viewer_.ApplyLanguage();
    // 別のファイルを読み込み中ならそれに差し替わる。読み直すとその読み込みを取り消し、仮の履歴を確定させてしまう。
    if (IsHelpPath(state_.document.doc.GetFilePath()) && !load_coordinator_.IsActive()) {
        ShowEmbeddedResource(HELP_PATH);
    }
    Invalidate();
}

bool App::HasIdleWork()
{
    return state_.document.layout_cache.HasDirtyNodes() || state_.search.search_state.IsSearching() || state_.document.layout_cache.HasReleasedLayouts() ||
           image_loader_.HasLeftoverUploads() || mermaid_renderer_.HasLeftoverJobResults();
}

void App::RunIdleWork()
{
    DisposeReleasedLayouts();
    if (image_loader_.HasLeftoverUploads() || mermaid_renderer_.HasLeftoverJobResults()) {
        // 両方で 1 回分の持ち時間を分け合う。
        const auto deadline = std::chrono::steady_clock::now() + kImportSliceBudget;
        resource_manager_.OnImagesDecoded(deadline);
        mermaid_renderer_.ProcessJobResults(deadline);
        return;
    }
    if (state_.search.search_state.IsSearching()) {
        Dispatch(SearchContinueAction{});
        return;
    }
    if (state_.document.layout_cache.HasDirtyNodes()) {
        OnDeferredLayout();
    }
}

void App::FinishLayout(LayoutChange change, LayoutCaller caller)
{
    MENDO_PROFILE("FinishLayout");
    auto& viewport = state_.view.viewport;
    if (change == LayoutChange::Remeasure) {
        // 可視範囲を即時計測し、scroll_target があれば scroll_y を再評価する。
        const PaneRect md = ComputePaneLayout(state_).md_rect;
        layout_service_.ViewportLayout(state_.document.doc, state_.document.layout_cache, md.width, md.height);
    }
    // 計測や図の確定で内容が縮んだら、scroll_y を上限に収める。
    const double scroll_y = viewport.GetScrollY();
    viewport.ClampScroll(MdMaxScroll(state_));
    const bool clamped = viewport.GetScrollY() != scroll_y;
    switch (caller) {
    case LayoutCaller::Message:
        resource_manager_.FlushPendingResources();
        [[fallthrough]];
    case LayoutCaller::Paint:
        if (state_.document.layout_cache.HasDirtyNodes()) {
            deferred_layout_.settle = true;
        }
        else {
            resource_manager_.ScheduleResourceManage();
        }
        break;
    case LayoutCaller::Import:
        if (change == LayoutChange::Remeasure) {
            SetTimer(app_timer::Id::RESOURCE_MANAGE, app_timer::RESOURCE_MANAGE_DELAY_MS);
        }
        break;
    }
    if (caller != LayoutCaller::Paint && (change != LayoutChange::Offscreen || clamped)) {
        Invalidate();
    }
}

void App::OnDeferredLayout()
{
    MENDO_PROFILE("OnDeferredLayout");

    // 表やコードブロックが多いと同じノード数でも時間が大きく違うので、件数ではなく時間で区切る。件数で細かく区切ると、
    // 区切るたびに走査・Y の組み直し・ワーカーの待ち合わせが挟まる。
    constexpr auto kDeferredLayoutBudget = std::chrono::milliseconds(4);

    const PaneRect md = ComputePaneLayout(state_).md_rect;
    auto& cache = state_.document.layout_cache;
    auto& run = deferred_layout_;
    // 先読みが組むのは画面の外なので、見た目が変わるのは見えているノードが未計測だったか、スクロールバーが動いた
    // ときだけ。スクロールバーは一連の先読みの最初と比べる。
    const auto scrollbar = [&] {
        const auto bar = MdPaneScrollbar(cache, md, state_.theme->margin_bottom);
        return DeferredLayoutRun::Scrollbar{
            .thumb_y = ComputeThumbY(bar.info, state_.view.viewport.GetScrollY()), .thumb_height = bar.info.thumb_height, .shown = ShowsVScrollbar(bar.info, bar.may_grow)
        };
    };
    if (!run.scrollbar) {
        run.scrollbar = scrollbar();
    }
    const double scroll_y = state_.view.viewport.GetScrollY();
    const auto visible = ComputeVisibleNodeRange(cache, scroll_y, scroll_y + md.height);
    run.visible_dirty |= std::ranges::any_of(std::views::iota(visible.begin, visible.end), [&](size_t i) {
        if (cache[i].layout_dirty) {
            return true;
        }
        // 大きな表は画面の外の行をいつも退避しているので、見えている行だけを見る。
        const auto* table = cache[i].table_layout();
        const YRange local = YRange{ scroll_y, scroll_y + md.height }.ToLocal(cache.Top(i));
        return table && table->HasEvictedRowsIn(local.top, local.bottom);
    });
    const auto batch = layout_service_.ProcessDirtyBatch(
        state_.document.doc, cache, md.width, std::chrono::steady_clock::now() + kDeferredLayoutBudget,
        md.height, ResourceManager::DEFERRED_LAYOUT_BUFFER_SCREENS);
    run.measured |= batch.updated;

    // 中間バッチでは後始末をしない (FinishLayout の注記)
    if (batch.remaining) {
        return;
    }
    const DeferredLayoutRun done = std::exchange(run, {});
    // スクロールごとに先読みの範囲を確かめさせるので、多くは組むものが無い。画像と図の整理も待たせていなければ何もしない。
    if (!done.measured && !done.settle) {
        return;
    }
    // 画面の外だけを組んだなら描き直さない (PageDown のたびに次の画面を先読みするので、描き直すと同じ絵を描く)。
    // 0.5 DIP 未満のつまみの変化は見分けられない。位置が変われば後始末が描き直させる。
    const auto before = *done.scrollbar;
    const auto after = scrollbar();
    const bool bar_changed = before.shown != after.shown || std::abs(before.thumb_y - after.thumb_y) >= 0.5f ||
                             std::abs(before.thumb_height - after.thumb_height) >= 0.5f;
    FinishLayout(done.visible_dirty || bar_changed ? LayoutChange::Reflowed : LayoutChange::Offscreen, LayoutCaller::Message);
}

void App::EnsureNodeLayout(int node_index)
{
    layout_service_.EnsureNodeLayout(state_.document.doc, state_.document.layout_cache, ComputePaneLayout(state_).md_rect.width, node_index);
}

void App::OnInlineImagesUpdated(bool pending_resolved, bool sizes_changed)
{
    auto& cache = state_.document.layout_cache;
    if (pending_resolved || sizes_changed) {
        table_jobs_.NoteInlineChanged();
    }
    // 画像を持つノードも、捨てる前に見ている位置を覚える。寸法だけが変わったときは InvalidatePendingInline を通らない。
    state_.view.viewport.EnsureScrollTarget(cache);
    bool relayout = sizes_changed && cache.InvalidateLayoutsOf(state_.document.doc.GetImageNodeIndices());
    relayout |= pending_resolved && InvalidatePendingInline(/*force_tables=*/false);
    if (relayout) {
        FinishLayout(LayoutChange::Remeasure, LayoutCaller::Import);
    }
    else {
        Invalidate();
    }
}

void App::RecomputeLayout(IndexRange changed)
{
    layout_service_.RecomputeAfterDiagram(state_.document.doc, state_.document.layout_cache, changed);
    FinishLayout(LayoutChange::Reflowed, LayoutCaller::Import);
}
