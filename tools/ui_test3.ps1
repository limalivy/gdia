Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class U3 {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk,wScan; public int dwFlags,time; public IntPtr extra; }
  [StructLayout(LayoutKind.Sequential)] public struct KINPUT { public int type; public KEYBDINPUT ki; public int p1,p2; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, int d, IntPtr e);
  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, KINPUT[] i, int size);
  public static void ClickWin(IntPtr h, int wx, int wy) {
    RECT r; GetWindowRect(h, out r);
    SetCursorPos(r.L + wx, r.T + wy); System.Threading.Thread.Sleep(220);
    mouse_event(0x0002,0,0,0,IntPtr.Zero); System.Threading.Thread.Sleep(110);
    mouse_event(0x0004,0,0,0,IntPtr.Zero);
  }
  public static void TypeText(string s) {
    foreach (char c in s) {
      KINPUT[] d = new KINPUT[1]; d[0].type = 1; d[0].ki.wScan = (ushort)c; d[0].ki.dwFlags = 4;
      KINPUT[] u = new KINPUT[1]; u[0].type = 1; u[0].ki.wScan = (ushort)c; u[0].ki.dwFlags = 6;
      SendInput(1, d, Marshal.SizeOf(typeof(KINPUT)));
      System.Threading.Thread.Sleep(25);
      SendInput(1, u, Marshal.SizeOf(typeof(KINPUT)));
      System.Threading.Thread.Sleep(25);
    }
  }
}
'@
function Shot([IntPtr]$hwnd, [string]$name) {
  $r = New-Object U3+RECT
  [void][U3]::GetWindowRect($hwnd, [ref]$r)
  $bmp = New-Object System.Drawing.Bitmap ($r.R-$r.L), ($r.B-$r.T)
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $hdc = $g.GetHdc(); [void][U3]::PrintWindow($hwnd, $hdc, 2); $g.ReleaseHdc($hdc); $g.Dispose()
  $path = "$(Split-Path -Parent $PSScriptRoot)\shots\$name-" + (Get-Date -Format 'HHmmss') + ".png"
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
  return $path
}

$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$hwnd = $p.MainWindowHandle
[void][U3]::SetForegroundWindow($hwnd)
Start-Sleep -Milliseconds 500

# 搜索框：窗口坐标 (190,124)
[U3]::ClickWin($hwnd, 190, 124)
Start-Sleep -Milliseconds 500
"点击搜索框后: " + (Shot $hwnd "t1-click")

[U3]::TypeText("a12")
Start-Sleep -Milliseconds 800
"输入 a12: " + (Shot $hwnd "t2-a12")

[U3]::TypeText(" axe")
Start-Sleep -Milliseconds 800
"再输入  axe: " + (Shot $hwnd "t3-a12axe")
