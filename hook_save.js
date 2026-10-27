// Grim Dawn 存档写入感知 — Frida 脚本（x64 v1.3.0.8，地址/特征码静态核对，未做运行时实测）
// 用法: frida -f "Grim Dawn.exe" -l hook_save.js  或  frida -n "Grim Dawn.exe" -l hook_save.js
// 覆盖: SaveManager::DirectWrite(同步) / SaveManager::AddJob(异步) / 原子写落盘确认
'use strict';

const ENGINE = 'Engine.dll';

// v1.3.0.8 的 RVA；找不到导出时按特征码回退
const DIRECT_WRITE = { rva: 0x105320, sig: '40 57 48 83 EC 50 48 C7 44 24 20 FE FF FF FF 48 89 5C 24 68' };
const ADD_JOB      = { rva: 0x1050E0, sig: '40 56 57 41 54 41 56 48 83 EC 38 80 79 69 00 4D 8B E0 41 8B F1' };
const ATOMIC_WRITE = { rva: 0x281BA0, sig: '48 8B C4 41 56 48 81 EC 90 00 00 00 48 C7 40 88 FE FF FF FF' };

const EXPORT_DW = '?DirectWrite@SaveManager@GAME@@QEAA_NAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@PEBXI_N22@Z';
const EXPORT_AJ = '?AddJob@SaveManager@GAME@@QEAAXAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@PEBXI_N2@Z';

function ts() {
  const d = new Date();
  return `${d.toTimeString().slice(0, 8)}.${String(d.getMilliseconds()).padStart(3, '0')}`;
}

// MSVC std::string (x64): [0]=data/SSO buffer, [0x10]=size, [0x18]=capacity
function readStdString(p) {
  try {
    if (p.isNull()) return '<null>';
    const cap = p.add(0x18).readU64().toNumber();
    const s = cap >= 0x10 ? p.readPointer() : p;
    return s.readUtf8String();
  } catch (e) {
    return '<bad string>';
  }
}

function resolve(mod, spec) {
  if (!mod) return null;
  try {
    const name = spec === DIRECT_WRITE ? EXPORT_DW : spec === ADD_JOB ? EXPORT_AJ : null;
    if (name) {
      const p = Module.getExportByName(ENGINE, name);
      if (p) return p;
    }
  } catch (e) { /* 导出名匹配失败就走特征码 */ }

  const base = mod.base;
  const expected = spec.sig.split(' ').map(h => parseInt(h, 16));
  const start = base.add(spec.rva);
  const tail = start.readByteArray(expected.length);
  const got = new Uint8Array(tail);
  if (got.every((b, i) => b === expected[i])) return start;

  // 特征码兜底: 全模块扫描
  const found = Memory.scanSync(base, mod.size, spec.sig);
  return found.length ? found[0].address : null;
}

function main() {
  const mod = Process.findModuleByName(ENGINE);
  if (!mod) {
    console.log('[!] 还没加载 Engine.dll，请等游戏到主菜单后再 attach，或直接用 -f 启动');
    return;
  }
  console.log(`[*] Engine.dll @ ${mod.base}  size=0x${mod.size.toString(16)}`);

  const dw = resolve(mod, DIRECT_WRITE);
  if (dw) {
    Interceptor.attach(dw, {
      onEnter(args) {
        const name = readStdString(args[1]);
        const size = args[3].toUInt32();
        const rsp = this.context.rsp;
        const atomic = rsp.add(0x28).readU8();
        const cloud  = rsp.add(0x30).readU8();
        const commit = rsp.add(0x38).readU8();
        console.log(`[${ts()}] SYNC  ${name}  size=${size} cloud=${cloud} atomic=${atomic} commit=${commit}`);
      }
    });
    console.log(`[*] hooked SaveManager::DirectWrite @ ${dw}`);
  } else {
    console.log('[!] DirectWrite 未定位');
  }

  const aj = resolve(mod, ADD_JOB);
  if (aj) {
    Interceptor.attach(aj, {
      onEnter(args) {
        const name = readStdString(args[1]);
        const size = args[3].toUInt32();
        const rsp = this.context.rsp;
        const cloud  = rsp.add(0x28).readU8();
        const commit = rsp.add(0x30).readU8();
        console.log(`[${ts()}] QUEUE ${name}  size=${size} cloud=${cloud} commit=${commit}`);
      }
    });
    console.log(`[*] hooked SaveManager::AddJob @ ${aj}`);
  } else {
    console.log('[!] AddJob 未定位');
  }

  const aw = resolve(mod, ATOMIC_WRITE);
  if (aw) {
    Interceptor.attach(aw, {
      onEnter(args) {
        this.name = readStdString(args[0]);
        this.size = args[2].toUInt32();
      },
      onLeave(ret) {
        const ok = ret.toInt32() !== 0;
        console.log(`[${ts()}] COMMIT ${ok ? 'ok  ' : 'FAIL'} ${this.name}  size=${this.size}`);
      }
    });
    console.log(`[*] hooked atomic writer @ ${aw}`);
  }

  console.log('[*] 观察中… 存档时上面会出现 SYNC/QUEUE/COMMIT 行');
}

// 等 Engine.dll 出现（-f 启动时会在早期 attach）
(function wait(n) {
  if (Process.findModuleByName(ENGINE)) return main();
  if (n <= 0) return console.log('[!] 超时: Engine.dll 未加载');
  setTimeout(() => wait(n - 1), 500);
})(120);
