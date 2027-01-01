"""P2 离线工具回归。只使用临时目录、合成样本和模拟消息。"""
import os
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

ROOT = Path(__file__).resolve().parents[1]


class Tools(unittest.TestCase):
    def test_legacy_tools(self):
        with TemporaryDirectory() as temp:
            root = Path(temp)
            src = root / "source"
            items = src / "items"
            items.mkdir(parents=True)
            record = b"GDIA" + struct.pack("<III", 2, 1, 42) + bytes(72)
            base = b"records/test/item.dbr"
            record += struct.pack("<H", len(base)) + base + bytes(18)
            (items / "one.gdi").write_bytes(record)
            (src / "items.gsv").write_bytes(b"GSV2-sentinel")
            (src / "items.wal").write_bytes(b"WAL-sentinel")
            env = dict(os.environ, TEMP=temp, TMP=temp, TMPDIR=temp, LOCALAPPDATA=temp)

            def run(name, *args, good=False):
                old = {p: p.read_bytes() for p in src.rglob("*") if p.is_file()}
                result = subprocess.run(
                    [sys.executable, "-B", "-X", "utf8", ROOT / "tools" / name, "--store", src, *args],
                    capture_output=True, env=env, timeout=20)
                self.assertEqual(result.returncode == 0, good, result.stdout + result.stderr)
                self.assertEqual(old, {p: p.read_bytes() for p in src.rglob("*") if p.is_file()})

            bad = items / "bad.gdi"
            bad.write_bytes(record[:-1])
            run("migrate_gdi.py")
            run("stress_make.py", "4")
            bad.write_bytes(record)
            run("migrate_gdi.py", "--dry-run")
            bad.unlink()
            run("migrate_gdi.py", "--force")
            self.assertEqual(list(root.iterdir()), [src])
            run("migrate_gdi.py", "--game-dir", root / "absent", good=True)
            run("stress_make.py", "4", good=True)
            self.assertEqual(len(list(root.glob("gdib-stress-*/items/*.gdi"))), 4)
            result, = root.glob("gdib-migration-*/result")
            self.assertEqual((result / "items.gsv").stat().st_size, 64 + 2048)
            self.assertTrue((result / "items.desc.db").is_file())

    def test_powershell(self):
        # 提取实际脚本函数和等待分支，只执行替身，不启动游戏、载入 DLL 或发送真实按键。
        script = r"""
$ErrorActionPreference = 'Stop'
foreach ($path in 'tools/e2e_smoke.ps1','run.ps1') {
    $errors = $null
    $ast = [System.Management.Automation.Language.Parser]::ParseFile(
        (Resolve-Path -LiteralPath $path).Path, [ref]$null, [ref]$errors)
    if ($errors) { throw $errors[0] }
    if ($path -like 'tools/*') {
        foreach ($fn in $ast.FindAll({param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst]}, $true)) {
            . ([scriptblock]::Create($fn.Extent.Text))
        }
    }
}
$proc = [pscustomobject]@{Id=123; HasExited=$false; StartTime=[datetime]::Now.AddMinutes(-1); MainWindowHandle=42}
$proc | Add-Member -MemberType ScriptMethod -Name Refresh -Value {}
class E2E { static [int] GetForegroundWindow() { return 88 } }
$log = Join-Path $env:TEMP 'session.log'
Set-Content -LiteralPath $log -Value '=== GDIB 载入 pid=456 === 世界已加载 → 面板'
if (ReadLog) { throw '错误会话' }
Set-Content -LiteralPath $log -Value '=== GDIB 载入 pid=123 === 世界已加载 → 面板 世界已退出 → 面板'
if (Test-WorldLoaded (ReadLog)) { throw '已退出世界' }
Add-Content -LiteralPath $log -Value '世界已加载 → 面板'
if (-not (Test-WorldLoaded (ReadLog))) { throw '未进入世界' }
try { SendKey 119; throw '未拒绝失焦' } catch { if ($_ -notmatch '不在前台') { throw } }
function SendKey([byte]$Key) { Add-Content -LiteralPath $log -Value '快速响应' }
if (-not (Invoke-CheckedKey 119 '快速响应' 1)) { throw '漏报即时反馈' }

$source = Get-Content -Raw -LiteralPath 'run.ps1'
$start = $source.IndexOf('uint wait = ')
$stop = $source.IndexOf("`n    }", $start)
$block = $source.Substring($start, $stop - $start)
Add-Type -TypeDefinition (@'
using System;
public static class WaitTest {
    public static bool freed;
    static uint status;
    static bool readable;
    static uint WaitForSingleObject(int t, int ms) { return status; }
    static bool GetExitCodeThread(int t, out IntPtr result) { result = new IntPtr(1); return readable; }
    static void VirtualFreeEx(int p, int arg, UIntPtr z, int f) { freed = true; }
    static void CloseHandle(int h) {}
    public static string Run(uint code, bool read) {
        status = code; readable = read; freed = false;
        int thread = 0, proc = 0, remote = 0;
'@ + $block + '} }')
if ([WaitTest]::Run(258, $true) -notmatch '超时' -or [WaitTest]::freed) { throw '超时' }
if ([WaitTest]::Run(1, $true) -notmatch '失败' -or [WaitTest]::freed) { throw '等待失败' }
if ([WaitTest]::Run(0, $false) -notmatch '无法读取' -or -not [WaitTest]::freed) { throw '读取失败' }
if ([WaitTest]::Run(0, $true) -ne '等待初始化' -or -not [WaitTest]::freed) { throw '延迟初始化' }
"""
        with TemporaryDirectory() as temp:
            path = Path(temp) / "test.ps1"
            path.write_text(script, encoding="utf-8")
            subprocess.run(["pwsh", "-NoProfile", "-File", path], cwd=ROOT,
                           env=dict(os.environ, TEMP=temp, TMP=temp), check=True, timeout=30)

    def test_smoke_log_contract(self):
        # 校验 tools/e2e_smoke.ps1 的 F8 / ESC 匹配正则与 src/ui/present.cpp 生产日志格式一致
        smoke_text = (ROOT / "tools" / "e2e_smoke.ps1").read_text(encoding="utf-8")
        present_text = (ROOT / "src" / "ui" / "present.cpp").read_text(encoding="utf-8")

        import re
        f8_pat = re.search(r"Invoke-CheckedKey\s+0x77\s+'([^']+)'", smoke_text)
        esc_pat = re.search(r"Invoke-CheckedKey\s+0x1B\s+'([^']+)'", smoke_text)
        self.assertIsNotNone(f8_pat, "e2e_smoke.ps1 缺少 F8 日志契约")
        self.assertIsNotNone(esc_pat, "e2e_smoke.ps1 缺少 ESC 日志契约")
        self.assertIn('logf("F8 → 面板意图=%s"', present_text)
        self.assertIn('logf("ESC → 收起面板")', present_text)
        self.assertIn('logf("关闭按钮 → 收起面板")', present_text)

        # 用 PowerShell 原生正则验证正例匹配且关闭按钮日志不会被误判为 ESC
        ps_check = (
            "$ErrorActionPreference = 'Stop'\n"
            f"$f8 = '{f8_pat.group(1)}'\n"
            f"$esc = '{esc_pat.group(1)}'\n"
            "if ('[00:01] F8 → 面板意图=开' -notmatch $f8) { throw 'F8 正例未命中' }\n"
            "if ('[00:01] F8 → 面板意图=关' -match $f8) { throw 'F8 反例误命中' }\n"
            "if ('[00:02] ESC → 收起面板' -notmatch $esc) { throw 'ESC 正例未命中' }\n"
            "if ('[00:02] 关闭按钮 → 收起面板' -match $esc) { throw '关闭按钮日志误命中 ESC 正则' }\n"
        )
        subprocess.run(["pwsh", "-NoProfile", "-Command", ps_check], cwd=ROOT, check=True, timeout=20)


if __name__ == "__main__":
    unittest.main()
