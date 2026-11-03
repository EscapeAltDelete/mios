param([Parameter(Mandatory)][string]$OutputDirectory)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
$sizes = @(16, 24, 32, 48, 64, 256)
$images = @()
foreach ($size in $sizes) {
    $bitmap = [System.Drawing.Bitmap]::new($size, $size, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $graphics = [System.Drawing.Graphics]::FromImage($bitmap)
    $graphics.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $graphics.ScaleTransform($size / 64.0, $size / 64.0)
    $path = [System.Drawing.Drawing2D.GraphicsPath]::new()
    $path.AddArc(2, 2, 20, 20, 180, 90)
    $path.AddArc(42, 2, 20, 20, 270, 90)
    $path.AddArc(42, 42, 20, 20, 0, 90)
    $path.AddArc(2, 42, 20, 20, 90, 90)
    $path.CloseFigure()
    $blue = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::FromArgb(0, 105, 195))
    $pen = [System.Drawing.Pen]::new([System.Drawing.Color]::White, 3)
    $graphics.FillPath($blue, $path)
    $graphics.DrawRectangle($pen, 10, 21, 32, 24)
    $graphics.DrawLine($pen, 26, 45, 26, 51)
    $graphics.DrawLine($pen, 17, 51, 35, 51)
    $graphics.FillRectangle($blue, 35, 10, 18, 32)
    $graphics.DrawRectangle($pen, 35, 10, 18, 32)
    $graphics.DrawLine($pen, 41, 37, 47, 37)
    $memory = [System.IO.MemoryStream]::new()
    $bitmap.Save($memory, [System.Drawing.Imaging.ImageFormat]::Png)
    $images += ,$memory.ToArray()
    $memory.Dispose(); $pen.Dispose(); $blue.Dispose(); $path.Dispose(); $graphics.Dispose(); $bitmap.Dispose()
}
$file = [System.IO.File]::Create((Join-Path $OutputDirectory 'mios.ico'))
$writer = [System.IO.BinaryWriter]::new($file)
try {
    $writer.Write([uint16]0); $writer.Write([uint16]1); $writer.Write([uint16]$sizes.Count)
    $offset = 6 + 16 * $sizes.Count
    for ($i = 0; $i -lt $sizes.Count; $i++) {
        $dimension = if ($sizes[$i] -eq 256) { 0 } else { $sizes[$i] }
        $writer.Write([byte]$dimension); $writer.Write([byte]$dimension)
        $writer.Write([byte]0); $writer.Write([byte]0)
        $writer.Write([uint16]1); $writer.Write([uint16]32)
        $writer.Write([uint32]$images[$i].Length); $writer.Write([uint32]$offset)
        $offset += $images[$i].Length
    }
    foreach ($bytes in $images) { $writer.Write([byte[]]$bytes) }
} finally { $writer.Dispose(); $file.Dispose() }
