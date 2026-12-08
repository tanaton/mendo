cmake_minimum_required(VERSION 4.2)
# バージョンはここにだけ書く。rc の VERSIONINFO と設定ダイアログの表示は、下で作る mendo_version.h から読む。
project(mendo VERSION 0.5.2.0 LANGUAGES CXX C)
# rc の FILEVERSION が 4 つの数を取るので、リリースのタグ (v0.5.1.0) と同じ 4 つで書く。
if(PROJECT_VERSION_TWEAK STREQUAL "")
    message(FATAL_ERROR "mendo: project(VERSION) needs four components, e.g. 0.5.1.0.")
endif()
# MSIX の版の 4 つ目は Microsoft Store が使うので、パッケージに入れる版は 0 で終わる必要がある。
if(NOT PROJECT_VERSION_TWEAK EQUAL 0)
    message(FATAL_ERROR "mendo: the fourth component of project(VERSION) must be 0 for the Microsoft Store package.")
endif()
# コンパイル定義で渡すと上げるたびに全部の翻訳単位が組み直しになるので、ヘッダーにして読むファイルを絞る。
set(MENDO_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
configure_file(src/util/mendo_version.h.in "${MENDO_GENERATED_DIR}/mendo_version.h" @ONLY)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 単一exeで配布するためにCRTを静的リンク
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# cmake_minimum_required が 4.0 未満だった頃に作った build は、キャッシュの既定のフラグに /RTC1 が残り、ターゲットごとに
# 外せない (/O2 と一緒に使えない)。フラグからは除き、/RTC は MSVC_RUNTIME_CHECKS の既定に付けさせる。
foreach(lang C CXX)
    string(REPLACE "/RTC1" "" CMAKE_${lang}_FLAGS_DEBUG "${CMAKE_${lang}_FLAGS_DEBUG}")
endforeach()

# ---- MSVCビルド最適化 ----
# /MP: マルチプロセッサコンパイル（各ターゲット内で並列コンパイル）
add_compile_options(/MP)
# /GR-: RTTI を使わない (dynamic_cast も typeid も無い) ので型情報を exe に載せない。テストとベンチの依存も同じに組み、
#   多態のクラスの vtable を /GR と /GR- の翻訳単位で取り違えないようにする。
add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/GR->)

# /GL: プログラム全体の最適化（コンパイル時にLTCGを有効化）
# /Gy: 関数レベルリンク（リンカが未使用関数を除去可能にする）
# /Gw: グローバルデータも COMDAT 化し、/OPT:REF で未使用分を除去させる
# quickjs だけは /GL を付けない (理由は quickjs の節)。
add_compile_options(
    $<$<AND:$<CONFIG:Release>,$<NOT:$<STREQUAL:$<TARGET_PROPERTY:NAME>,quickjs>>>:/GL>
    $<$<CONFIG:Release>:/Gy>
    $<$<CONFIG:Release>:/Gw>
)

# /LTCG: リンク時コード生成
# /OPT:REF: 未参照の関数/データを除去
# /OPT:ICF: 同一COMDATの統合
# /STACK: スレッドのスタックの予約を既定の 1MB から 8MB にする。QuickJS は JS の呼び出しごとに C スタックを使い、
#   1MB (JS に 512KB) では KaTeX が分数 3 段・行列 2 段の入れ子までしか描けなかった (PeleEngine の kJsStackBytes)。
#   JS はワーカーでも、テストとベンチの主スレッドでも走るので、スレッドごとではなく exe の既定を変える。
#   予約だけなので、空の文書でも test.md でも commit・private WS は変わらない (使った分だけコミットされる)。
add_link_options(
    $<$<CONFIG:Release>:/LTCG>
    $<$<CONFIG:Release>:/OPT:REF>
    $<$<CONFIG:Release>:/OPT:ICF>
    /STACK:8388608
)

# 静的ライブラリにもリンカが処理できるよう/LTCGが必要
set(CMAKE_STATIC_LINKER_FLAGS_RELEASE "${CMAKE_STATIC_LINKER_FLAGS_RELEASE} /LTCG")

