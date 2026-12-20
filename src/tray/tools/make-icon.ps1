<#
  Generates the Pluto icons (Windows PowerShell 5.1 + System.Drawing):

    src\tray\pluto.ico          app + tray icon (resource ID 1): blue rounded square, two overlapping white windows
    src\tray\pluto-paused.ico   tray icon while paused (resource ID 2): same, greyed out

  Each .ico holds 16, 20, 24, 32, 40, 48, 64 (32-bit BMP with alpha) and 256 (PNG) px images.
  Every size is drawn directly at its pixel size (no downscaling) so the 16 px one stays crisp.

    powershell -ExecutionPolicy Bypass -File src\tray\tools\make-icon.ps1 [-PreviewDir <folder>]

  -PreviewDir also writes one PNG per size plus a contact sheet, for eyeballing the result.
#>
param([string]$PreviewDir = '')
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

$trayDir = Split-Path $PSScriptRoot -Parent
$sizes = 16, 20, 24, 32, 40, 48, 64, 256

function New-Color([string]$hex, [int]$a = 255) {
    $v = [Convert]::ToInt32($hex.TrimStart('#'), 16)
    [Drawing.Color]::FromArgb($a, ($v -shr 16) -band 255, ($v -shr 8) -band 255, $v -band 255)
}

function New-RoundRect([single]$x, [single]$y, [single]$w, [single]$h, [single]$r) {
    $p = New-Object Drawing.Drawing2D.GraphicsPath
    $d = 2 * $r
    $p.AddArc($x, $y, $d, $d, 180, 90)
    $p.AddArc($x + $w - $d, $y, $d, $d, 270, 90)
    $p.AddArc($x + $w - $d, $y + $h - $d, $d, $d, 0, 90)
    $p.AddArc($x, $y + $h - $d, $d, $d, 90, 90)
    $p.CloseFigure()
    $p
}

