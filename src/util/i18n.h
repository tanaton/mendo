#pragma once
#include "resource.h"
#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <iterator>
#include <string_view>

namespace i18n {

struct Strings {
    // タイトルバー tooltip
    std::wstring_view tooltip_open_file;
    std::wstring_view tooltip_help;
    std::wstring_view tooltip_theme_toggle;
    std::wstring_view tooltip_search;
    std::wstring_view tooltip_file_pane;
    std::wstring_view tooltip_toc_pane;
    std::wstring_view tooltip_minimize;
    std::wstring_view tooltip_maximize;
    std::wstring_view tooltip_restore;
    // タイトルバーとペインの閉じるボタン。
    std::wstring_view tooltip_close;

    std::wstring_view tooltip_pane_refresh;
    std::wstring_view tooltip_pane_reveal;

    std::wstring_view tooltip_search_prev;
    std::wstring_view tooltip_search_next;
    std::wstring_view tooltip_search_case;
    std::wstring_view tooltip_search_highlight;
    std::wstring_view tooltip_search_close;

    std::wstring_view tooltip_nav_back;
    std::wstring_view tooltip_nav_forward;

    // ジェスチャー/スワイプのオーバーレイ
    std::wstring_view gesture_back;
    std::wstring_view gesture_forward;

    // ブロック右上のボタンの tooltip
    std::wstring_view tooltip_save_image;
    std::wstring_view tooltip_copy_diagram;
    std::wstring_view tooltip_view_diagram;

    // 拡大表示ウィンドウ
    // 拡大表示の窓のタイトル。画像はファイル名の後ろに付ける。
    std::wstring_view viewer_diagram_title;
    std::wstring_view viewer_image_title;
    std::wstring_view viewer_zoom_in;
    std::wstring_view viewer_zoom_out;
    std::wstring_view viewer_fit;

    // コンテキストメニュー
    std::wstring_view menu_new_window;
    std::wstring_view menu_open_in_new_window;
    std::wstring_view menu_edit_file;
    std::wstring_view menu_copy;
    // コードブロックのコピーボタンと右クリックメニュー。
    std::wstring_view copy_formatted;
    std::wstring_view menu_dark_mode;
    std::wstring_view menu_file_pane;
    std::wstring_view menu_toc_pane;
    std::wstring_view menu_zoom;
    // 右クリックメニューのウィンドウ名 (読み上げ用)。Windows の表記に合わせる。
    std::wstring_view menu_title;

    std::wstring_view pane_header_files;
    std::wstring_view pane_header_toc;

    // システムメニュー
    std::wstring_view menu_reset_window;

    std::wstring_view toast_file_not_found;
    std::wstring_view toast_file_locked;
    std::wstring_view toast_file_too_large;
    std::wstring_view toast_file_read_failed;
    std::wstring_view toast_image_saved;
    std::wstring_view toast_image_save_failed;
    std::wstring_view toast_diagram_copied;
    std::wstring_view toast_copy_failed;
    std::wstring_view toast_diagram_view_failed;
    std::wstring_view toast_image_view_failed;

    std::wstring_view loading;

    // 図を描けなかったときの文言。mermaid の文言が無いときに出す。
    std::wstring_view diagram_error;
    // 描画命令にできない要素がある図。
    std::wstring_view diagram_unsupported;

    // 設定ダイアログ
    std::wstring_view settings_title;
    std::wstring_view settings_language;
    std::wstring_view settings_language_system;

    UINT help_resource_id;

