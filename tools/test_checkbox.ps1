Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class CB {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr v);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, int d, IntPtr e);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  public static void Click(int sx, int sy) {
    SetCursorPos(sx, sy); System.Threading.Thread.Sleep(220);
    mouse_event(0x0002,0,0,0,IntPtr.Zero); System.Threading.Thread.Sleep(110);
    mouse_event(0x0004,0,0,0,IntPtr.Zero);
  }
}
'@
[void][CB]::SetProcessDpiAwarenessContext([IntPtr](-4))
$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$h = $p.MainWindowHandle
[void][CB]::SetForegroundWindow($h)
Start-Sleep -Milliseconds 500
$r = New-Object CB+RECT
[void][CB]::GetWindowRect($h, [ref]$r)
$w = $r.R - $r.L; $ht = $r.B - $r.T
"窗口 ${w}x${ht}"

function ClickImg($ix, $iy) {   # 按 1926x1131 截图坐标点击
  [CB]::Click([int]($r.L + $ix/1926.0*$w), [int]($r.T + $iy/1131.0*$ht))
}
function Shot($name) {
  $bmp = New-Object System.Drawing.Bitmap $w, $ht
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $hdc = $g.GetHdc(); [void][CB]::PrintWindow($h, $hdc, 2); $g.ReleaseHdc($hdc); $g.Dispose()
  $path = "$(Split-Path -Parent $PSScriptRoot)\shots\$name-" + (Get-Date -Format 'HHmmss') + ".png"
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
  return $path
}

"1) 勾选左栏「固定」"
ClickImg 461 196
Start-Sleep -Milliseconds 800
"  " + (Shot "cb1-checked")

"2) 点列表第 2 行（应变成两栏：左固定、右跟随）"
ClickImg 150 228
Start-Sleep -Milliseconds 800
"  " + (Shot "cb2-twopane")

"3) 勾选右栏「固定」（应顶掉左栏，只留一个固定）"
ClickImg 1204 196
Start-Sleep -Milliseconds 800
"  " + (Shot "cb3-repin")