# ---- Tracy プロファイラ（オプション） ----
# 開発時のフレーム/ゾーン計測用で、配布では OFF。<tracy/Tracy.hpp> は <windows.h> を引き込むので、
# Tracy の zone/frame マクロは profiler.h 経由で使う。
option(MENDO_USE_TRACY "Build with Tracy profiler client" OFF)

include(FetchContent)
if(MENDO_USE_TRACY)
    # TRACY_ENABLE (クライアント側の計装) は、Tracy の CMakeLists が TracyClient のコンパイル定義として伝える。
    # TRACY_ON_DEMAND は GUI が接続するまで計測を溜めないので、起動しただけではメモリを食わない。
    set(TRACY_ENABLE    ON CACHE BOOL "" FORCE)
    set(TRACY_ON_DEMAND ON CACHE BOOL "" FORCE)
    set(TRACY_STATIC    ON CACHE BOOL "" FORCE)
    FetchContent_Declare(
        tracy
        URL https://github.com/wolfpld/tracy/archive/refs/tags/v0.15.0.tar.gz
    )
    FetchContent_MakeAvailable(tracy)
    # CRT 設定をプロジェクト全体と揃える（/MT[d]）。
    if(TARGET TracyClient)
        set_target_properties(TracyClient PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        target_compile_options(TracyClient PRIVATE /W0)
    endif()
endif()

# ---- QuickJS-ng（pele と KaTeX を動かす） ----
# ライブラリの 4 ファイルだけを組む。SOURCE_SUBDIR を無い場所にして、同梱の CMakeLists (qjs などの実行ファイル) を読ませない。
FetchContent_Declare(
    quickjs
    URL https://github.com/quickjs-ng/quickjs/archive/refs/tags/v0.18.0.tar.gz
    URL_HASH SHA256=28bcd89aa3683fd2a946537e5ce3f11cc46b5cbf3383c7561aaef3df5ff9f1dd
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR _none
)
FetchContent_MakeAvailable(quickjs)
add_library(quickjs STATIC
    ${quickjs_SOURCE_DIR}/quickjs.c
    ${quickjs_SOURCE_DIR}/libregexp.c
    ${quickjs_SOURCE_DIR}/libunicode.c
    ${quickjs_SOURCE_DIR}/dtoa.c
)
target_include_directories(quickjs SYSTEM PUBLIC ${quickjs_SOURCE_DIR})
# 同梱の CMakeLists と同じ定義と C11 (Windows の原子操作は /experimental:c11atomics)。
target_compile_definitions(quickjs PRIVATE _GNU_SOURCE WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0601)
set_target_properties(quickjs PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS ON)
target_compile_options(quickjs PRIVATE /W0 /experimental:c11atomics)
# quickjs は LTCG の下で組むと解釈実行が遅いため /GL (LTCG) から外す。外すのは先頭の add_compile_options の条件で行う
# (ここで /GL- を足すと警告 D9025 が出る)。clang-cl はさらに速いが、手元と CI で版が揃わないので MSVC で組む。
# Debug でも quickjs は最適化して組む。/Od では JS の呼び出しごとの C スタックが大きく、同じ kJsStackBytes で描ける数式の入れ子が
# Release よりずっと浅くなる (/RTC1 を外すだけでは足りない)。assert は残る。
target_compile_options(quickjs PRIVATE $<$<CONFIG:Debug>:/O2> $<$<CONFIG:Debug>:/Ob2>)
# /RTC は /O2 と一緒に使えない。
set_target_properties(quickjs PROPERTIES MSVC_RUNTIME_CHECKS "")

# pele と KaTeX はビルドの時にバイトコードにして埋め込み、実行時のコンパイルを省く。同じ quickjs で組むので版は必ず合う。
add_executable(mendo_js_compile src/mermaid/js_compile.cpp)
target_link_libraries(mendo_js_compile PRIVATE quickjs)
target_compile_options(mendo_js_compile PRIVATE /W4 /utf-8)
set(MENDO_JS_BYTECODE_DIR "${CMAKE_BINARY_DIR}/js_bytecode")
set(MENDO_JS_BYTECODE "${MENDO_JS_BYTECODE_DIR}/pele.qbc" "${MENDO_JS_BYTECODE_DIR}/katex.qbc")
add_custom_command(
    OUTPUT ${MENDO_JS_BYTECODE}
    COMMAND ${CMAKE_COMMAND} -E make_directory "${MENDO_JS_BYTECODE_DIR}"
    COMMAND mendo_js_compile "${CMAKE_SOURCE_DIR}/third_party/pele/pele.mjs" "${MENDO_JS_BYTECODE_DIR}/pele.qbc" module
    COMMAND mendo_js_compile "${CMAKE_SOURCE_DIR}/third_party/katex/katex.min.js" "${MENDO_JS_BYTECODE_DIR}/katex.qbc" global
    DEPENDS mendo_js_compile "${CMAKE_SOURCE_DIR}/third_party/pele/pele.mjs" "${CMAKE_SOURCE_DIR}/third_party/katex/katex.min.js"
    VERBATIM
)
add_custom_target(mendo_js_bytecode DEPENDS ${MENDO_JS_BYTECODE})

# ---- md4c（サードパーティ） ----
# Document テキスト表現は UTF-8 (char) 固定。md4c は MD_CHAR=char で動作する。
add_library(md4c STATIC third_party/md4c/md4c.c)
target_include_directories(md4c PUBLIC third_party/md4c)
target_compile_options(md4c PRIVATE /W0)

# ---- rapidhash（サードパーティ、ヘッダーのみ） ----
add_library(rapidhash INTERFACE)
target_include_directories(rapidhash SYSTEM INTERFACE third_party/rapidhash)

# ---- コアライブラリ（テストがリンクするコード。WinMain・App は含まない） ----
add_library(mendo_core STATIC
    src/core/document.cpp
    src/core/document_utils.cpp
    src/core/anchor.cpp
    src/core/parser.cpp
    src/core/html_entities.cpp
    src/core/selection_html.cpp
    src/core/syntax.cpp
    src/layout/layout_cache.cpp
    src/layout/layout.cpp
    src/layout/layout_computer.cpp
    src/layout/dwrite_measurer.cpp
    src/layout/inline_math.cpp
    src/layout/doc_dwrite_bridge.cpp
    src/render/command_generator.cpp
    src/render/command_executor.cpp
    src/ui/context_menu.cpp
    src/ui/search_state.cpp
    src/ui/settings_dialog.cpp
    src/ui/titlebar.cpp
    src/ui/tooltip.cpp
    src/ui/zoom_viewer.cpp
    src/input/hit_test_service.cpp
    src/io/file_explorer.cpp
    src/io/config_service.cpp
    src/io/image_loader.cpp
    src/io/file_watcher.cpp
    src/mermaid/mermaid.cpp
    src/mermaid/mermaid_util.cpp
    src/mermaid/diagram_raster.cpp
    src/mermaid/pele_engine.cpp
    src/theme/theme.cpp
    src/app/async_load_coordinator.cpp
    src/app/app_controller.cpp
    src/app/clipboard_manager.cpp
    src/app/nav.cpp
    src/app/reducer.cpp
    src/app/resource_manager.cpp
    src/app/startup_plan.cpp
    src/app/theme_service.cpp
    src/util/d2d_util.cpp
    src/util/file_io.cpp
    src/util/pane_layout.cpp
    src/util/task_scheduler.cpp
    src/util/win32_util.cpp
)
target_include_directories(mendo_core PUBLIC
    src src/app src/window src/core src/render src/layout
    src/ui src/input src/io src/mermaid src/theme src/util
)
# mendo_version.h を読むのは settings_dialog.cpp だけなので、テストやベンチには伝えない。
target_include_directories(mendo_core PRIVATE "${MENDO_GENERATED_DIR}")
target_compile_definitions(mendo_core PUBLIC
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
)
# リンクする OS のライブラリはここにまとめる (ソースの #pragma comment(lib) は使わない)。
# windowscodecs は DLL を静的に読まないが、WIC の GUID がこの lib にある。
target_link_libraries(mendo_core PUBLIC
    md4c quickjs rapidhash d2d1 dwrite windowscodecs dwmapi uxtheme ole32 shell32 comdlg32 ktmw32
)
if(MENDO_USE_TRACY)
    # profiler.h のマクロを Tracy 呼び出しに展開するスイッチ。TRACY_ENABLE は TracyClient から伝わる。
    target_compile_definitions(mendo_core PUBLIC MENDO_USE_TRACY)
    target_link_libraries(mendo_core PUBLIC Tracy::TracyClient)
endif()
# /Zc:preprocessor (__VA_OPT__ 等) は、profiler.h の MENDO_LOGF/TRACEF が利用側の TU でも展開されるので
# PUBLIC で伝える (依存先の Tracy/md4c には伝わらない)。
target_compile_options(mendo_core PUBLIC /W4 /utf-8 /Zc:preprocessor)

# ---- プリコンパイル済みヘッダー ----
# `<pch.h>` 形式で指定するのは、CMake が生成する wrapper に絶対パスを書かれると
# 日本語パス配下では MSVC `/utf-8` と衝突するため。
target_precompile_headers(mendo_core PRIVATE <pch.h>)

# ---- メイン実行ファイル ----
add_executable(mendo WIN32
    src/main.cpp
    src/window/window.cpp
    src/app/app.cpp
    src/render/renderer.cpp
    src/render/renderer_device.cpp
    res/mendo.rc
)
target_link_libraries(mendo PRIVATE mendo_core comctl32 d3d11 imm32 delayimp)
add_dependencies(mendo mendo_js_bytecode)
set_source_files_properties(res/mendo.rc PROPERTIES OBJECT_DEPENDS "${MENDO_JS_BYTECODE}" INCLUDE_DIRECTORIES "${MENDO_JS_BYTECODE_DIR};${MENDO_GENERATED_DIR}")
# ファイルダイアログでしか使わないので、起動時にロードしない。
# comctl32 は検索の EDIT とツールチップを初めて作るときまで要らない。
# shell32 はドロップと外部で開くときにしか使わない。
# ktmw32 (レジストリのトランザクション) は設定を書く終了時にしか使わない。KnownDLLs にも無い (下の理由)。
target_link_options(mendo PRIVATE /DELAYLOAD:comdlg32.dll /DELAYLOAD:comctl32.dll /DELAYLOAD:shell32.dll /DELAYLOAD:ktmw32.dll)
# KnownDLLs に無い DLL を静的インポートすると、ローダーが exe と同じフォルダを先に探すので
# Downloads 等に置かれた偽 DLL を読んでしまう。遅延ロードにして、wWinMain 先頭の
# SetDefaultDllDirectories (System32 限定) の後で解決させる。
target_link_options(mendo PRIVATE
    /DELAYLOAD:d2d1.dll /DELAYLOAD:dwrite.dll /DELAYLOAD:d3d11.dll /DELAYLOAD:dwmapi.dll /DELAYLOAD:uxtheme.dll
    /DEPENDENTLOADFLAG:0x800
)
# 自動生成マニフェストを無効化（RC経由で独自のマニフェストを提供するため）
target_link_options(mendo PRIVATE /MANIFEST:NO)

target_precompile_headers(mendo REUSE_FROM mendo_core)

# ---- Microsoft Store 用の MSIX パッケージ ----
# --target mendo_msix で build/mendo_<版>_x64.msix を作る。通常のビルドには含めない。
# Store が署名し直すので署名はしない。手元では開発者モードで build/msix を
# Add-AppxPackage -Register で入れて試す (msix/mendo.exe を直接起動するとパッケージの外で動く)。
cmake_host_system_information(RESULT MENDO_KITS_ROOT QUERY WINDOWS_REGISTRY
    "HKLM/SOFTWARE/Microsoft/Windows Kits/Installed Roots" VALUE KitsRoot10)
file(TO_CMAKE_PATH "${MENDO_KITS_ROOT}" MENDO_KITS_ROOT)
foreach(_mendo_tool IN ITEMS makeappx makepri)
    string(TOUPPER "${_mendo_tool}" _mendo_var)
    find_program(MENDO_${_mendo_var} ${_mendo_tool}.exe
        HINTS "${MENDO_KITS_ROOT}/bin/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64" "$ENV{WindowsSdkVerBinPath}/x64"
        NO_DEFAULT_PATH)
endforeach()
unset(_mendo_tool)
unset(_mendo_var)
if(MENDO_MAKEAPPX AND MENDO_MAKEPRI)
    set(MENDO_MSIX_LAYOUT "${CMAKE_BINARY_DIR}/msix")
    configure_file(res/msix/AppxManifest.xml.in "${MENDO_GENERATED_DIR}/AppxManifest.xml" @ONLY)
    # ロゴの名前の修飾子 (scale-200 など) から表示に合う画像を選ばせるため、resources.pri を作って入れる。
    add_custom_target(mendo_msix
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${MENDO_MSIX_LAYOUT}"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_SOURCE_DIR}/res/msix/Assets" "${MENDO_MSIX_LAYOUT}/Assets"
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:mendo>" "${MENDO_GENERATED_DIR}/AppxManifest.xml" "${MENDO_MSIX_LAYOUT}"
        COMMAND "${MENDO_MAKEPRI}" new /pr "${MENDO_MSIX_LAYOUT}" /cf "${CMAKE_SOURCE_DIR}/res/msix/priconfig.xml"
            /mn "${MENDO_MSIX_LAYOUT}/AppxManifest.xml" /of "${MENDO_MSIX_LAYOUT}/resources.pri" /o
        COMMAND "${MENDO_MAKEAPPX}" pack /d "${MENDO_MSIX_LAYOUT}" /p "${CMAKE_BINARY_DIR}/mendo_${PROJECT_VERSION}_x64.msix" /o
        VERBATIM
    )
    add_dependencies(mendo_msix mendo)
else()
    message(STATUS "mendo: makeappx/makepri not found; the mendo_msix target is not available.")
endif()

# ---- アセンブラリスト出力（オプション） ----
# /GL 有効時はリストをリンカが LTCG 後のコードで書き出す。出力先はコンパイル時に
# 埋め込まれるため、mendo_core をリンクする mendo_tests も同じファイルを上書きする。
# mendo の結果だけ欲しいときは --target mendo でビルドする。
option(MENDO_ASM_LISTING "Emit source-annotated assembly listings (/FAs)" OFF)
if(MENDO_ASM_LISTING)
    foreach(_mendo_target mendo_core mendo)
        target_compile_options(${_mendo_target} PRIVATE
            /FAs "/Fa${CMAKE_BINARY_DIR}/asm/$<CONFIG>/")
    endforeach()
    unset(_mendo_target)
endif()

# ---- テスト ----
option(MENDO_BUILD_TESTS "Build tests" ON)
if(MENDO_BUILD_TESTS)
    FetchContent_Declare(
        googletest
        URL https://github.com/google/googletest/archive/refs/tags/v1.18.0.zip
    )
    # CRT は CMAKE_MSVC_RUNTIME_LIBRARY を定義してあるので、gtest も静的リンク (/MT) で組まれる。
    # gmock は使っていない。
    set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)

    add_subdirectory(tests)
endif()

# ---- ベンチマーク ----
# tests/ のヘルパーとモックを使う。それらは gtest を include するので、テストのビルドが要る。
option(MENDO_BUILD_BENCHMARKS "Build benchmarks" OFF)
if(MENDO_BUILD_BENCHMARKS)
    if(NOT MENDO_BUILD_TESTS)
        message(FATAL_ERROR "mendo: MENDO_BUILD_BENCHMARKS requires MENDO_BUILD_TESTS.")
    endif()
    FetchContent_Declare(
        benchmark
        URL https://github.com/google/benchmark/archive/refs/tags/v1.10.0.zip
    )
    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_WERROR OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_INSTALL_DOCS OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(benchmark)
    add_subdirectory(bench)
endif()
