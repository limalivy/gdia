Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class U5 {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X,Y; }
  [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk,wScan; public int dwFlags,time; public IntPtr extra; }
  [StructLayout(LayoutKind.Sequential)] public struct KINPUT { public int type; public KEYBDINPUT ki; public int p1,p2; }
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr v);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, int d, IntPtr e);
  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, KINPUT[] i, int size);
  public static void ClickAt(int sx, int sy) {
    SetCursorPos(sx, sy); System.Threading.Thread.Sleep(220);
    mouse_event(0x0002,0,0,0,IntPtr.Zero); System.Threading.Thread.Sleep(110);
    mouse_event(0x0004,0,0,0,IntPtr.Zero);
  }
  public static void Tap(ushort vk) {
    KINPUT[] d = new KINPUT[1]; d[0].type = 1; d[0].ki.wVk = vk;
    KINPUT[] u = new KINPUT[1]; u[0].type = 1; u[0].ki.wVk = vk; u[0].ki.dwFlags = 2;
    SendInput(1, d, Marshal.SizeOf(typeof(KINPUT))); System.Threading.Thread.Sleep(150);
    SendInput(1, u, Marshal.SizeOf(typeof(KINPUT)));
  }
  public static void TypeText(string s) {
    foreach (char c in s) {
      KINPUT[] d = new KINPUT[1]; d[0].type = 1; d[0].ki.wScan = (ushort)c; d[0].ki.dwFlags = 4;
      KINPUT[] u = new KINPUT[1]; u[0].type = 1; u[0].ki.wScan = (ushort)c; u[0].ki.dwFlags = 6;
      SendInput(1, d, Marshal.SizeOf(typeof(KINPUT)));
      System.Threading.Thread.Sleep(30);
      SendInput(1, u, Marshal.SizeOf(typeof(KINPUT)));
      System.Threading.Thread.Sleep(30);
    }
  }
}
'@
function Shot([IntPtr]$hwnd, [string]$name) {
  $r = New-Object U5+RECT
  [void][U5]::GetWindowRect($hwnd, [ref]$r)
  $bmp = New-Object System.Drawing.Bitmap ($r.R-$r.L), ($r.B-$r.T)
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $hdc = $g.GetHdc(); [void][U5]::PrintWindow($hwnd, $hdc, 2); $g.ReleaseHdc($hdc); $g.Dispose()
  $path = "$(Split-Path -Parent $PSScriptRoot)\shots\$name-" + (Get-Date -Format 'HHmmss') + ".png"
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
  return $path
}

# 关键：让本进程 DPI 感知（-4 = PER_MONITOR_AWARE_V2），坐标才是真实像素
[void][U5]::SetProcessDpiAwarenessContext([IntPtr](-4))

$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$h = $p.MainWindowHandle
[void][U5]::SetForegroundWindow($h)
Start-Sleep -Milliseconds 800
$r = New-Object U5+RECT
[void][U5]::GetWindowRect($h, [ref]$r)
$w = $r.R - $r.L; $ht = $r.B - $r.T
"窗口(真实像素): ${w}x${ht} @ $($r.L),$($r.T)"

$co = New-Object U5+POINT
[void][U5]::ClientToScreen($h, [ref]$co)
$cr = New-Object U5+RECT
[void][U5]::GetClientRect($h, [ref]$cr)
$cw = $cr.R - $cr.L; $ch = $cr.B - $cr.T
"客户区: ${cw}x${ch} @ $($co.X),$($co.Y)"
function ClickFrac($fx, $fy) {
  [U5]::ClickAt([int]($co.X + $fx * $cw), [int]($co.Y + $fy * $ch))
}

# 1) 搜索框：截图里位于 (190,124)/963x566 → 比例 (0.197, 0.219)
ClickFrac ([double]187/[double]$cw) ([double]74/[double]$ch)
Start-Sleep -Milliseconds 600
"点击搜索框后: " + (Shot $h "d1-focus")

# 2) 输入 a12
[U5]::TypeText("a12")
Start-Sleep -Milliseconds 900
"输入 a12: " + (Shot $h "d2-a12")

# 3) 追加 " axe"
[U5]::TypeText(" axe")
Start-Sleep -Milliseconds 900
"输入 a12 axe: " + (Shot $h "d3-a12axe")
