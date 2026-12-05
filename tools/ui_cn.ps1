Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class UX {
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
  // 按 GBK 字节序列投递 WM_IME_CHAR（模拟中文输入法的真实路径）
  public static void PostGbkIme(IntPtr h, byte[] bytes) {
    foreach (byte b in bytes) {
      PostMessage(h, 0x0286, (IntPtr)b, (IntPtr)1);
      System.Threading.Thread.Sleep(70);
    }
  }
}
'@
function Shot([IntPtr]$hwnd, [string]$name) {
  $r = New-Object UX+RECT
  [void][UX]::GetWindowRect($hwnd, [ref]$r)
  $bmp = New-Object System.Drawing.Bitmap ($r.R-$r.L), ($r.B-$r.T)
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $hdc = $g.GetHdc(); [void][UX]::PrintWindow($hwnd, $hdc, 2); $g.ReleaseHdc($hdc); $g.Dispose()
  $path = "$(Split-Path -Parent $PSScriptRoot)\shots\$name-" + (Get-Date -Format 'HHmmss') + ".png"
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
  return $path
}

[void][UX]::SetProcessDpiAwarenessContext([IntPtr](-4))
$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$h = $p.MainWindowHandle
[void][UX]::SetForegroundWindow($h)
Start-Sleep -Milliseconds 800

# 1) 打开面板 → 验证无标题栏 + 全屏
[UX]::Tap(0x77)
Start-Sleep -Seconds 2
"1-面板(应无标题栏): " + (Shot $h "u1-notitle")

# 2) 点搜索框 → 按 GBK 字节输入「物理伤害」
$co = New-Object UX+POINT
[void][UX]::ClientToScreen($h, [ref]$co)
[UX]::ClickAt($co.X + 187, $co.Y + 55)     # 无标题栏后整体上移约 18px
Start-Sleep -Milliseconds 600
$gbk = [byte[]](0xCE,0xEF, 0xC0,0xED, 0xC9,0xCB, 0xBA,0xAA)   # 物 理 伤 害 (GBK)
[UX]::PostGbkIme($h, $gbk)
Start-Sleep -Milliseconds 900
"2-输入 物理伤害: " + (Shot $h "u2-cn")
