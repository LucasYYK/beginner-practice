Add-Type -AssemblyName System.Drawing

$dir = 'C:\Users\lenovo\Doubao\chats\2026-12-12\new-chat-6\cpp-practice'
$src = Join-Path $dir 'icon_source.png'
$ico = Join-Path $dir 'app.ico'

$bmp = [System.Drawing.Bitmap]::FromFile($src)

# 1) 自动找内容边界（去掉四周白边）
$minX = $bmp.Width; $minY = $bmp.Height; $maxX = -1; $maxY = -1
for ($y = 0; $y -lt $bmp.Height; $y += 2) {
    for ($x = 0; $x -lt $bmp.Width; $x += 2) {
        $c = $bmp.GetPixel($x, $y)
        if (($c.R + $c.G + $c.B) -lt 600) {
            if ($x -lt $minX) { $minX = $x }
            if ($x -gt $maxX) { $maxX = $x }
            if ($y -lt $minY) { $minY = $y }
            if ($y -gt $maxY) { $maxY = $y }
        }
    }
}
if ($maxX -lt 0) { $minX = 0; $minY = 0; $maxX = $bmp.Width - 1; $maxY = $bmp.Height - 1 }
$w = $maxX - $minX + 1
$h = $maxY - $minY + 1
$side = [Math]::Max($w, $h)
$cx = $minX + [int]($w / 2)
$cy = $minY + [int]($h / 2)
$left = [Math]::Max(0, $cx - [int]($side / 2))
$top = [Math]::Max(0, $cy - [int]($side / 2))
if ($left + $side -gt $bmp.Width) { $side = $bmp.Width - $left }
if ($top + $side -gt $bmp.Height) { $side = $bmp.Height - $top }
Write-Output "crop=$left,$top,${side}x$side"

# 2) 各尺寸 PNG 负载
$sizes = @(16, 24, 32, 48, 64, 128, 256)
$payloads = @()
foreach ($s in $sizes) {
    $b = New-Object System.Drawing.Bitmap($s, $s, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($b)
    $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
    $g.Clear([System.Drawing.Color]::Transparent)
    $dest = New-Object System.Drawing.Rectangle(0, 0, $s, $s)
    $srcRect = New-Object System.Drawing.Rectangle($left, $top, $side, $side)
    $g.DrawImage($bmp, $dest, $srcRect, [System.Drawing.GraphicsUnit]::Pixel)
    $g.Dispose()
    $ms = New-Object System.IO.MemoryStream
    $b.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    $payloads += , $ms.ToArray()
    $b.Dispose()
    $ms.Dispose()
}
$bmp.Dispose()

# 3) 组装 ICO（Vista+ 支持内嵌 PNG）
$mem = [System.IO.MemoryStream]::new()
$bw = [System.IO.BinaryWriter]::new($mem)
$bw.Write([UInt16]0)          # reserved
$bw.Write([UInt16]1)          # type = icon
$bw.Write([UInt16]$sizes.Count)
$offset = 6 + 16 * $sizes.Count
for ($i = 0; $i -lt $sizes.Count; $i++) {
    $s = $sizes[$i]
    $bw.Write([Byte]$(if ($s -ge 256) { 0 } else { $s }))   # width
    $bw.Write([Byte]$(if ($s -ge 256) { 0 } else { $s }))   # height
    $bw.Write([Byte]0)         # palette
    $bw.Write([Byte]0)         # reserved
    $bw.Write([UInt16]1)       # planes
    $bw.Write([UInt16]32)      # bpp
    $bw.Write([UInt32]$payloads[$i].Length)
    $bw.Write([UInt32]$offset)
    $offset += $payloads[$i].Length
}
foreach ($p in $payloads) { $bw.Write($p) }
$bw.Flush()
$bytes = $mem.ToArray()
$bw.Dispose()
$mem.Dispose()
[System.IO.File]::WriteAllBytes($ico, $bytes)

Write-Output ("ICO=" + (Get-Item $ico).Length + " bytes")
