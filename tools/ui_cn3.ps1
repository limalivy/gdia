Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class UC {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X,Y; }
  [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk,wScan; public int dwFlags,time; public IntPtr extra; }
  [StructLayout(LayoutKind.Sequential)] public struct KINPUT { public int type; public KEYBDINPUT ki; public int p1,p2; }
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr v);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, int d, IntPtr e);
  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, KINPUT[] i, int size);
  [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  public static void Tap(ushort vk) {
    KINPUT[] d = new KINPUT[1]; d[0].type = 1; d[0].ki.wVk = vk;
    KINPUT[] u = new KINPUT[1]; u[0].type = 1; u[0].ki.wVk = vk; u[0].ki.dwFlags = 2;
    SendInput(1, d, Marshal.SizeOf(typeof(KINPUT))); System.Threading.Thread.Sleep(150);
    SendInput(1, u, Marshal.SizeOf(typeof(KINPUT)));
  }
  public static void ClickAt(int sx, int sy) {
    SetCursorPos(sx, sy); System.Threading.Thread.Sleep(200);
    mouse_event(0x0002,0,0,0,IntPtr.Zero); System.Threading.Thread.Sleep(100);
    mouse_event(0x0004,0,0,0,IntPtr.Zero);
  }
  public static void PostBytes(IntPtr h, byte[] bytes) {
    foreach (byte b in bytes) { PostMessage(h, 0x0102, (IntPtr)b, (IntPtr)1); System.Threading.Thread.Sleep(80); }
  }
}
'@
function Shot([IntPtr]$hwnd, [string]$name) {
  $r = New-Object UC+RECT
  [void][UC]::GetWindowRect($hwnd, [ref]$r)
  $bmp = New-Object System.Drawing.Bitmap ($r.R-$r.L), ($r.B-$r.T)
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $hdc = $g.GetHdc(); [void][UC]::PrintWindow($hwnd, $hdc, 2); $g.ReleaseHdc($hdc); $g.Dispose()
  $path = "$(Split-Path -Parent $PSScriptRoot)\shots\$name-" + (Get-Date -Format 'HHmmss') + ".png"
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
  return $path
}

[void][UC]::SetProcessDpiAwarenessContext([IntPtr](-4))
$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$h = $p.MainWindowHandle
[void][UC]::SetForegroundWindow($h)
Start-Sleep -Milliseconds 800

$last = (Get-Content "$env:TEMP\gdia.log" | Select-String '面板意图=' | Select-Object -Last 1).Line
if ($last -notmatch '意图=开') { [UC]::Tap(0x77); Start-Sleep -Seconds 2 }
"面板: " + (Shot $h "w1-panel")

$co = New-Object UC+POINT
[void][UC]::ClientToScreen($h, [ref]$co)
[UC]::ClickAt($co.X + 187, $co.Y + 55)
Start-Sleep -Milliseconds 600
# 天 = CC EC, 神 = C9 F1  （用户日志里抓到的真实 GBK 字节）
[UC]::PostBytes($h, [byte[]](0xCC,0xEC,0xC9,0xF1))
Start-Sleep -Milliseconds 800
"输入 天神 后: " + (Shot $h "w2-tianshen")
