// Grim Dawn 仓库扩容实验 — Frida 脚本（x64 v1.3.0.8）
// 用法：frida -n "Grim Dawn.exe" -l hook_stash.js
//       或在 REPL 里手动：rpc.exports.addtabs(12)
//
// 做两件事：
//   1) 把共享仓库页数上限 GetMaximumSacks 改成 WANT_TABS，并补足实际页对象
//      （AddTransferSack 会拒绝超过上限；GetTransferSack 没有边界检查，
//        所以必须保证 "上限 == 实际页数"，否则 UI 遍历页签会越界读）
//   2) 记录（可选放大）每页网格尺寸 SetDims(pxW, pxH, flag)
'use strict';

const GAME = 'Game.dll';
const WANT_TABS = 12;      // 想要的共享仓库页数（原版 4/5/6/10，看 DLC）
const DIMS_SCALE = 0;      // 0 = 只打印；2 = 把每页像素尺寸放大 2 倍（网格随之变大）

const EXP = {
  getMaxEngine: '?GetMaximumSacks@GameEngine@GAME@@QEBAIXZ',
  getMaxPlayer: '?GetMaximumSacks@Player@GAME@@SAIXZ',
  addTransferSack: '?AddTransferSack@GameEngine@GAME@@QEAA_NXZ',
  getPlayerTransfer: '?GetPlayerTransfer@GameEngine@GAME@@QEAAAEAV?$vector@PEAVInventorySack@GAME@@@mem@@XZ',
  setDims: '?SetDims@InventorySack@GAME@@QEAAXHH_N@Z',
  gGameEngine: '?gGameEngine@GAME@@3PEAVGameEngine@1@EA',
};

function addr(key) {
  return Module.getExportByName(GAME, EXP[key]);
}

function tabCount() {
  const g = addr('gGameEngine').readPointer();
  if (g.isNull()) return -1;
  const getVec = new NativeFunction(addr('getPlayerTransfer'), 'pointer', ['pointer']);
  const vec = getVec(g);
  const begin = vec.readPointer();
  const end = vec.add(8).readPointer();
  return end.sub(begin).toInt32() / 8;
}

function addTabs(n) {
  const g = addr('gGameEngine').readPointer();
  if (g.isNull()) { console.log('[!] gGameEngine 为空，先进游戏'); return 0; }
  const add = new NativeFunction(addr('addTransferSack'), 'bool', ['pointer']);
  let added = 0;
  for (let i = 0; i < n; i++) {
    if (!add(g)) break;            // 到上限就停
    added++;
  }
  console.log(`[+] 新增 ${added} 页，当前 ${tabCount()} 页（上限 ${WANT_TABS}）`);
  return added;
}

(function main() {
  if (!Process.findModuleByName(GAME)) {
    console.log('[!] Game.dll 未加载'); return;
  }

  for (const key of ['getMaxEngine', 'getMaxPlayer']) {
    Interceptor.attach(addr(key), {
      onLeave(ret) { ret.replace(WANT_TABS); }
    });
  }
  console.log(`[*] GetMaximumSacks 已改为 ${WANT_TABS}`);

  Interceptor.attach(addr('setDims'), {
    onEnter(args) {
      const w = args[1].toInt32();
      const h = args[2].toInt32();
      if (DIMS_SCALE > 1) {
        this.context.rdx = ptr(w * DIMS_SCALE);
        this.context.r8 = ptr(h * DIMS_SCALE);
        console.log(`[SetDims] ${w}x${h} -> ${w * DIMS_SCALE}x${h * DIMS_SCALE}`);
      } else {
        console.log(`[SetDims] sack=${args[0]} ${w}x${h}px => ${Math.floor(w / 32)}x${Math.floor(h / 32)} 格`);
      }
    }
  });

  // 进游戏后补页；页对象必须和上限一致
  // 用轮询而非一次：切换场景/重开 GameEngine 后页数可能回落
  setInterval(() => {
    const cur = tabCount();
    if (cur >= 0 && cur < WANT_TABS) addTabs(WANT_TABS - cur);
  }, 20000);

  rpc.exports = { addtabs: addTabs, tabs: tabCount };
  console.log('[*] 每 20 秒检查并补页；也可在 REPL 执行 rpc.exports.addtabs(12)');
})();