    // 設定の General/Language に保存する値。
    std::wstring_view lang_key;
    // 言語の一覧に出す名前。どの言語の表示中でもその言語自身の表記で出す。
    std::wstring_view lang_name;
    // この言語の文言 (UI の決まった文言と lang_name) を組むロケール。漢字の字形をこの言語に合わせる。
    const wchar_t* lang_locale;
};

namespace detail {

// 1 行に 1 つの欄を、ja・en・zh・zh-Hant・ko の順に並べる (言語ごとの表より、訳の漏れと取り違えが見つけやすい)。
struct Row {
    std::wstring_view Strings::* field;
    std::array<std::wstring_view, 5> text;
};

// コンパイル時にだけ読む。行そのものは実行時の像に残らない。
consteval auto Rows()
{
    return std::to_array<Row>({
        { &Strings::tooltip_open_file,         { L"ファイルを開く (Ctrl+O)", L"Open File (Ctrl+O)", L"打开文件 (Ctrl+O)", L"開啟檔案 (Ctrl+O)", L"파일 열기 (Ctrl+O)" }                                             },
        { &Strings::tooltip_help,              { L"ヘルプ (F1)", L"Help (F1)", L"帮助 (F1)", L"說明 (F1)", L"도움말 (F1)" }                                                                                         },
        { &Strings::tooltip_theme_toggle,      { L"ダーク/ライトモード切替", L"Toggle Dark/Light Mode", L"切换深色/浅色模式", L"切換深色/淺色模式", L"다크/라이트 모드 전환" }                                      },
        { &Strings::tooltip_search,            { L"検索 (Ctrl+F)", L"Search (Ctrl+F)", L"搜索 (Ctrl+F)", L"搜尋 (Ctrl+F)", L"검색 (Ctrl+F)" }                                                                       },
        { &Strings::tooltip_file_pane,         { L"ファイルペイン (Ctrl+1)", L"File Pane (Ctrl+1)", L"文件窗格 (Ctrl+1)", L"檔案窗格 (Ctrl+1)", L"파일 창 (Ctrl+1)" }                                               },
        { &Strings::tooltip_toc_pane,          { L"目次ペイン (Ctrl+2)", L"TOC Pane (Ctrl+2)", L"目录窗格 (Ctrl+2)", L"目錄窗格 (Ctrl+2)", L"목차 창 (Ctrl+2)" }                                                    },
        { &Strings::tooltip_minimize,          { L"最小化", L"Minimize", L"最小化", L"最小化", L"최소화" }                                                                                                          },
        { &Strings::tooltip_maximize,          { L"最大化", L"Maximize", L"最大化", L"最大化", L"최대화" }                                                                                                          },
        { &Strings::tooltip_restore,           { L"元に戻す", L"Restore", L"还原", L"還原", L"이전 크기로 복원" }                                                                                                   },
        { &Strings::tooltip_close,             { L"閉じる", L"Close", L"关闭", L"關閉", L"닫기" }                                                                                                                   },
        { &Strings::tooltip_pane_refresh,      { L"更新", L"Refresh", L"刷新", L"重新整理", L"새로 고침" }                                                                                                          },
        { &Strings::tooltip_pane_reveal,       { L"現在のファイルの場所へ移動", L"Go to current file location", L"转到当前文件所在位置", L"前往目前檔案所在位置", L"현재 파일 위치로 이동" }                        },
        { &Strings::tooltip_search_prev,
         { L"前のマッチ (Shift+Enter)", L"Previous Match (Shift+Enter)", L"上一个匹配 (Shift+Enter)", L"上一個相符項目 (Shift+Enter)", L"이전 일치 항목 (Shift+Enter)" }                                            },
        { &Strings::tooltip_search_next,       { L"次のマッチ (Enter)", L"Next Match (Enter)", L"下一个匹配 (Enter)", L"下一個相符項目 (Enter)", L"다음 일치 항목 (Enter)" }                                        },
        { &Strings::tooltip_search_case,       { L"大文字/小文字を区別", L"Match Case", L"区分大小写", L"大小寫須相符", L"대/소문자 구분" }                                                                         },
        { &Strings::tooltip_search_highlight,  { L"全マッチをハイライト", L"Highlight All", L"突出显示所有匹配", L"醒目提示所有相符項目", L"모든 일치 항목 강조 표시" }                                             },
        { &Strings::tooltip_search_close,      { L"閉じる (Esc)", L"Close (Esc)", L"关闭 (Esc)", L"關閉 (Esc)", L"닫기 (Esc)" }                                                                                     },
        { &Strings::tooltip_nav_back,          { L"戻る (Alt+\u2190)", L"Back (Alt+\u2190)", L"后退 (Alt+←)", L"上一頁 (Alt+←)", L"뒤로 (Alt+←)" }                                                                  },
        { &Strings::tooltip_nav_forward,       { L"進む (Alt+\u2192)", L"Forward (Alt+\u2192)", L"前进 (Alt+→)", L"下一頁 (Alt+→)", L"앞으로 (Alt+→)" }                                                             },
        { &Strings::gesture_back,              { L"\u2190 戻る", L"\u2190 Back", L"← 后退", L"← 上一頁", L"← 뒤로" }                                                                                                },
        { &Strings::gesture_forward,           { L"\u2192 進む", L"\u2192 Forward", L"→ 前进", L"→ 下一頁", L"→ 앞으로" }                                                                                           },
        { &Strings::tooltip_save_image,        { L"画像を保存", L"Save Image", L"保存图像", L"儲存圖片", L"이미지 저장" }                                                                                           },
        { &Strings::tooltip_copy_diagram,      { L"クリップボードにコピー", L"Copy to clipboard", L"复制到剪贴板", L"複製到剪貼簿", L"클립보드에 복사" }                                                            },
        { &Strings::tooltip_view_diagram,      { L"拡大表示", L"Enlarge", L"放大查看", L"放大檢視", L"크게 보기" }                                                                                                  },
        { &Strings::viewer_diagram_title,      { L"図の拡大表示", L"Diagram Viewer", L"图表查看器", L"圖表檢視器", L"다이어그램 보기" }                                                                             },
        { &Strings::viewer_image_title,        { L"画像の拡大表示", L"Image Viewer", L"图片查看器", L"圖片檢視器", L"이미지 보기" }                                                                                 },
        { &Strings::viewer_zoom_in,            { L"拡大 (+)", L"Zoom In (+)", L"放大 (+)", L"放大 (+)", L"확대 (+)" }                                                                                               },
        { &Strings::viewer_zoom_out,           { L"縮小 (-)", L"Zoom Out (-)", L"缩小 (-)", L"縮小 (-)", L"축소 (-)" }                                                                                              },
        { &Strings::viewer_fit,                { L"全体を表示 (0)", L"Fit to Window (0)", L"适应窗口 (0)", L"符合視窗 (0)", L"창에 맞추기 (0)" }                                                                    },
        { &Strings::menu_new_window,           { L"新しいウィンドウ", L"New Window", L"新建窗口", L"新增視窗", L"새 창" }                                                                                           },
        { &Strings::menu_open_in_new_window,   { L"新しいウィンドウで開く", L"Open in New Window", L"在新窗口中打开", L"在新視窗中開啟", L"새 창에서 열기" }                                                        },
        { &Strings::menu_edit_file,            { L"エディタで開く", L"Open in Editor", L"在编辑器中打开", L"在編輯器中開啟", L"편집기에서 열기" }                                                                   },
        { &Strings::menu_copy,                 { L"コピー", L"Copy", L"复制", L"複製", L"복사" }                                                                                                                    },
        { &Strings::copy_formatted,            { L"書式付きコピー", L"Copy as HTML", L"复制为 HTML", L"複製為 HTML", L"HTML로 복사" }                                                                               },
        { &Strings::menu_dark_mode,            { L"ダークモード", L"Dark Mode", L"深色模式", L"深色模式", L"다크 모드" }                                                                                            },
        { &Strings::menu_file_pane,            { L"ファイルペイン", L"File Pane", L"文件窗格", L"檔案窗格", L"파일 창" }                                                                                            },
        { &Strings::menu_toc_pane,             { L"目次ペイン", L"TOC Pane", L"目录窗格", L"目錄窗格", L"목차 창" }                                                                                                 },
        { &Strings::menu_zoom,                 { L"ズーム", L"Zoom", L"缩放", L"縮放", L"확대/축소" }                                                                                                               },
        { &Strings::menu_title,                { L"コンテキスト メニュー", L"Context menu", L"上下文菜单", L"內容功能表", L"상황에 맞는 메뉴" }                                                                     },
        { &Strings::pane_header_files,         { L"ファイル", L"Files", L"文件", L"檔案", L"파일" }                                                                                                                 },
        { &Strings::pane_header_toc,           { L"目次", L"TOC", L"目录", L"目錄", L"목차" }                                                                                                                       },
        { &Strings::menu_reset_window,         { L"ウィンドウ位置をリセット(&R)", L"Reset Window Position (&R)", L"重置窗口位置(&R)", L"重設視窗位置(&R)", L"창 위치 초기화(&R)" }                                  },
        { &Strings::toast_file_not_found,      { L"ファイルが見つかりません", L"File not found", L"找不到文件", L"找不到檔案", L"파일을 찾을 수 없습니다" }                                                         },
        { &Strings::toast_file_locked,         { L"ファイルが他のアプリで使用中です", L"File is in use by another app", L"文件正被其他应用使用", L"檔案正被其他應用程式使用", L"다른 앱에서 파일을 사용 중입니다" } },
        { &Strings::toast_file_too_large,      { L"ファイルが大きすぎます", L"File is too large", L"文件过大", L"檔案太大", L"파일이 너무 큽니다" }                                                                 },
        { &Strings::toast_file_read_failed,    { L"ファイルの読み込みに失敗しました", L"Failed to read file", L"读取文件失败", L"無法讀取檔案", L"파일을 읽지 못했습니다" }                                         },
        { &Strings::toast_image_saved,         { L"画像を保存しました", L"Image saved", L"已保存图像", L"已儲存圖片", L"이미지를 저장했습니다" }                                                                    },
        { &Strings::toast_image_save_failed,   { L"画像の保存に失敗しました", L"Failed to save image", L"保存图像失败", L"無法儲存圖片", L"이미지를 저장하지 못했습니다" }                                          },
        { &Strings::toast_diagram_copied,      { L"クリップボードにコピーしました", L"Copied to clipboard", L"已复制到剪贴板", L"已複製到剪貼簿", L"클립보드에 복사했습니다" }                                      },
        { &Strings::toast_copy_failed,         { L"コピーに失敗しました", L"Copy failed", L"复制失败", L"複製失敗", L"복사하지 못했습니다" }                                                                        },
        { &Strings::toast_diagram_view_failed, { L"図を開けませんでした", L"Could not open the diagram", L"无法打开图表", L"無法開啟圖表", L"다이어그램을 열 수 없습니다" }                                         },
        { &Strings::toast_image_view_failed,   { L"画像を開けませんでした", L"Could not open the image", L"无法打开图片", L"無法開啟圖片", L"이미지를 열 수 없습니다" }                                             },
        { &Strings::loading,                   { L"読み込み中...", L"Loading...", L"正在加载...", L"正在載入...", L"불러오는 중..." }                                                                               },
        { &Strings::diagram_error,             { L"図の描画に失敗しました", L"Failed to render diagram", L"图表渲染失败", L"無法繪製圖表", L"다이어그램을 그리지 못했습니다" }                                      },
        { &Strings::diagram_unsupported,       { L"この図は描画できません", L"This diagram cannot be rendered", L"无法绘制此图表", L"無法繪製此圖表", L"이 다이어그램은 그릴 수 없습니다" }                         },
        { &Strings::settings_title,            { L"設定", L"Settings", L"设置", L"設定", L"설정" }                                                                                                                  },
        { &Strings::settings_language,         { L"言語", L"Language", L"语言", L"語言", L"언어" }                                                                                                                  },
        { &Strings::settings_language_system,  { L"OS の設定に合わせる", L"Use system setting", L"跟随系统设置", L"依照系統設定", L"시스템 설정 사용" }                                                             },
        { &Strings::lang_key,                  { L"ja", L"en", L"zh", L"zh-hant", L"ko" }                                                                                                                           },
        { &Strings::lang_name,                 { L"日本語", L"English", L"简体中文", L"繁體中文", L"한국어" }                                                                                                       },
    });
}

// どの欄も 1 行だけで埋まり、空の文言が無い。文言の欄の数は、ほかの 2 つの欄を除いた Strings の大きさから数える。
consteval bool RowsFillEveryField()
{
    constexpr auto rows = Rows();
    for (size_t i = 0; i < rows.size(); ++i) {
        for (size_t j = 0; j < i; ++j) {
            if (rows[i].field == rows[j].field) {
                return false;
            }
        }
        if (std::ranges::any_of(rows[i].text, &std::wstring_view::empty)) {
            return false;
        }
    }
    struct Others {
        UINT help_resource_id;
        const wchar_t* lang_locale;
    };
    return sizeof(Strings) == rows.size() * sizeof(std::wstring_view) + sizeof(Others);
}
static_assert(RowsFillEveryField());

consteval Strings Build(size_t lang, UINT help_resource_id, const wchar_t* lang_locale)
{
    Strings s{};
    for (const Row& row : Rows()) {
        s.*row.field = row.text[lang];
    }
    s.help_resource_id = help_resource_id;
    s.lang_locale = lang_locale;
    return s;
}

} // namespace detail

inline constexpr Strings kJa = detail::Build(0, IDR_HELP_MD, L"ja-jp");
inline constexpr Strings kEn = detail::Build(1, IDR_HELP_EN_MD, L"en-us");
inline constexpr Strings kZh = detail::Build(2, IDR_HELP_ZH_MD, L"zh-cn");
inline constexpr Strings kZhHant = detail::Build(3, IDR_HELP_ZH_HANT_MD, L"zh-tw");
inline constexpr Strings kKo = detail::Build(4, IDR_HELP_KO_MD, L"ko-kr");

// 書き換えは UI スレッドだけだが、読む側を縛らないよう atomic にする。各言語の表は static const で load 値は常に有効。
inline std::atomic<const Strings*> g_strings{ &kJa };

// 台湾・香港・マカオと、地域なしの zh-Hant を繁体字とみなす。残りの中国語 (中国本土・シンガポール・zh-Hans) は簡体字。
inline bool IsTraditionalChinese(LANGID langid) noexcept
{
    if (PRIMARYLANGID(langid) != LANG_CHINESE) {
        return false;
    }
    const WORD sub = SUBLANGID(langid);
    return sub == SUBLANG_CHINESE_TRADITIONAL || sub == SUBLANG_CHINESE_HONGKONG || sub == SUBLANG_CHINESE_MACAU ||
           langid == LANG_CHINESE_TRADITIONAL;
}

// 設定に言語が無いとき、OS の表示言語から選ぶ文言。
inline const Strings* StringsForUiLanguage(LANGID langid) noexcept
{
    switch (PRIMARYLANGID(langid)) {
    case LANG_JAPANESE:
        return &kJa;
    case LANG_KOREAN:
        return &kKo;
    case LANG_CHINESE:
        return IsTraditionalChinese(langid) ? &kZhHant : &kZh;
    default:
        return &kEn;
    }
}

// OS の表示言語に合わせたときの文言。
inline const Strings& SystemStrings() noexcept
{
    return *StringsForUiLanguage(GetUserDefaultUILanguage());
}

// 設定ダイアログの一覧の並び。
inline constexpr const Strings* kAllStrings[] = { &kJa, &kEn, &kZh, &kZhHant, &kKo };

// 設定で選んだ言語。nullptr は OS の表示言語に合わせる。g_strings と同じ理由で atomic にする。
inline std::atomic<const Strings*> g_chosen{ nullptr };

// chosen が nullptr なら OS の表示言語に合わせる。表示中の文言はすぐ切り替わる (文言は使うたびに S() から引く)。
// 表示する文言が変わったら true (「OS に合わせる」と OS と同じ言語の間では変わらない)。
inline bool SetLanguage(const Strings* chosen) noexcept
{
    g_chosen.store(chosen, std::memory_order_relaxed);
    const Strings* const shown = chosen ? chosen : &SystemStrings();
    return g_strings.exchange(shown, std::memory_order_acq_rel) != shown;
}

// config_lang は設定の値。空や知らない値は OS に合わせる。
inline void Init(std::wstring_view config_lang) noexcept
{
    const auto it = std::ranges::find(kAllStrings, config_lang, &Strings::lang_key);
    SetLanguage(it != std::end(kAllStrings) ? *it : nullptr);
}

inline const Strings* ChosenLanguage() noexcept
{
    return g_chosen.load(std::memory_order_relaxed);
}

inline const Strings& S() noexcept
{
    return *g_strings.load(std::memory_order_acquire);
}

// 設定に保存する値。OS に合わせるときは空にし、次回も OS の表示言語で決める。
inline std::wstring_view ConfigLangKey() noexcept
{
    const Strings* chosen = ChosenLanguage();
    return chosen ? chosen->lang_key : std::wstring_view{};
}

// 本文の書式に渡すロケール。漢字は同じ符号でも地域で字形が違い、DirectWrite はこれでフォールバック先を選ぶ
// (ja-jp: Yu Gothic UI、zh-cn: Microsoft YaHei UI、zh-tw / zh-hk: Microsoft JhengHei UI、ko-kr: Malgun Gothic)。
// 文書の言語は UI の言語設定 (英語 UI で日本語を読む人もいる) ではなく OS の表示言語から推す。
// これを使うのは文書から来る文字 (本文・ファイル名・目次・タイトル・検索語) だけ。メニュー・ペインの見出し・
// トースト・設定ダイアログなど UI の決まった文言は、選んだ言語の Strings::lang_locale で組む。OS と違う言語を選んでも
// UI のどこでも漢字をその言語の字形で揃えるため。漢字を使わない英語 (と文言を持たない言語) は日本語の字形にする。
inline const wchar_t* TextLocaleForUiLanguage(LANGID langid) noexcept
{
    const Strings* strings = StringsForUiLanguage(langid);
    if (strings == &kEn) {
        return kJa.lang_locale;
    }
    // 香港・マカオは同じ繁体字でも台湾と字形が違う。
    const WORD sub = SUBLANGID(langid);
    if (strings == &kZhHant && (sub == SUBLANG_CHINESE_HONGKONG || sub == SUBLANG_CHINESE_MACAU)) {
        return L"zh-hk";
    }
    return strings->lang_locale;
}

// Theme::text_locale がこれを持ち、本文と同じ書体の書式に渡す。
inline const wchar_t* TextLocale() noexcept
{
    static const wchar_t* const locale = TextLocaleForUiLanguage(GetUserDefaultUILanguage());
    return locale;
}

} // namespace i18n
