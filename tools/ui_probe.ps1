Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class U4 {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk,wScan; public int dwFlags,time; public IntPtr extra; }
  [StructLayout(LayoutKind.Sequential)] public struct KINPUT { public int type; public KEYBDINPUT ki; public int p1,p2; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, int d, IntPtr e);
  [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, KINPUT[] i, int size);
  public static void ClickWin(IntPtr h, int wx, int wy) {
    RECT r; GetWindowRect(h, out r);
    SetCursorPos(r.L + wx, r.T + wy); System.Threading.Thread.Sleep(220);
    mouse_event(0x0002,0,0,0,IntPtr.Zero); System.Threading.Thread.Sleep(110);
    mouse_event(0x0004,0,0,0,IntPtr.Zero);
  }
  public static void Tap(ushort vk) {
    KINPUT[] d = new KINPUT[1]; d[0].type = 1; d[0].ki.wVk = vk;
    KINPUT[] u = new KINPUT[1]; u[0].type = 1; u[0].ki.wVk = vk; u[0].ki.dwFlags = 2;
    SendInput(1, d, Marshal.SizeOf(typeof(KINPUT))); System.Threading.Thread.Sleep(150);
    SendInput(1, u, Marshal.SizeOf(typeof(KINPUT)));
  }
}
'@
function Shot([IntPtr]$hwnd, [string]$name) {
  $r = New-Object U4+RECT
  [void][U4]::GetWindowRect($hwnd, [ref]$r)
  $bmp = New-Object System.Drawing.Bitmap ($r.R-$r.L), ($r.B-$r.T)
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $hdc = $g.GetHdc(); [void][U4]::PrintWindow($hwnd, $hdc, 2); $g.ReleaseHdc($hdc); $g.Dispose()
  $path = "$(Split-Path -Parent $PSScriptRoot)\shots\$name-" + (Get-Date -Format 'HHmmss') + ".png"
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
  return $path
}

$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$h = $p.MainWindowHandle
[void][U4]::SetForegroundWindow($h)
Start-Sleep -Milliseconds 600
"1) 按 F8 开面板"
[U4]::Tap(0x77)
Start-Sleep -Seconds 2
"2) 点击搜索框 (190,124)"
[U4]::ClickWin($h, 190, 124)
Start-Sleep -Milliseconds 700
"3) PostMessage WM_CHAR 'a','1','2'"
foreach ($c in 'a','1','2') {
  [void][U4]::PostMessage($h, 0x0102, [IntPtr][int][char]$c, [IntPtr]1)
  Start-Sleep -Milliseconds 150
}
Start-Sleep -Milliseconds 700
"4) 截图: " + (Shot $h "probe")
