# 真实线上 v1（origin/main，零改动源码）↔ 新版 GDIB 双二进制交叉迁移与防覆盖离线验收脚本
# 用法：pwsh -NoProfile -File .\tools\test_v1_interop.ps1 [-Compiler ...] [-Gcc ...]
param(
    [string]$Compiler = 'C:\ProgramData\mingw64\mingw64\bin\g++.exe',
    [string]$Objdump  = 'C:\ProgramData\mingw64\mingw64\bin\objdump.exe',
    [string]$BaselineRef = 'origin/main'
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$gdibTestExe = Join-Path $root 'build\gdib_steam_store_tests.exe'
$sqliteObj   = Join-Path $root '.build\obj\sqlite3_ts1.o'
$proxyDll    = Join-Path $root 'build\d3dcompiler_43.dll'
$gdibDll     = Join-Path $root 'build\GDIB.dll'

if (-not (Test-Path -LiteralPath $gdibTestExe)) { throw "缺少 $gdibTestExe，请先运行 .\build.ps1 -Test" }
if (-not (Test-Path -LiteralPath $sqliteObj))   { throw "缺少 $sqliteObj，请先运行 .\build.ps1 -Test" }

$baselineSha = (& git -C $root rev-parse --verify "$BaselineRef^{commit}" 2>$null)
if ($LASTEXITCODE -ne 0 -or -not $baselineSha) {
    throw "找不到基线提交 $BaselineRef（无法执行真实线上 v1 交叉测试）"
}
Write-Host "== 真实线上 v1 交叉测试（基线 $BaselineRef = $($baselineSha.Substring(0, 7))，零改动 v1 源码） =="

$work = Join-Path $env:TEMP ("gdib-v1-interop-" + $PID + "-" + [Environment]::TickCount64)
$v1SrcDir = Join-Path $work 'v1src'
New-Item -ItemType Directory -Force -Path `
    (Join-Path $v1SrcDir 'src\core'), `
    (Join-Path $v1SrcDir 'src\platform') | Out-Null

# 1) 从基线提交无修改导出真实线上 v1 存储源码
$v1Files = @(
    'src/gdia.h',
    'src/core/item.h',
    'src/core/store_port.h',
    'src/core/text.h',
    'src/core/text.cpp',
    'src/platform/log.h',
    'src/platform/steam_cloud.h',
    'src/platform/store_control.h',
    'src/platform/store.cpp'
)
foreach ($rel in $v1Files) {
    $dst = Join-Path $v1SrcDir ($rel -replace '/', '\')
    # 用 cmd 做字节级重定向：PowerShell 管道会按 [Console]::OutputEncoding 解码 git 的
    # UTF-8 输出，中文 Windows（GBK 936）下双字节字符会吞掉换行符，把 #include 粘进注释。
    & cmd.exe /c ('git -C "{0}" show "{1}:{2}" > "{3}"' -f $root, $baselineSha, $rel, $dst)
    if ($LASTEXITCODE -ne 0) { throw "无法导出 ${baselineSha}:$rel" }
}

# 2) 生成真实线上 v1 探针入口（仅替换 steam_cloud 桩到磁盘键文件 gdia_items.gsv，v1 store.cpp 零改动）
$v1Driver = @'
#include "core/store_port.h"
#include "platform/steam_cloud.h"
#include "platform/store_control.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {
std::string g_cloudDir;
uint64_t g_acc = 100000001ULL;  // 测试用虚拟账号 ID（非真实 SteamID）
gdia::steam_cloud::Status g_status = gdia::steam_cloud::Status::Ready;
bool g_enabled = true;
int g_writes = 0;

std::string cloudPath() { return g_cloudDir + "\\gdia_items.gsv"; }
bool fileExists(const std::string& p) { return GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
gdia::ItemRecord makeItem(const char* rec, uint32_t seed) {
    gdia::ItemRecord r;
    r.baseRecord = rec;
    r.prefixRecord = "records/items/lootaffixes/prefix/v1_pre.dbr";
    r.suffixRecord = "records/items/lootaffixes/suffix/v1_suf.dbr";
    r.seed = seed;
    r.stackSize = 1;
    r.mod = "v1mod";
    return r;
}
}  // namespace

namespace gdia {
void logf(const char*, ...) {}
namespace steam_cloud {
Status connect(uint64_t& account) { account = g_acc; return g_status; }
bool enabled() { return g_enabled; }
bool read(std::vector<uint8_t>& bytes) {
    bytes.clear();
    const std::string p = cloudPath();
    if (!fileExists(p)) return true;
    std::ifstream f(p, std::ios::binary);
    if (!f.good()) return false;
    bytes.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}
bool write(const std::vector<uint8_t>& bytes) {
    ++g_writes;
    if (bytes.empty() || !g_enabled) return false;
    std::ofstream f(cloudPath(), std::ios::binary | std::ios::trunc);
    if (!f.good()) return false;
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    f.flush();
    return f.good();
}
}  // namespace steam_cloud
}  // namespace gdia

int main(int argc, char** argv) {
    // <cloudDir> <gdiaRoot> <mode:steam|local|disabled> <account> <action> [extra...]
    if (argc < 6) return 2;
    g_cloudDir = argv[1];
    const std::string gdiaRoot = argv[2];
    const std::string mode = argv[3];
    g_acc = std::strtoull(argv[4], nullptr, 10);
    const std::string action = argv[5];

    bool gameCloud = (mode != "local");
    if (mode == "disabled") g_status = gdia::steam_cloud::Status::Disabled;

    const std::string dir = gdia::prepareStore(gdiaRoot, gameCloud);
    const bool opened = gdia::storeInit(dir);
    std::vector<gdia::ItemRecord> items;
    gdia::storeLoadAll(items);

    if (action == "create_3" && gdia::storeWritable()) {
        auto a = makeItem("records/items/gearweapons/swords1h/v1_a.dbr", 101);
        auto b = makeItem("records/items/gearaccessories/rings/v1_b.dbr", 102);
        auto c = makeItem("records/items/gearhead/v1_c.dbr", 103);
        gdia::storeAppend(a);
        gdia::storeAppend(b);
        gdia::storeAppend(c);
        gdia::storeLoadAll(items);
    } else if (action == "create_2" && gdia::storeWritable()) {
        auto a = makeItem("records/items/gearweapons/swords1h/v1_loc1.dbr", 201);
        auto b = makeItem("records/items/gearaccessories/rings/v1_loc2.dbr", 202);
        gdia::storeAppend(a);
        gdia::storeAppend(b);
        gdia::storeLoadAll(items);
    } else if (action == "append_1" && gdia::storeWritable()) {
        auto x = makeItem("records/items/gearhead/v1_extra.dbr", 303);
        gdia::storeAppend(x);
        gdia::storeLoadAll(items);
    } else if (action == "hot_overwrite" && gdia::storeWritable() && argc >= 7) {
        // 保持旧版 v1 会话打开，在外部调用 GDIB 完成迁移并写墓碑后，再从旧会话执行一次入库
        std::string cmd = argv[6];
        STARTUPINFOA si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        DWORD exitCode = 999;
        if (CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 30000);
            GetExitCodeProcess(pi.hProcess, &exitCode);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
        }
        printf("CHILD_RC=%lu\n", exitCode);
        auto hot = makeItem("records/items/gearhead/v1_hot_session.dbr", 404);
        const uint32_t newId = gdia::storeAppend(hot);
        printf("HOT_APPEND_ID=%u\n", newId);
        gdia::storeLoadAll(items);
    } else if (action == "stage_pickup" && gdia::storeWritable()) {
        auto a = makeItem("records/items/gearweapons/swords1h/v1_pick_base.dbr", 501);
        gdia::storeAppend(a);
        auto p = makeItem("records/items/gearaccessories/rings/v1_staged.dbr", 502);
        p.cloudId = "pickup:{99999999-8888-7777-6666-555555555555}";
        const bool ok = gdia::storeStagePickup(p);
        printf("STAGED=%d\n", ok ? 1 : 0);
        gdia::storeLoadAll(items);
    } else if (action == "begin_return" && gdia::storeWritable()) {
        auto a = makeItem("records/items/gearweapons/swords1h/v1_ret1.dbr", 601);
        auto b = makeItem("records/items/gearaccessories/rings/v1_ret2.dbr", 602);
        gdia::storeAppend(a);
        const uint32_t id2 = gdia::storeAppend(b);
        const bool ok = gdia::storeBeginReturn(id2);
        printf("BEGIN_RET=%d RET_ID=%u\n", ok ? 1 : 0, id2);
        gdia::storeLoadAll(items);
    }

    printf("OPENED=%d WRITABLE=%d STEAM=%d COUNT=%zu WRITES=%d\n",
           opened ? 1 : 0, gdia::storeWritable() ? 1 : 0, gdia::storeUsesSteam() ? 1 : 0,
           items.size(), g_writes);
    return 0;
}
'@
$v1DriverPath = Join-Path $v1SrcDir 'v1_probe_main.cpp'
[IO.File]::WriteAllText($v1DriverPath, $v1Driver, [Text.UTF8Encoding]::new($false))

$v1Exe = Join-Path $v1SrcDir 'origin_main_v1_probe.exe'
& $Compiler -std=c++17 -O2 -DNDEBUG -Wall -Wno-unused-parameter `
    "-I$v1SrcDir\src" "-I$root\third_party\sqlite" `
    -static -static-libgcc -static-libstdc++ `
    -o $v1Exe $v1DriverPath `
    (Join-Path $v1SrcDir 'src\platform\store.cpp') `
    (Join-Path $v1SrcDir 'src\core\text.cpp') `
    $sqliteObj
if ($LASTEXITCODE -ne 0) { throw "真实线上 v1 探针编译失败" }

function Assert-True([bool]$Cond, [string]$Msg) {
    if (-not $Cond) { throw "交叉测试断言失败：$Msg" }
}
function Get-HashHex([string]$Path) {
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash
}
function Parse-KV([string[]]$Lines) {
    $map = @{}
    foreach ($line in $Lines) {
        foreach ($m in [regex]::Matches($line, '([A-Z0-9_]+)=([^\s]+)')) {
            $map[$m.Groups[1].Value] = $m.Groups[2].Value
        }
    }
    return $map
}

$accA = '100000101'
$accB = '100000202'

# ---------- I1: Steam 真实 v1 → GDIB 自动迁移 + 老电脑 & 全新电脑 v1 冷启动双拦截 ----------
Write-Host "[I1] Steam 真实 v1 迁移与双冷启动拦截"
$d1 = Join-Path $work 'i1'
$c1 = Join-Path $d1 'cloud'; $gdia1 = Join-Path $d1 'GDIA'; $gdib1 = Join-Path $d1 'GDIB'; $fresh1 = Join-Path $d1 'GDIA_FRESH'
New-Item -ItemType Directory -Force -Path $c1, $gdia1, $gdib1, $fresh1 | Out-Null

$r = Parse-KV (& $v1Exe $c1 $gdia1 steam $accA create_3)
Assert-True ($r.OPENED -eq '1' -and $r.COUNT -eq '3') "I1: 线上 v1 创建 3 件 Steam 装备"
$oldMirrorPath = Join-Path $gdia1 "steam\$accA\items.gsv"
$oldMirrorHash = Get-HashHex $oldMirrorPath

$r = Parse-KV (& $gdibTestExe --interop $c1 $gdib1 $gdia1 steam $accA open)
Assert-True ($r.OPENED -eq '1' -and $r.WRITABLE -eq '1' -and $r.COUNT -eq '3' -and $r.IDS -eq '1,2,3' -and $r.GUARD -eq '0') `
    "I1: GDIB 成功迁移 3 件装备且 ID 连续"
$gdibMainPath = Join-Path $c1 'gdib_items.gsv'
$gdibWalPath  = Join-Path $c1 'gdib_items.wal'
$gdiaCloudPath = Join-Path $c1 'gdia_items.gsv'
Assert-True ((Get-Item $gdiaCloudPath).Length -eq 128) "I1: 旧云键 gdia/items.gsv 写入 128 B 墓碑"
$gdibMainHash = Get-HashHex $gdibMainPath
$gdibWalHash  = Get-HashHex $gdibWalPath

# 老电脑（有旧镜像）冷启动真实 v1
$r = Parse-KV (& $v1Exe $c1 $gdia1 steam $accA open)
Assert-True ($r.OPENED -eq '0' -and $r.WRITABLE -eq '0' -and $r.WRITES -eq '0') "I1: 老电脑 v1 冷启动完全拒写"
Assert-True ((Get-HashHex $oldMirrorPath) -eq $oldMirrorHash) "I1: 老电脑旧镜像逐字节保留"
Assert-True ((Get-HashHex $gdibMainPath) -eq $gdibMainHash -and (Get-HashHex $gdibWalPath) -eq $gdibWalHash) `
    "I1: GDIB 云主档与 WAL 逐字节未受损"

# 全新电脑（无旧镜像）冷启动真实 v1
$r = Parse-KV (& $v1Exe $c1 $fresh1 steam $accA open)
Assert-True ($r.OPENED -eq '0' -and $r.WRITABLE -eq '0' -and $r.WRITES -eq '0') "I1: 全新电脑 v1 冷启动拒写且不建空库"
Assert-True ((Get-HashHex $gdibMainPath) -eq $gdibMainHash) "I1: 全新电脑 v1 未影响 GDIB 云主档"
Write-Host "[I1] PASS"

# ---------- I2: 活跃旧版 v1 会话在迁移后热覆写旧云键 → GDIB 零受损 + 精准检出 + 重锁 ----------
Write-Host "[I2] 活跃旧版 v1 会话热覆写旧云键与 GDIB 冲突守护"
$d2 = Join-Path $work 'i2'
$c2 = Join-Path $d2 'cloud'; $gdia2 = Join-Path $d2 'GDIA'; $gdib2 = Join-Path $d2 'GDIB'
New-Item -ItemType Directory -Force -Path $c2, $gdia2, $gdib2 | Out-Null

$r = Parse-KV (& $v1Exe $c2 $gdia2 steam $accA create_3)
Assert-True ($r.COUNT -eq '3') "I2: 线上 v1 创建 3 件"
$childCmd = "`"$gdibTestExe`" --interop `"$c2`" `"$gdib2`" `"$gdia2`" steam $accA open"
$r = Parse-KV (& $v1Exe $c2 $gdia2 steam $accA hot_overwrite $childCmd)
Assert-True ($r.CHILD_RC -eq '0' -and $r.HOT_APPEND_ID -eq '4') "I2: 活跃 v1 会话确实写出了第 4 件覆盖墓碑"
$gdibMain2Hash = Get-HashHex (Join-Path $c2 'gdib_items.gsv')
Assert-True ((Get-Item (Join-Path $c2 'gdia_items.gsv')).Length -gt 2048) "I2: 旧云键被活跃 v1 覆写回 GDIASV01"

$r = Parse-KV (& $gdibTestExe --interop $c2 $gdib2 $gdia2 steam $accA open)
Assert-True ($r.OPENED -eq '1' -and $r.WRITABLE -eq '1' -and $r.COUNT -eq '3' -and $r.GUARD -eq '1' -and $r.GUARD_KIND -eq '2' -and $r.GUARD_ADD -eq '1' -and $r.GUARD_MISS -eq '0') `
    "I2: GDIB 完整保留 3 件且精准检出旧云键多出 1 件"
Assert-True ((Get-HashHex (Join-Path $c2 'gdib_items.gsv')) -eq $gdibMain2Hash) "I2: GDIB 主档逐字节零受损"
Assert-True (Test-Path -LiteralPath $r.GUARD_BACKUP) "I2: 已保全旧云键冲突副本"

$r = Parse-KV (& $gdibTestExe --interop $c2 $gdib2 $gdia2 steam $accA relock)
Assert-True ($r.RELOCK -eq '1' -and $r.GUARD -eq '0' -and (Get-Item (Join-Path $c2 'gdia_items.gsv')).Length -eq 128) `
    "I2: 重锁成功恢复 128 B 墓碑"
$r = Parse-KV (& $v1Exe $c2 $gdia2 steam $accA open)
Assert-True ($r.OPENED -eq '0' -and $r.WRITABLE -eq '0') "I2: 重锁后旧 v1 冷启动再次被阻断"
Write-Host "[I2] PASS"

# ---------- I3: 本地模式迁移 + 旧 v1 降级覆写 GDIA 目录 → GDIB 物理免疫 ----------
Write-Host "[I3] 本地模式迁移与旧 v1 本地覆写隔离"
$d3 = Join-Path $work 'i3'
$c3 = Join-Path $d3 'cloud'; $gdia3 = Join-Path $d3 'GDIA'; $gdib3 = Join-Path $d3 'GDIB'
New-Item -ItemType Directory -Force -Path $c3, $gdia3, $gdib3 | Out-Null

$r = Parse-KV (& $v1Exe $c3 $gdia3 local $accA create_2)
Assert-True ($r.COUNT -eq '2') "I3: 线上 v1 创建本地 2 件"
$r = Parse-KV (& $gdibTestExe --interop $c3 $gdib3 $gdia3 local $accA open)
Assert-True ($r.OPENED -eq '1' -and $r.WRITABLE -eq '1' -and $r.COUNT -eq '2') "I3: GDIB 本地自动迁移 2 件成功"
$gdibLocHash = Get-HashHex (Join-Path $gdib3 'items.gsv')

# 将一份 GSV2 副本拷到旧 GDIA 路径并让真实 v1 本地打开入库（复现旧 v1 本地覆写 Bug，证明 GDIB 目录完全免疫）
Copy-Item -LiteralPath (Join-Path $gdib3 'items.gsv') -Destination (Join-Path $gdia3 'items.gsv') -Force
$r = Parse-KV (& $v1Exe $c3 $gdia3 local $accA append_1)
Assert-True ($r.WRITABLE -eq '1' -and (Get-Item (Join-Path $gdia3 'items.gsv')).Length -eq 2112) `
    "I3: 确认真实旧 v1 在旧路径仍会覆写 GSV2 成 2112 B v1"
Assert-True ((Get-HashHex (Join-Path $gdib3 'items.gsv')) -eq $gdibLocHash) "I3: GDIB 独立目录主档逐字节 100% 免疫"
$r = Parse-KV (& $gdibTestExe --interop $c3 $gdib3 $gdia3 local $accA open)
Assert-True ($r.OPENED -eq '1' -and $r.WRITABLE -eq '1' -and $r.COUNT -eq '2') "I3: GDIB 重启仍完整可见 2 件"
Write-Host "[I3] PASS"

# ---------- I4: 真实 v1 pickup.pending → 绝不自动合入，旧原件保持只读且不阻塞 GDIB ----------
Write-Host "[I4] 真实 v1 pickup.pending 隔离与防复制验证"
$d4 = Join-Path $work 'i4'
$c4 = Join-Path $d4 'cloud'; $gdia4 = Join-Path $d4 'GDIA'; $gdib4 = Join-Path $d4 'GDIB'
New-Item -ItemType Directory -Force -Path $c4, $gdia4, $gdib4 | Out-Null

$r = Parse-KV (& $v1Exe $c4 $gdia4 steam $accA stage_pickup)
Assert-True ($r.STAGED -eq '1' -and $r.COUNT -eq '1') "I4: 线上 v1 落盘真实 pickup.pending"
$r = Parse-KV (& $gdibTestExe --interop $c4 $gdib4 $gdia4 steam $accA open)
Assert-True ($r.OPENED -eq '1' -and $r.WRITABLE -eq '1' -and $r.COUNT -eq '1') "I4: GDIB 迁移绝不自动合入旧 pickup.pending（仅 1 件且正常可写）"
Assert-True (Test-Path (Join-Path $gdia4 "steam\$accA\pickup.pending")) "I4: 旧目录 pickup.pending 原件保持只读未删除"
Assert-True (-not (Test-Path (Join-Path $gdib4 "steam\$accA\pickup.pending"))) "I4: GDIB 目录不再复制生成废弃 pickup.pending"
$r = Parse-KV (& $gdibTestExe --interop $c4 $gdib4 $gdia4 steam $accA open)
Assert-True ($r.COUNT -eq '1' -and $r.WRITABLE -eq '1') "I4: 重启后仍只含 1 件，绝不重复导入旧目录残留 pickup.pending"
Write-Host "[I4] PASS"

# ---------- I5: 真实 v1 遗留 return.pending → 直接无视并正常迁移 ----------
Write-Host "[I5] 真实 v1 遗留 return.pending 忽略验证"
$d5 = Join-Path $work 'i5'
$c5 = Join-Path $d5 'cloud'; $gdia5 = Join-Path $d5 'GDIA'; $gdib5 = Join-Path $d5 'GDIB'
New-Item -ItemType Directory -Force -Path $c5, $gdia5, $gdib5 | Out-Null

$r = Parse-KV (& $v1Exe $c5 $gdia5 steam $accA begin_return)
Assert-True ($r.BEGIN_RET -eq '1' -and $r.RET_ID -eq '2') "I5: 线上 v1 生成遗留 return.pending"
$r = Parse-KV (& $gdibTestExe --interop $c5 $gdib5 $gdia5 steam $accA open)
Assert-True ($r.OPENED -eq '1' -and $r.WRITABLE -eq '1' -and $r.COUNT -eq '2' -and (Test-Path (Join-Path $c5 'gdib_items.gsv'))) `
    "I5: GDIB 直接无视旧版 return.pending，正常完成迁移并保持可写"
Assert-True (-not (Test-Path (Join-Path $gdib5 "steam\$accA\return.pending"))) `
    "I5: GDIB 目录绝不生成 return.pending"
Write-Host "[I5] PASS"

# ---------- I6: 真实 v1 legacy-owner 跨账号防盗领 + Disabled 只读展示 + Unknown 拒回落 ----------
Write-Host "[I6] 真实 v1 legacy-owner 跨账号、Disabled 只读与 Unknown 三态保护"
$d6 = Join-Path $work 'i6'
$c6a = Join-Path $d6 'cloudA'; $c6b = Join-Path $d6 'cloudB'; $gdia6 = Join-Path $d6 'GDIA'; $gdib6 = Join-Path $d6 'GDIB'
New-Item -ItemType Directory -Force -Path $c6a, $c6b, $gdia6, $gdib6 | Out-Null

$r = Parse-KV (& $v1Exe $c6a $gdia6 local $accA create_2)
Assert-True ($r.COUNT -eq '2') "I6: 线上 v1 创建共享本地库"
$r = Parse-KV (& $v1Exe $c6a $gdia6 steam $accA open)
Assert-True ($r.COUNT -eq '2' -and (Test-Path (Join-Path $gdia6 'steam\legacy-owner'))) "I6: 账号 A 通过旧版 v1 认领本地库"

# 账号 B 在 GDIB 中启动（空云端），绝不能盗领已归属账号 A 的旧本地库
$r = Parse-KV (& $gdibTestExe --interop $c6b $gdib6 $gdia6 steam $accB open)
Assert-True ($r.OPENED -eq '1' -and $r.WRITABLE -eq '1' -and $r.COUNT -eq '0') "I6: 账号 B 绝不盗领账号 A 的旧本地库"

# 账号 A 关闭 Steam Cloud（Disabled）但有旧账号镜像 → 只读展示 2 件
$r = Parse-KV (& $gdibTestExe --interop $c6b $gdib6 $gdia6 disabled $accA open)
Assert-True ($r.OPENED -eq '1' -and $r.STEAM -eq '1' -and $r.WRITABLE -eq '0' -and $r.COUNT -eq '2') `
    "I6: Steam Disabled 时只读展示旧账号镜像 2 件"

# 游戏云接口缺失（Unknown）→ 拒绝回落本地
$r = Parse-KV (& $gdibTestExe --interop $c6b $gdib6 $gdia6 unknown $accA open)
Assert-True ($r.OPENED -eq '0' -and $r.WRITABLE -eq '0') "I6: 游戏云接口 Unknown 时暂停写入不回落本地"
Write-Host "[I6] PASS"

# ---------- I7: d3dcompiler_43.dll 17 导出数与 GDIB 归属标识校验 ----------
Write-Host "[I7] d3dcompiler_43.dll 17 导出与 GDIB 归属标识校验"
Assert-True (Test-Path -LiteralPath $proxyDll) "I7: build\d3dcompiler_43.dll 存在"
$dump = (& $Objdump -p $proxyDll | Out-String)
$eatMatch  = [regex]::Match($dump, 'Export Address Table\s+([0-9a-fA-F]{8})')
$nameMatch = [regex]::Match($dump, '\[Name Pointer/Ordinal\] Table\s+([0-9a-fA-F]{8})')
Assert-True ($eatMatch.Success -and $nameMatch.Success) "I7: 解析 d3dcompiler_43.dll PE 导出表头"
$eatCount  = [Convert]::ToInt32($eatMatch.Groups[1].Value, 16)
$nameCount = [Convert]::ToInt32($nameMatch.Groups[1].Value, 16)
Assert-True ($eatCount -eq 17 -and $nameCount -eq 17) "I7: d3dcompiler_43.dll 导出数必须严格等于 17（实际 EAT=$eatCount Name=$nameCount）"
$proxyAscii = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($proxyDll))
Assert-True ($proxyAscii.Contains('GDIB_D3DCOMPILER43_PROXY_V1')) "I7: d3dcompiler_43.dll 包含 GDIB_D3DCOMPILER43_PROXY_V1 归属标识"
Write-Host "[I7] PASS（EAT=$eatCount，Name=$nameCount，归属标识完整）"

# ---------- I8: install_proxy.ps1 离线安装/归属保护/卸载生命周期演练 ----------
Write-Host "[I8] install_proxy.ps1 离线安装、旧数据保留与归属卸载演练"
$d8 = Join-Path $work 'i8'
$fakeGame = Join-Path $d8 'Game'
$fakeLocal = Join-Path $d8 'LocalAppData'
New-Item -ItemType Directory -Force -Path (Join-Path $fakeGame 'x64'), (Join-Path $fakeLocal 'GDIA') | Out-Null
[IO.File]::WriteAllText((Join-Path $fakeGame 'x64\Grim Dawn.exe'), 'synthetic-launch-target')
[IO.File]::WriteAllText((Join-Path $fakeLocal 'GDIA\items.gsv'), 'legacy-user-data')
# 模拟存在旧版 GDIB 的 winmm.dll 与 psapi.dll：安装新 d3dcompiler_43.dll 后应全部自动清理
[IO.File]::WriteAllText((Join-Path $fakeGame 'x64\winmm.dll'), 'GDIB_WINMM_PROXY_V1')
[IO.File]::WriteAllText((Join-Path $fakeGame 'x64\psapi.dll'), 'GDIB_PSAPI_PROXY_V1')
$savedLocalApp = $env:LOCALAPPDATA
try {
    $env:LOCALAPPDATA = $fakeLocal
    & (Join-Path $root 'tools\install_proxy.ps1') -GameDir $fakeGame | Out-Null
    Assert-True (Test-Path (Join-Path $fakeLocal 'GDIB\GDIB.dll')) "I8: 已安装 GDIB.dll"
    Assert-True (Test-Path (Join-Path $fakeGame 'x64\d3dcompiler_43.dll')) "I8: 已安装 d3dcompiler_43.dll"
    Assert-True (-not (Test-Path (Join-Path $fakeGame 'x64\winmm.dll'))) "I8: 自动清理旧版 GDIB winmm.dll"
    Assert-True (-not (Test-Path (Join-Path $fakeGame 'x64\psapi.dll'))) "I8: 自动清理旧版 GDIB psapi.dll"
    Assert-True ([IO.File]::ReadAllText((Join-Path $fakeLocal 'GDIA\items.gsv')) -eq 'legacy-user-data') "I8: 安装不动旧 GDIA 数据"

    # 第三方 winmm.dll（如 DPYes 或仅提及 GDIA.dll 的兼容插件）必须与 d3dcompiler_43.dll 完整共存、绝不被误删（D02）
    [IO.File]::WriteAllText((Join-Path $fakeGame 'x64\winmm.dll'), 'THIRD_PARTY_DPYES_MENTIONS_GDIA.dll')
    & (Join-Path $root 'tools\install_proxy.ps1') -GameDir $fakeGame 3>$null | Out-Null
    Assert-True ([IO.File]::ReadAllText((Join-Path $fakeGame 'x64\winmm.dll')) -eq 'THIRD_PARTY_DPYES_MENTIONS_GDIA.dll') "I8: 安装保留仅含 GDIA.dll 文本的第三方 winmm.dll"
    [IO.File]::WriteAllText((Join-Path $fakeGame 'x64\winmm.dll'), 'THIRD_PARTY_DPYES')
    & (Join-Path $root 'tools\install_proxy.ps1') -GameDir $fakeGame | Out-Null
    Assert-True ([IO.File]::ReadAllText((Join-Path $fakeGame 'x64\winmm.dll')) -eq 'THIRD_PARTY_DPYES') "I8: 安装保留第三方 winmm.dll"

    # 替换为第三方 d3dcompiler_43.dll 后跑 -Uninstall：必须保留第三方代理，仅删 GDIB.dll
    [IO.File]::WriteAllText((Join-Path $fakeGame 'x64\d3dcompiler_43.dll'), 'THIRD_PARTY_PROXY')
    & (Join-Path $root 'tools\install_proxy.ps1') -Uninstall -GameDir $fakeGame 3>$null | Out-Null
    Assert-True ([IO.File]::ReadAllText((Join-Path $fakeGame 'x64\d3dcompiler_43.dll')) -eq 'THIRD_PARTY_PROXY') "I8: 卸载不误删第三方 d3dcompiler_43.dll"
    Assert-True ([IO.File]::ReadAllText((Join-Path $fakeGame 'x64\winmm.dll')) -eq 'THIRD_PARTY_DPYES') "I8: 卸载不误删第三方 winmm.dll"
    Assert-True (-not (Test-Path (Join-Path $fakeLocal 'GDIB\GDIB.dll'))) "I8: 卸载移除了 GDIB.dll"

    $thirdPartyRejected = $false
    try { & (Join-Path $root 'tools\install_proxy.ps1') -GameDir $fakeGame | Out-Null }
    catch { $thirdPartyRejected = $_.Exception.Message -like '*第三方代理*' }
    Assert-True $thirdPartyRejected 'I8: 安装前拒绝覆盖第三方代理'
    Remove-Item -LiteralPath (Join-Path $fakeGame 'x64\d3dcompiler_43.dll')

    & (Join-Path $root 'tools\install_proxy.ps1') -GameDir $fakeGame | Out-Null
    & (Join-Path $root 'tools\install_proxy.ps1') -Uninstall -GameDir $fakeGame | Out-Null
    Assert-True (-not (Test-Path (Join-Path $fakeGame 'x64\d3dcompiler_43.dll'))) "I8: 正常卸载移除 GDIB 代理"
    Assert-True (-not (Test-Path (Join-Path $fakeLocal 'GDIB\GDIB.dll'))) "I8: 正常卸载移除 GDIB.dll"
    Assert-True ([IO.File]::ReadAllText((Join-Path $fakeGame 'x64\winmm.dll')) -eq 'THIRD_PARTY_DPYES') "I8: 正常卸载依然保留第三方 winmm.dll"
    Assert-True ([IO.File]::ReadAllText((Join-Path $fakeLocal 'GDIA\items.gsv')) -eq 'legacy-user-data') "I8: 卸载保留旧 GDIA 数据"
} finally {
    $env:LOCALAPPDATA = $savedLocalApp
}
Write-Host "[I8] PASS"

Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
Write-Host "== 真实线上 v1 交叉测试（I1-I8）全部通过 =="
