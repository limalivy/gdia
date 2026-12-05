Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class IX {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk,wScan; public int dwFlags,time; public IntPtr extra; }
  [StructLayout(LayoutKind.Sequential)] public struct KINPUT { public int type; public KEYBDINPUT ki; public int p1,p2; }
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr v);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, int d, IntPtr e);
  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, KINPUT[] i, int size);
  [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  public static void Click(int sx, int sy) {
    SetCursorPos(sx, sy); System.Threading.Thread.Sleep(200);
    mouse_event(0x0002,0,0,0,IntPtr.Zero); System.Threading.Thread.Sleep(110);
    mouse_event(0x0004,0,0,0,IntPtr.Zero);
  }
  static void Key(ushort vk, bool up) {
    KINPUT[] a = new KINPUT[1]; a[0].type = 1; a[0].ki.wVk = vk; if (up) a[0].ki.dwFlags = 2;
    SendInput(1, a, Marshal.SizeOf(typeof(KINPUT)));
  }
  public static void CtrlA() {
    Key(0x11,false); System.Threading.Thread.Sleep(40);
    Key(0x41,false); System.Threading.Thread.Sleep(60);
    Key(0x41,true);  System.Threading.Thread.Sleep(40);
    Key(0x11,true);  System.Threading.Thread.Sleep(60);
  }
  public static void TypeAscii(string s) {
    foreach (char c in s) {
      KINPUT[] d = new KINPUT[1]; d[0].type = 1; d[0].ki.wScan = (ushort)c; d[0].ki.dwFlags = 4;
      KINPUT[] u = new KINPUT[1]; u[0].type = 1; u[0].ki.wScan = (ushort)c; u[0].ki.dwFlags = 6;
      SendInput(1, d, Marshal.SizeOf(typeof(KINPUT))); System.Threading.Thread.Sleep(30);
      SendInput(1, u, Marshal.SizeOf(typeof(KINPUT))); System.Threading.Thread.Sleep(30);
    }
  }
  public static void PostChars(IntPtr h, string s) {
    foreach (char c in s) { PostMessage(h, 0x0102, (IntPtr)(int)c, (IntPtr)1); System.Threading.Thread.Sleep(70); }
  }
}
'@
[void][IX]::SetProcessDpiAwarenessContext([IntPtr](-4))
$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$h = $p.MainWindowHandle
$r = New-Object IX+RECT
[void][IX]::GetWindowRect($h, [ref]$r)
$w = $r.R - $r.L; $ht = $r.B - $r.T
function ClickImg($ix,$iy){ [IX]::Click([int]($r.L + $ix/1926.0*$w), [int]($r.T + $iy/1131.0*$ht)) }
function Shot($name) {
  $bmp = New-Object System.Drawing.Bitmap $w, $ht
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $hdc = $g.GetHdc(); [void][IX]::PrintWindow($h, $hdc, 2); $g.ReleaseHdc($hdc); $g.Dispose()
  $path = "$(Split-Path -Parent $PSScriptRoot)\shots\$name-" + (Get-Date -Format 'HHmmss') + ".png"
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
  return $path
}

"1) 属性含 = 物理伤害"
ClickImg 155 149
Start-Sleep -Milliseconds 400
[IX]::PostChars($h, [string][char]0x7269 + [string][char]0x7406 + [string][char]0x4F24 + [string][char]0x5BB3)
Start-Sleep -Milliseconds 700
"   " + (Shot "ix1-key")

"2) 数值 100 ~ 200（期望：196-599 与 69-113 都相交 → 2/3）"
ClickImg 350 149
Start-Sleep -Milliseconds 300
[IX]::CtrlA()
Start-Sleep -Milliseconds 200
[IX]::TypeAscii("100")
Start-Sleep -Milliseconds 400
ClickImg 475 149
Start-Sleep -Milliseconds 300
[IX]::CtrlA()
Start-Sleep -Milliseconds 200
[IX]::TypeAscii("200")
Start-Sleep -Milliseconds 800
"   " + (Shot "ix2-intersect")
