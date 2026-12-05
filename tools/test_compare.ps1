Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class Cmp2 {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X,Y; }
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr v);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, int d, IntPtr e);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  public static void Click(int sx, int sy) {
    SetCursorPos(sx, sy); System.Threading.Thread.Sleep(200);
    mouse_event(0x0002,0,0,0,IntPtr.Zero); System.Threading.Thread.Sleep(100);
    mouse_event(0x0004,0,0,0,IntPtr.Zero);
  }
}
'@
function Shot([IntPtr]$hwnd, [string]$name) {
  $r = New-Object Cmp2+RECT
  [void][Cmp2]::GetWindowRect($hwnd, [ref]$r)
  $bmp = New-Object System.Drawing.Bitmap ($r.R-$r.L), ($r.B-$r.T)
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $hdc = $g.GetHdc(); [void][Cmp2]::PrintWindow($hwnd, $hdc, 2); $g.ReleaseHdc($hdc); $g.Dispose()
  $path = "$(Split-Path -Parent $PSScriptRoot)\shots\$name-" + (Get-Date -Format 'HHmmss') + ".png"
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
  return $path
}

[void][Cmp2]::SetProcessDpiAwarenessContext([IntPtr](-4))
$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$h = $p.MainWindowHandle
[void][Cmp2]::SetForegroundWindow($h)
Start-Sleep -Milliseconds 600
$r = New-Object Cmp2+RECT
[void][Cmp2]::GetWindowRect($h, [ref]$r)
$w = $r.R - $r.L; $ht = $r.B - $r.T
"窗口(真实像素): ${w}x${ht}"

# 截图坐标 (501,197) 对应上一次 963x566 的截图 → 按比例换算
function ClickFrac($fx, $fy) {
  [Cmp2]::Click([int]($r.L + $fx * $w), [int]($r.T + $fy * $ht))
}
$fx = 500.0 / 1926.0
$fy = 197.0 / 1131.0
"点击「固定」按钮 (fx=$([math]::Round($fx,3)) fy=$([math]::Round($fy,3)))"
ClickFrac $fx $fy
Start-Sleep -Seconds 1
"固定后截图: " + (Shot $h "cmp2-pinned")

# 再点列表第二项，验证只有未固定栏切换
"点击列表第二行"
ClickFrac (120.0/1926.0) (247.0/1131.0)
Start-Sleep -Seconds 1
"切换后截图: " + (Shot $h "cmp3-switched")
