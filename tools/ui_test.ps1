Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class Ui {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X,Y; }
  [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk,wScan; public int dwFlags,time; public IntPtr extra; }
  [StructLayout(LayoutKind.Sequential)] public struct KINPUT { public int type; public KEYBDINPUT ki; public int p1,p2; }
  [StructLayout(LayoutKind.Sequential)] public struct MINPUT { public int dx,dy,mouseData,dwFlags,time; public IntPtr extra; }
  [StructLayout(LayoutKind.Sequential)] public struct MINPUT_IN { public int type; public MINPUT mi; public int p1,p2; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, int d, IntPtr e);
  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, KINPUT[] i, int size);
  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, MINPUT_IN[] i, int size);

  public static void Click(int sx, int sy) {
    SetCursorPos(sx, sy); System.Threading.Thread.Sleep(180);
    mouse_event(0x0002,0,0,0,IntPtr.Zero); System.Threading.Thread.Sleep(90);
    mouse_event(0x0004,0,0,0,IntPtr.Zero);
  }
  public static void TypeText(string s) {
    foreach (char c in s) {
      KINPUT[] d = new KINPUT[1]; d[0].type = 1; d[0].ki.wVk = 0; d[0].ki.wScan = (ushort)c; d[0].ki.dwFlags = 4;
      KINPUT[] u = new KINPUT[1]; u[0].type = 1; u[0].ki.wVk = 0; u[0].ki.wScan = (ushort)c; u[0].ki.dwFlags = 4 | 2;
      SendInput(1, d, Marshal.SizeOf(typeof(KINPUT)));
      System.Threading.Thread.Sleep(25);
      SendInput(1, u, Marshal.SizeOf(typeof(KINPUT)));
      System.Threading.Thread.Sleep(25);
    }
  }
}
'@
function Shot([IntPtr]$hwnd, [string]$name) {
  $r = New-Object Ui+RECT
  [void][Ui]::GetWindowRect($hwnd, [ref]$r)
  $bmp = New-Object System.Drawing.Bitmap ($r.R-$r.L), ($r.B-$r.T)
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $hdc = $g.GetHdc(); [void][Ui]::PrintWindow($hwnd, $hdc, 2); $g.ReleaseHdc($hdc); $g.Dispose()
  $path = "$(Split-Path -Parent $PSScriptRoot)\shots\$name-" + (Get-Date -Format 'HHmmss') + ".png"
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
  return $path
}

$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$hwnd = $p.MainWindowHandle
[void][Ui]::SetForegroundWindow($hwnd)
Start-Sleep -Milliseconds 500
$o = New-Object Ui+POINT
[void][Ui]::ClientToScreen($hwnd, [ref]$o)
"客户区原点: $($o.X),$($o.Y)"

# F8 打开面板
Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices;
public static class KF8 {
  [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk,wScan; public int dwFlags,time; public IntPtr extra; }
  [StructLayout(LayoutKind.Sequential)] public struct KINPUT { public int type; public KEYBDINPUT ki; public int p1,p2; }
  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, KINPUT[] i, int size);
  public static void Tap(ushort vk) {
    KINPUT[] d = new KINPUT[1]; d[0].type = 1; d[0].ki.wVk = vk;
    KINPUT[] u = new KINPUT[1]; u[0].type = 1; u[0].ki.wVk = vk; u[0].ki.dwFlags = 2;
    SendInput(1, d, Marshal.SizeOf(typeof(KINPUT))); System.Threading.Thread.Sleep(150);
    SendInput(1, u, Marshal.SizeOf(typeof(KINPUT)));
  }
}
'@
[KF8]::Tap(0x77)
Start-Sleep -Seconds 2
Shot $hwnd "ui-open" | ForEach-Object { "截图: $_" }

# 点搜索框并输入 "a12"
[Ui]::Click($o.X + 150, $o.Y + 124)
Start-Sleep -Milliseconds 400
[Ui]::TypeText("a12")
Start-Sleep -Milliseconds 700
Shot $hwnd "ui-search-a12" | ForEach-Object { "截图: $_" }

# 追加 " axe"
[Ui]::TypeText(" axe")
Start-Sleep -Milliseconds 700
Shot $hwnd "ui-search-a12axe" | ForEach-Object { "截图: $_" }
