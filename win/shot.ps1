# Runs in the interactive session: capture the screen to a PNG.
$ErrorActionPreference = 'Stop'
$out = 'C:\Users\zsfzs\tm_shot.png'
try {
  Add-Type -AssemblyName System.Drawing
  Add-Type -AssemblyName System.Windows.Forms
  $vs = [System.Windows.Forms.SystemInformation]::VirtualScreen
  $bmp = New-Object System.Drawing.Bitmap($vs.Width, $vs.Height)
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $g.CopyFromScreen($vs.X, $vs.Y, 0, 0, $bmp.Size)
  $bmp.Save($out, [System.Drawing.Imaging.ImageFormat]::Png)
  $g.Dispose(); $bmp.Dispose()
  "OK $out $($vs.Width)x$($vs.Height)" | Add-Content 'C:\Users\zsfzs\shot.log' -Encoding UTF8
} catch {
  ("ERR " + $_.Exception.Message) | Add-Content 'C:\Users\zsfzs\shot.log' -Encoding UTF8
}
