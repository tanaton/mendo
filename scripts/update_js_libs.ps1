<#
.SYNOPSIS
    third_party/mermaid と third_party/katex を npm の公式パッケージから入れ替える。

.DESCRIPTION
    KaTeX は npm レジストリから tarball を取り、レジストリが公開する integrity (SHA-512) で検証してから、
    埋め込むファイルとライセンスの文書だけを取り出して置き換える。mermaid は npm で入れたパッケージを
    mermaid_bundle.js を入口に esbuild で束ねる (npm も tarball を integrity で検証する)。Node.js が要る。

.EXAMPLE
    pwsh scripts/update_js_libs.ps1                                 # どちらも最新版
    pwsh scripts/update_js_libs.ps1 -Mermaid 13.0.0 -Katex 0.19.1   # 版を指定
#>
param(
    [string]$Mermaid = 'latest',
    [string]$Katex = 'latest',
    # mermaid を束ねる esbuild の版。束ねた結果が esbuild の版で変わらないように固定する。
    [string]$Esbuild = '0.28.2'
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
Set-StrictMode -Version Latest

$thirdParty = Join-Path (Split-Path $PSScriptRoot -Parent) 'third_party'

# $files は tarball 内のパス (package/ より下) → third_party/<name> の下の置き場所。
function Update-NpmPackage([string]$name, [string]$version, [hashtable]$files) {
    $meta = Invoke-RestMethod "https://registry.npmjs.org/$name/$version"
    $resolved = $meta.version
    Write-Host "$name $resolved"

    $work = Join-Path ([IO.Path]::GetTempPath()) "mendo-$name-$([guid]::NewGuid().ToString('N'))"
    New-Item -ItemType Directory $work | Out-Null
    try {
        $tgz = Join-Path $work "$name.tgz"
        Invoke-WebRequest $meta.dist.tarball -OutFile $tgz

        if ($meta.dist.integrity -notmatch '^sha512-(.+)$') {
            throw "想定外の integrity 形式: $($meta.dist.integrity)"
        }
        $expected = [BitConverter]::ToString([Convert]::FromBase64String($Matches[1])).Replace('-', '')
        if ((Get-FileHash $tgz -Algorithm SHA512).Hash -ne $expected) {
            throw "$name の tarball の SHA-512 がレジストリの integrity と一致しない"
        }

        $out = Join-Path $work 'out'
        New-Item -ItemType Directory $out | Out-Null
        # npm の tarball は全ファイルの時刻が 1985 年に固定されていて、そのままだとビルドが埋め込みを作り直さない (-m)
        $members = @($files.Keys | ForEach-Object { "package/$_" })
        & "$env:SystemRoot\System32\tar.exe" -xmzf $tgz -C $out @members
        if ($LASTEXITCODE -ne 0) {
            throw "tar.exe が失敗した (exit $LASTEXITCODE)。$name $resolved は配置が違うかもしれない"
        }

        $dest = Join-Path $thirdParty $name
        if (Test-Path $dest) {
            Remove-Item $dest -Recurse -Force
        }
        New-Item -ItemType Directory $dest | Out-Null
        foreach ($src in $files.Keys) {
            $target = Join-Path $dest $files[$src]
            New-Item -ItemType Directory -Force (Split-Path $target -Parent) | Out-Null
            Copy-Item (Join-Path $out "package/$src") $target
        }
    }
    finally {
        Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
    }
    return $resolved
}

# mermaid は mermaid_bundle.js を入口に、1 ファイルの縮小した IIFE (QuickJS で globalThis.mermaid になる) に束ねる。
# 置くのは束ねたもの・mermaid の LICENSE・束ねたコードを持つパッケージの THIRD_PARTY_NOTICES を集めたもの。
function Update-Mermaid([string]$version) {
    if (-not (Get-Command npm -ErrorAction SilentlyContinue)) {
        throw 'mermaid を束ねるには Node.js (npm) が要る'
    }
    $entry = Join-Path $PSScriptRoot 'mermaid_bundle.js'
    $work = Join-Path ([IO.Path]::GetTempPath()) "mendo-mermaid-$([guid]::NewGuid().ToString('N'))"
    New-Item -ItemType Directory $work | Out-Null
    Push-Location $work
    try {
        Set-Content package.json '{ "private": true }'
        # 束ねるのにパッケージのスクリプトは要らないので動かさない。出力は画面にだけ出す (関数の戻り値に混ぜない)。
        npm install --save-exact --ignore-scripts --no-audit --no-fund "mermaid@$version" "esbuild@$Esbuild" | Out-Host
        if ($LASTEXITCODE -ne 0) {
            throw "npm install が失敗した (exit $LASTEXITCODE)"
        }
        $package = Get-Content node_modules/mermaid/package.json -Raw | ConvertFrom-Json
        $resolved = $package.version
        Write-Host "mermaid $resolved"

        # 入口が mermaid の図をすべて登録しているか。図の種類が増えたまま束ねると、その図が描けなくなる。
        $diagrams = @($package.dependencies.PSObject.Properties.Name | Where-Object { $_ -like '@mermaid-js/diagram-*' })
        $registered = @([regex]::Matches((Get-Content $entry -Raw), "import\('(@mermaid-js/diagram-[^'/]+)'\)") | ForEach-Object { $_.Groups[1].Value })
        $differ = @(Compare-Object $diagrams $registered)
        if ($differ.Count -gt 0) {
            throw "mermaid_bundle.js が登録する図が mermaid $resolved の図と合わない: $(($differ | ForEach-Object { "$($_.SideIndicator) $($_.InputObject)" }) -join ', ')"
        }

        Copy-Item $entry entry.js
        node node_modules/esbuild/bin/esbuild entry.js --bundle --format=iife --minify --legal-comments=none --metafile=meta.json `
            --log-level=warning "--banner:js=// mermaid $resolved bundled by scripts/update_js_libs.ps1 (mermaid/slim with every diagram, without ASCII output)" `
            --outfile=mermaid.min.js | Out-Host
        if ($LASTEXITCODE -ne 0) {
            throw "esbuild が失敗した (exit $LASTEXITCODE)"
        }

        # 告知は束ねたコードを持つ @mermaid-js のパッケージから集める。mermaid の THIRD_PARTY_NOTICES は公式の版のために図の
        # パッケージの告知を写したもの (@mermaid-js/core の告知は入っていない) なので、見出しが集めた中にあることだけ確かめる。
        $inputs = (Get-Content meta.json -Raw | ConvertFrom-Json).inputs.PSObject.Properties.Name
        $bundled = @($inputs | ForEach-Object { if ($_ -match '^node_modules/(@mermaid-js/[^/]+)/') { $Matches[1] } } | Sort-Object -Unique)
        $notices = @($bundled | ForEach-Object { "node_modules/$_/THIRD_PARTY_NOTICES" } | Where-Object { Test-Path $_ } |
                ForEach-Object { (Get-Content $_ -Raw).TrimEnd() })
        $collected = $notices -join "`n`n"
        $headings = { param($text) [regex]::Matches($text, '(?m)^(\S[^\r\n]*)\r?\n-{3,}\r?$') | ForEach-Object { $_.Groups[1].Value } }
        $missing = @(& $headings (Get-Content node_modules/mermaid/THIRD_PARTY_NOTICES -Raw) | Where-Object { $_ -notin (& $headings $collected) })
        if ($missing.Count -gt 0) {
            throw "mermaid の THIRD_PARTY_NOTICES にあって束ねたパッケージの告知に無いもの: $($missing -join ', ')"
        }

        $dest = Join-Path $thirdParty 'mermaid'
        if (Test-Path $dest) {
            Remove-Item $dest -Recurse -Force
        }
        New-Item -ItemType Directory $dest | Out-Null
        Copy-Item mermaid.min.js (Join-Path $dest 'mermaid.min.js')
        Copy-Item node_modules/mermaid/LICENSE (Join-Path $dest 'LICENSE')
        [IO.File]::WriteAllText((Join-Path $dest 'THIRD_PARTY_NOTICES'), $collected.Replace("`r`n", "`n") + "`n")
    }
    finally {
        Pop-Location
        Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
    }
    return $resolved
}

# KaTeX は UMD の縮小版 (QuickJS で globalThis.katex になる) と、描画に使う書体 20 個の woff2 (DirectWrite が展開して読む)。
# 書体の一覧は math_raster.h の kKatexFontFiles と同じ。
$katexFonts = @(
    'AMS-Regular', 'Caligraphic-Bold', 'Caligraphic-Regular', 'Fraktur-Bold', 'Fraktur-Regular',
    'Main-Bold', 'Main-BoldItalic', 'Main-Italic', 'Main-Regular', 'Math-BoldItalic',
    'Math-Italic', 'SansSerif-Bold', 'SansSerif-Italic', 'SansSerif-Regular', 'Script-Regular',
    'Size1-Regular', 'Size2-Regular', 'Size3-Regular', 'Size4-Regular', 'Typewriter-Regular'
)
$katexFiles = @{ 'dist/katex.min.js' = 'katex.min.js'; 'LICENSE' = 'LICENSE' }
foreach ($font in $katexFonts) {
    $katexFiles["dist/fonts/KaTeX_$font.woff2"] = "fonts/KaTeX_$font.woff2"
}
$mermaidVersion = Update-Mermaid $Mermaid
$katexVersion = Update-NpmPackage 'katex' $Katex $katexFiles

Write-Host @"

次の手順:
  1. cmake --build build --config Release
  2. example/test.md のライブラリ一覧にある mermaid の版を $mermaidVersion に、KaTeX の版を $katexVersion にする
  3. THIRD_PARTY_LICENSES.md の mermaid の告知を third_party/mermaid/THIRD_PARTY_NOTICES に合わせる
"@
