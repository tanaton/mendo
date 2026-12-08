<#
.SYNOPSIS
    MSIX パッケージのロゴ画像 (res/msix/Assets) を res のアイコンから作り直す。

.DESCRIPTION
    16/32/64px のアイコンは小さいサイズ用に描き直した絵なので、各サイズは
    それ以上でいちばん小さい元の画像から縮めて作る。アイコンを変えたときだけ実行し、結果をコミットする。

.EXAMPLE
    pwsh scripts/make_msix_assets.ps1
#>
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
Add-Type -AssemblyName System.Drawing

$root = Split-Path -Parent $PSScriptRoot
$out = Join-Path $root 'res/msix/Assets'
$sources = @(
    @{ Size = 16; Path = 'res/mendo_16x16.png' }
    @{ Size = 32; Path = 'res/mendo_32x32.png' }
    @{ Size = 64; Path = 'res/mendo_64x64.png' }
    @{ Size = 256; Path = 'res/mendo_256x256.png' }
    @{ Size = 740; Path = 'example/image/mendo_740x740.png' }
)

# 名前の修飾子 (scale-200 など) は makepri が resources.pri に索引し、表示する倍率や大きさで選ばれる。
# アイコン自体が背景の角丸を持つので、プレート無し (altform-unplated) も同じ絵にする。
$images = [ordered]@{}
foreach ($scale in 100, 125, 150, 200, 400) {
    $images["Square44x44Logo.scale-$scale.png"] = [int][math]::Round(44 * $scale / 100, [MidpointRounding]::AwayFromZero)
    $images["Square150x150Logo.scale-$scale.png"] = [int][math]::Round(150 * $scale / 100, [MidpointRounding]::AwayFromZero)
    $images["StoreLogo.scale-$scale.png"] = [int][math]::Round(50 * $scale / 100, [MidpointRounding]::AwayFromZero)
}
foreach ($size in 16, 24, 32, 48, 256) {
    $images["Square44x44Logo.targetsize-$size.png"] = $size
    $images["Square44x44Logo.targetsize-${size}_altform-unplated.png"] = $size
}

if (Test-Path $out) {
    Remove-Item -Recurse -Force $out
}
New-Item -ItemType Directory -Force $out | Out-Null

foreach ($name in $images.Keys) {
    $size = $images[$name]
    $source = $sources | Where-Object { $_.Size -ge $size } | Select-Object -First 1
    $src = $source.Path
    Write-Host "$name ($size px, from $src)"
    # GDI+ は同じ大きさでも半透明の縁の色を丸めるので、写すだけにする。
    if ($source.Size -eq $size) {
        Copy-Item (Join-Path $root $src) (Join-Path $out $name)
        continue
    }
    $from = [System.Drawing.Bitmap]::new((Join-Path $root $src))
    $to = [System.Drawing.Bitmap]::new($size, $size, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($to)
    # 縁の外を透明として混ぜないよう、端の画素を折り返して補間させる。
    $attr = [System.Drawing.Imaging.ImageAttributes]::new()
    $attr.SetWrapMode([System.Drawing.Drawing2D.WrapMode]::TileFlipXY)
    $g.CompositingMode = [System.Drawing.Drawing2D.CompositingMode]::SourceCopy
    $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $g.DrawImage($from, [System.Drawing.Rectangle]::new(0, 0, $size, $size), 0, 0, $from.Width, $from.Height,
        [System.Drawing.GraphicsUnit]::Pixel, $attr)
    $to.Save((Join-Path $out $name), [System.Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $attr.Dispose(); $to.Dispose(); $from.Dispose()
}
