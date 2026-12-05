Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class U6 {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X,Y; }
  [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk,wScan; public int dwFlags,time; public IntPtr extra; }
  [StructLayout(LayoutKind.Sequential)] public struct KINPUT { public int type; public KEYBDINPUT ki; public int p1,p2; }
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr v);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, int d, IntPtr e);
  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, KINPUT[] i, int size);
  public static void ClickAt(int sx, int sy) {
    SetCursorPos(sx, sy); System.Threading.Thread.Sleep(220);
    mouse_event(0x0002,0,0,0,IntPtr.Zero); System.Threading.Thread.Sleep(110);
    mouse_event(0x0004,0,0,0,IntPtr.Zero);
  }
  public static void TypeText(string s) {
    foreach (char c in s) {
      KINPUT[] d = new KINPUT[1]; d[0].type = 1; d[0].ki.wScan = (ushort)c; d[0].ki.dwFlags = 4;
      KINPUT[] u = new KINPUT[1]; u[0].type = 1; u[0].ki.wScan = (ushort)c; u[0].ki.dwFlags = 6;
      SendInput(1, d, Marshal.SizeOf(typeof(KINPUT)));
      System.Threading.Thread.Sleep(35);
      SendInput(1, u, Marshal.SizeOf(typeof(KINPUT)));
      System.Threading.Thread.Sleep(35);
    }
  }
}
'@
function Shot([IntPtr]$hwnd, [string]$name) {
  $r = New-Object U6+RECT
  [void][U6]::GetWindowRect($hwnd, [ref]$r)
  $bmp = New-Object System.Drawing.Bitmap ($r.R-$r.L), ($r.B-$r.T)
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $hdc = $g.GetHdc(); [void][U6]::PrintWindow($hwnd, $hdc, 2); $g.ReleaseHdc($hdc); $g.Dispose()
  $path = "$(Split-Path -Parent $PSScriptRoot)\shots\$name-" + (Get-Date -Format 'HHmmss') + ".png"
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
  return $path
}

[void][U6]::SetProcessDpiAwarenessContext([IntPtr](-4))
$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$h = $p.MainWindowHandle
$co = New-Object U6+POINT
[void][U6]::ClientToScreen($h, [ref]$co)
function ClickC($x, $y) { [U6]::ClickAt($co.X + $x, $co.Y + $y) }

# 客户区坐标（由全分辨率截图换算：图像坐标 - (3,48)）
$Y_ROW1 = 73
# 1) 清除条件
ClickC 837 $Y_ROW1
Start-Sleep -Milliseconds 600
"清除后: " + (Shot $h "e1-clear")

# 2) 搜 a12
ClickC 187 $Y_ROW1
Start-Sleep -Milliseconds 400
[U6]::TypeText("a12")
Start-Sleep -Milliseconds 800
"搜 a12: " + (Shot $h "e2-a12")

# 3) 清除，再测等级下限 90
ClickC 837 $Y_ROW1
Start-Sleep -Milliseconds 500
ClickC 387 $Y_ROW1
Start-Sleep -Milliseconds 400
[U6]::TypeText("90")
Start-Sleep -Milliseconds 800
"等级>=90: " + (Shot $h "e3-lv90")
