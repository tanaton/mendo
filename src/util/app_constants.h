#pragma once
#include <windows.h>

namespace app_timer {

// Win32 API に渡す際は std::to_underlying でキャスト。
enum class Id : UINT_PTR {
    LOADING_ANIM = 1,
    SWIPE_OVERLAY,
    TOAST,
    TOOLTIP,
    RESOURCE_MANAGE,
    FILE_RELOAD,
    JS_TRIM,
    DEVICE_RECREATE_RETRY,
    INLINE_TABLES,
    TRIM_WORKING_SET,
    IMAGE_RELOAD,
    SCROLL_SETTLE,
};

inline constexpr UINT FRAME_INTERVAL_MS = 16;             // ~60fps アニメーション用
inline constexpr UINT LOADING_SPINNER_DELAY_MS = 150;     // 読み込みがこれより長引いたらスピナーを出す (すぐ終わる読み込みでちらつかせない)
inline constexpr UINT FILE_RELOAD_DEBOUNCE_MS = 200;      // ファイル変更通知のデバウンス (文書と本文中の画像)
inline constexpr UINT FILE_RELOAD_RETRY_MS = 50;          // 書き込みの途中を読んだときと、テキスト選択のドラッグ中の読み直し間隔
inline constexpr UINT FILE_RELOAD_LOCKED_RETRY_MS = 1000; // 共有なしで開かれたまま長引いているファイルの読み直し間隔
inline constexpr UINT FILE_RELOAD_GROWING_MS = 1000;      // 書き続けられているファイルを読めたところまでで差し替える間隔の下限
inline constexpr UINT FILE_RELOAD_GAP_FIRST_MS = 50;      // 追っているファイルの書き込みが途切れたとき、次を待つ最初の窓
inline constexpr UINT FILE_RELOAD_GAP_MS = 500;           // 書き込みが続くのを一度確かめた後に、次を待つ窓
inline constexpr UINT RESOURCE_MANAGE_DELAY_MS = 150;     // 画面外の整理と範囲内の読み込み (OnResourceManageTimer) までの待ち
inline constexpr UINT TOAST_DURATION_MS = 1300;
inline constexpr UINT TOOLTIP_DELAY_MS = 500;
inline constexpr UINT DEVICE_RECREATE_RETRY_MS = 500; // 描画デバイスの作り直しに失敗した後の再試行間隔
// 非アクティブにした直後の描き直し (タイトルバーの色) や、すぐ戻る切り替えで外したページを触り直させない。
inline constexpr UINT TRIM_WORKING_SET_DELAY_MS = 1000;
// スクロールが止まったとみなし、図をビットマップからベクタの描画に戻すまでの時間
inline constexpr UINT SCROLL_SETTLE_MS = 500;

} // namespace app_timer

namespace app_msg {

inline constexpr UINT IMAGE_LOADED = WM_APP + 2;
inline constexpr UINT PARSE_COMPLETE = WM_APP + 6;
inline constexpr UINT MERMAID_JOB_DONE = WM_APP + 7;
inline constexpr UINT FILE_LISTED = WM_APP + 8;
// 計測ワーカーがインライン数式の描画を頼んだ (InlineMathTable::SetWake)。
inline constexpr UINT INLINE_MATH_REQUESTED = WM_APP + 9;
// 巨大な表を計測ワーカーで組み終えた (TableMeasureJobs::SetWake)。
inline constexpr UINT TABLE_MEASURED = WM_APP + 10;
// 拡大表示の画像を読み終えた (ZoomViewer)。
inline constexpr UINT VIEWER_IMAGE_DECODED = WM_APP + 11;

} // namespace app_msg
