Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class Fg {
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern IntPtr GetWindowThreadProcessId(IntPtr h, IntPtr pid);
  [DllImport("user32.dll")] public static extern bool AttachThreadInput(IntPtr a, IntPtr b, bool f);
  [DllImport("kernel32.dll")] public static extern IntPtr GetCurrentThreadId();
}
'@
$h = (Get-Process 'Grim Dawn' | Select-Object -First 1).MainWindowHandle
[void][Fg]::ShowWindow($h, 9)
$fgThread = [Fg]::GetWindowThreadProcessId([Fg]::GetForegroundWindow(), [IntPtr]::Zero)
[void][Fg]::AttachThreadInput([Fg]::GetCurrentThreadId(), $fgThread, $true)
$ok = [Fg]::SetForegroundWindow($h)
[void][Fg]::AttachThreadInput([Fg]::GetCurrentThreadId(), $fgThread, $false)
"SetForegroundWindow=$ok foreground=" + [Fg]::GetForegroundWindow() + " game=$h"
