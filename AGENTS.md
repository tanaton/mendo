# mendo - 高速＆省メモリMarkdownビュアー

## プロジェクト概要

- Direct2D/DirectWriteを使用して直接描画を行うMarkdownビュアーです。
- Markdownの描画はGitHubの見た目を参考にします。
- できるだけ高速かつ省メモリ動作し、メンテナンスしやすいコードベースを目指します。

## 技術スタック

- **言語**: C++23 (MSVC)
- **GUI**: Win32 API (`WNDCLASSEXW` + メッセージループ)
- **描画**: Direct2D (`ID2D1Factory1` + `ID2D1DeviceContext`)
- **テキスト**: DirectWrite (`IDWriteTextLayout`)
- **Markdownパーサ**: md4c (SAX型コールバック、`third_party/md4c/`)
- **ダイアグラム**: mermaid + QuickJS-ng (`third_party/mermaid/`)
- **数式**: KaTeX + QuickJS-ng (`third_party/katex/`)
- **ハッシュ**: rapidhash (`third_party/rapidhash/`)
- **テスト**: Google Test v1.18.0
- **ベンチマーク**: Google Benchmark v1.10.0 (`bench/`、`-DMENDO_BUILD_BENCHMARKS=ON` のときだけ)
- **ビルド**: CMake 4.2+ (Visual Studio 2026)

## ビルド方法

```bash
cmake -B build
cmake --build build --config Release -- //v:q //nologo
```

## テスト実行

```bash
build/tests/Release/mendo_tests.exe --gtest_brief=1
```

## ベンチマーク

```bash
cmake -B build_bench -DMENDO_BUILD_BENCHMARKS=ON
cmake --build build_bench --config Release --target mendo_bench -- //v:q //nologo
build_bench/bench/Release/mendo_bench.exe --benchmark_filter=<正規表現>
```

## Microsoft Store 用パッケージ

```bash
cmake --build build --config Release --target mendo_msix -- //v:q //nologo
```

- `build/mendo_<版>_x64.msix` ができる。署名は Store がするので、そのまま Partner Center に上げる。
- 手元で試すときは開発者モードで `Add-AppxPackage -Register build/msix/AppxManifest.xml` し、`mendo` コマンドかスタートメニューから起動する (`build/msix/mendo.exe` を直接起動するとパッケージの外で動く)。外すときは `Get-AppxPackage heiwaboke.mendo | Remove-AppxPackage`。
- ロゴ (`res/msix/Assets`) はアイコンを変えたら `pwsh scripts/make_msix_assets.ps1` で作り直す。

## 注意事項

- コメントには背景を簡潔にまとめる
- `third_party/` は外部コードなので編集しない