# Draws one icon image of $s x $s pixels. $pal: hashtable of colours.
function New-IconBitmap([int]$s, $pal) {
    $bmp = New-Object Drawing.Bitmap($s, $s, [Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = 'AntiAlias'
    $g.PixelOffsetMode = 'HighQuality'
    $g.CompositingQuality = 'HighQuality'
    $g.Clear([Drawing.Color]::Transparent)

    # Rounded square. Small sizes use the full pixel grid (a margin wastes precious pixels at 16 px).
    $m = if ($s -le 24) { 0.0 } elseif ($s -le 64) { [single]($s * 0.03) } else { [single]($s * 0.04) }
    $r = [single]($s * 0.23)
    $sq = New-RoundRect $m $m ([single]($s - 2 * $m)) ([single]($s - 2 * $m)) $r
    $gb = New-Object Drawing.Drawing2D.LinearGradientBrush((New-Object Drawing.PointF(-1, -1)), (New-Object Drawing.PointF(($s + 1), ($s + 1))), $pal.Top, $pal.Bottom)
    $g.FillPath($gb, $sq)
    if ($s -ge 32) {
        # subtle top highlight for depth on the larger sizes
        $hl = New-Object Drawing.Drawing2D.LinearGradientBrush((New-Object Drawing.PointF(0, -1)), (New-Object Drawing.PointF(0, ($s + 1))),
            [Drawing.Color]::FromArgb(50, 255, 255, 255), [Drawing.Color]::FromArgb(0, 255, 255, 255))
        $g.FillPath($hl, $sq)
        $hl.Dispose()
    }

    # The mark: two overlapping rounded "windows" - a translucent one behind, a solid one in front,
    # offset diagonally (a glimpse of one view over another). Small sizes are snapped to whole pixels.
    $u = $s / 16.0
    if ($s -le 24) {
        $bx = [math]::Round(3 * $u); $bw = [math]::Round(7 * $u); $fx = [math]::Round(6 * $u)
        $rr = [math]::Max(1.5, 2 * $u)
    } else {
        $bx = $s * 0.215; $bw = $s * 0.41; $fx = $s * 0.375
        $rr = $s * 0.105
    }
    $back = New-RoundRect ([single]$bx) ([single]$bx) ([single]$bw) ([single]$bw) ([single]$rr)
    $front = New-RoundRect ([single]$fx) ([single]$fx) ([single]$bw) ([single]$bw) ([single]$rr)
    $ghost = New-Object Drawing.SolidBrush([Drawing.Color]::FromArgb($pal.GhostA, $pal.Mark))
    $g.FillPath($ghost, $back)
    if ($s -ge 32) {
        # soft shadow of the front window onto the back one
        $sh = New-RoundRect ([single]($fx + $s * 0.012)) ([single]($fx + $s * 0.02)) ([single]$bw) ([single]$bw) ([single]$rr)
        $shb = New-Object Drawing.SolidBrush([Drawing.Color]::FromArgb(40, 20, 10, 60))
        $g.FillPath($shb, $sh)
        $shb.Dispose(); $sh.Dispose()
    }
    $solid = New-Object Drawing.SolidBrush($pal.Mark)
    $g.FillPath($solid, $front)
    if ($s -ge 48) {
        # a hint of the gradient inside the front window: a small accent dot ("lens")
        $dr = $s * 0.07
        $dc = $fx + $bw / 2.0
        $lens = New-Object Drawing.Drawing2D.LinearGradientBrush((New-Object Drawing.PointF(([single]($dc - $dr)), ([single]($dc - $dr)))),
            (New-Object Drawing.PointF(([single]($dc + $dr)), ([single]($dc + $dr)))), $pal.Top, $pal.Bottom)
        $g.FillEllipse($lens, [single]($dc - $dr), [single]($dc - $dr), [single](2 * $dr), [single](2 * $dr))
        $lens.Dispose()
    }
    $ghost.Dispose(); $solid.Dispose(); $back.Dispose(); $front.Dispose(); $gb.Dispose(); $sq.Dispose(); $g.Dispose()
    $bmp
}

# 32-bit DIB icon entry: BITMAPINFOHEADER (height doubled) + bottom-up BGRA + AND mask.
function Get-DibBytes([Drawing.Bitmap]$bmp) {
    $s = $bmp.Width
    $rect = New-Object Drawing.Rectangle(0, 0, $s, $s)
    $data = $bmp.LockBits($rect, 'ReadOnly', [Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $px = New-Object byte[] ($s * $s * 4)
    [Runtime.InteropServices.Marshal]::Copy($data.Scan0, $px, 0, $px.Length)
    $bmp.UnlockBits($data)
    $maskStride = [int]([math]::Ceiling($s / 32.0) * 4)
    $ms = New-Object IO.MemoryStream
    $bw = New-Object IO.BinaryWriter($ms)
    $bw.Write([int32]40); $bw.Write([int32]$s); $bw.Write([int32]($s * 2)); $bw.Write([int16]1); $bw.Write([int16]32)
    $bw.Write([int32]0); $bw.Write([int32]($s * $s * 4 + $maskStride * $s)); $bw.Write([int32]0); $bw.Write([int32]0)
    $bw.Write([int32]0); $bw.Write([int32]0)
    for ($y = $s - 1; $y -ge 0; $y--) { $bw.Write($px, $y * $s * 4, $s * 4) }
    for ($y = $s - 1; $y -ge 0; $y--) {
        $row = New-Object byte[] $maskStride
        for ($x = 0; $x -lt $s; $x++) {
            if ($px[($y * $s + $x) * 4 + 3] -eq 0) { $row[$x -shr 3] = $row[$x -shr 3] -bor (0x80 -shr ($x -band 7)) }
        }
        $bw.Write($row)
    }
    $bw.Flush()
    $ms.ToArray()
}

function Get-PngBytes([Drawing.Bitmap]$bmp) {
    $ms = New-Object IO.MemoryStream
    $bmp.Save($ms, [Drawing.Imaging.ImageFormat]::Png)
    $ms.ToArray()
}

function Write-Ico([string]$path, $pal, [string]$previewPrefix) {
    $images = @()
    foreach ($s in $sizes) {
        $bmp = New-IconBitmap $s $pal
        if ($PreviewDir) { $bmp.Save((Join-Path $PreviewDir "$previewPrefix-$s.png"), [Drawing.Imaging.ImageFormat]::Png) }
        $bytes = if ($s -ge 256) { Get-PngBytes $bmp } else { Get-DibBytes $bmp }
        $images += , @($s, $bytes)
        $bmp.Dispose()
    }
    $fs = [IO.File]::Create($path)
    $bw = New-Object IO.BinaryWriter($fs)
    $bw.Write([int16]0); $bw.Write([int16]1); $bw.Write([int16]$images.Count)
    $offset = 6 + 16 * $images.Count
    foreach ($im in $images) {
        $s = $im[0]; $len = $im[1].Length
        $dim = if ($s -ge 256) { 0 } else { $s }
        $bw.Write([byte]$dim); $bw.Write([byte]$dim); $bw.Write([byte]0); $bw.Write([byte]0)
        $bw.Write([int16]1); $bw.Write([int16]32); $bw.Write([int32]$len); $bw.Write([int32]$offset)
        $offset += $len
    }
    foreach ($im in $images) { $bw.Write([byte[]]$im[1]) }
    $bw.Close()
    Write-Host "wrote $path ($((Get-Item $path).Length) bytes)"
}

# blue (light -> deep); paused = the same in neutral grey
$normal = @{ Top = New-Color '#4FB3FF'; Bottom = New-Color '#1E5EFF'; Mark = New-Color '#FFFFFF'; GhostA = 120 }
$paused = @{ Top = New-Color '#A9AFB8'; Bottom = New-Color '#737A85'; Mark = New-Color '#F4F5F7'; GhostA = 110 }

if ($PreviewDir) { New-Item -ItemType Directory -Force $PreviewDir | Out-Null }
Write-Ico (Join-Path $trayDir 'pluto.ico') $normal 'glimpse'
Write-Ico (Join-Path $trayDir 'pluto-paused.ico') $paused 'paused'

if ($PreviewDir) {
    # contact sheet: every size at 1:1 on light and dark backgrounds, plus 16 px magnified 8x
    $W = 900; $H = 520
    $sheet = New-Object Drawing.Bitmap($W, $H)
    $g = [Drawing.Graphics]::FromImage($sheet)
    $g.Clear([Drawing.Color]::White)
    $g.FillRectangle((New-Object Drawing.SolidBrush((New-Color '#202020'))), 0, 130, $W, 130)
    $g.InterpolationMode = 'NearestNeighbor'
    $row = 0
    foreach ($prefix in 'glimpse', 'paused') {
        $x = 10
        foreach ($s in $sizes) {
            if ($s -ge 256) { continue }
            $img = [Drawing.Image]::FromFile((Join-Path $PreviewDir "$prefix-$s.png"))
            $g.DrawImage($img, $x, 10 + $row * 60, $s, $s)
            $g.DrawImage($img, $x, 140 + $row * 60, $s, $s)
            $img.Dispose()
            $x += $s + 12
        }
        $img16 = [Drawing.Image]::FromFile((Join-Path $PreviewDir "$prefix-16.png"))
        $g.DrawImage($img16, 10 + $row * 140, 270, 128, 128)
        $img16.Dispose()
        $img256 = [Drawing.Image]::FromFile((Join-Path $PreviewDir "$prefix-256.png"))
        $g.InterpolationMode = 'HighQualityBicubic'
        $g.DrawImage($img256, 300 + $row * 250, 270, 240, 240)
        $g.InterpolationMode = 'NearestNeighbor'
        $img256.Dispose()
        $row++
    }
    $g.Dispose()
    $sheetPath = Join-Path $PreviewDir 'sheet.png'
    $sheet.Save($sheetPath, [Drawing.Imaging.ImageFormat]::Png)
    $sheet.Dispose()
    Write-Host "preview sheet: $sheetPath"
}
