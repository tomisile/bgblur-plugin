# imgconv.ps1 - convert between PNG/JPG and PPM (P6) for the test tools, optionally resizing.
#   imgconv.ps1 -In a.png -Out a.ppm [-Width 2160 -Height 3840]
#   imgconv.ps1 -In a.ppm -Out a.png
param([string]$In, [string]$Out, [int]$Width = 0, [int]$Height = 0)
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

function Read-Ppm([string]$path) {
    $bytes = [IO.File]::ReadAllBytes($path)
    $pos = 0; $fields = @()
    while ($fields.Count -lt 4) {
        while ([char]::IsWhiteSpace([char]$bytes[$pos])) { $pos++ }
        $start = $pos
        while (-not [char]::IsWhiteSpace([char]$bytes[$pos])) { $pos++ }
        $fields += [Text.Encoding]::ASCII.GetString($bytes, $start, $pos - $start)
    }
    $pos++
    $w = [int]$fields[1]; $h = [int]$fields[2]
    $bmp = New-Object Drawing.Bitmap $w, $h, ([Drawing.Imaging.PixelFormat]::Format24bppRgb)
    $data = $bmp.LockBits((New-Object Drawing.Rectangle 0, 0, $w, $h), [Drawing.Imaging.ImageLockMode]::WriteOnly, $bmp.PixelFormat)
    $row = New-Object byte[] ($w * 3)
    for ($y = 0; $y -lt $h; $y++) {
        for ($x = 0; $x -lt $w; $x++) {
            $i = $pos + ($y * $w + $x) * 3
            $row[$x * 3] = $bytes[$i + 2]; $row[$x * 3 + 1] = $bytes[$i + 1]; $row[$x * 3 + 2] = $bytes[$i]
        }
        [Runtime.InteropServices.Marshal]::Copy($row, 0, [IntPtr]($data.Scan0.ToInt64() + $y * $data.Stride), $w * 3)
    }
    $bmp.UnlockBits($data)
    return $bmp
}

if ($In -like "*.ppm") { $img = Read-Ppm $In } else { $img = [Drawing.Bitmap]::FromFile($In) }
if ($Width -gt 0) {
    $r = New-Object Drawing.Bitmap $Width, $Height, ([Drawing.Imaging.PixelFormat]::Format24bppRgb)
    $g = [Drawing.Graphics]::FromImage($r)
    $g.InterpolationMode = [Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g.DrawImage($img, 0, 0, $Width, $Height); $g.Dispose(); $img = $r
}
if ($Out -like "*.ppm") {
    $w = $img.Width; $h = $img.Height
    $bmp = New-Object Drawing.Bitmap $w, $h, ([Drawing.Imaging.PixelFormat]::Format24bppRgb)
    $g = [Drawing.Graphics]::FromImage($bmp); $g.DrawImage($img, 0, 0, $w, $h); $g.Dispose()
    $data = $bmp.LockBits((New-Object Drawing.Rectangle 0, 0, $w, $h), [Drawing.Imaging.ImageLockMode]::ReadOnly, $bmp.PixelFormat)
    $header = [Text.Encoding]::ASCII.GetBytes("P6 $w $h 255`n")
    $outBytes = New-Object byte[] ($header.Length + $w * $h * 3)
    [Array]::Copy($header, $outBytes, $header.Length)
    $row = New-Object byte[] ($data.Stride)
    for ($y = 0; $y -lt $h; $y++) {
        [Runtime.InteropServices.Marshal]::Copy([IntPtr]($data.Scan0.ToInt64() + $y * $data.Stride), $row, 0, $data.Stride)
        for ($x = 0; $x -lt $w; $x++) {
            $o = $header.Length + ($y * $w + $x) * 3
            $outBytes[$o] = $row[$x * 3 + 2]; $outBytes[$o + 1] = $row[$x * 3 + 1]; $outBytes[$o + 2] = $row[$x * 3]
        }
    }
    $bmp.UnlockBits($data)
    [IO.File]::WriteAllBytes($Out, $outBytes)
} else {
    $img.Save($Out, [Drawing.Imaging.ImageFormat]::Png)
}
