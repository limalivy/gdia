#!/usr/bin/env python3
"""
verify-game-abi.py 的离线反例与回归测试（由 build.ps1 -Test 自动运行）。

覆盖以下 6 类场景，防止检查器自身静默放过错误：
1. 参数类型错配：Update(void*, int -> float)、LocMgrGetPathFn 漏 sret、多参 sret 签名解析、Present1 漏参；
2. 严格模式拦截：--offline 与 --require-game 互斥、--require-game 缺少 Capstone 时必须失败；
3. 主虚表锚点与逐类检查：ItemEquipment 锚点/代表类缺项且 RTTI 槽为空时必须失败，ICF 多槽命中必须失败；
4. 缺失导出韧性：缺失可选/必需导出时反汇编检查不得抛 KeyError，且继续执行其余独立检查；
5. 同版本不同构建：显示版本不符、副本内部字段次序或重掷 getter 漂移必须失败；
6. 真实仓库基线：--offline 在当前仓库必须通过（0 失败）。
"""

import importlib.util
import os
import shutil
import struct
import sys
import tempfile
from types import SimpleNamespace
from unittest.mock import patch

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
VERIFIER_PATH = os.path.join(REPO, "tools", "verify-game-abi.py")


def load_verifier():
    spec = importlib.util.spec_from_file_location("verify_game_abi", VERIFIER_PATH)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def copy_minimal_repo(dst: str):
    for rel in (
        "game-version.json",
        "src/game/abi/version_spec.h",
        "src/game/api.h",
        "src/game/symbols.cpp",
        "src/ui/present.cpp",
        "src/proxy/winmm_exports.inc",
    ):
        src_p = os.path.join(REPO, rel)
        dst_p = os.path.join(dst, rel)
        os.makedirs(os.path.dirname(dst_p), exist_ok=True)
        shutil.copy2(src_p, dst_p)


class FakePEImage:
    """供虚表/反汇编负例测试使用的内存伪造 PE 视图。"""

    def __init__(self, image_base=0x180000000, size=0x40000):
        self.image_base = image_base
        self.data = bytearray(size)
        self.size = size
        self.timestamp = 0x6AF774A6
        self.exports = {}
        self.va_to_exports = {}
        # 约定的可执行区间：[0x1000, 0x20000)，只读数据/虚表区间：[0x20000, 0x40000)
        self.exec_range = (0x1000, 0x20000)

    def rva_to_off(self, rva: int):
        return rva if 0 <= rva < len(self.data) else None

    def is_exec_va(self, va: int) -> bool:
        rva = va - self.image_base
        return self.exec_range[0] <= rva < self.exec_range[1]

    def add_export(self, name: str, rva: int, is_exec: bool = True):
        self.exports[name] = (rva, ".text" if is_exec else ".rdata", is_exec, True)
        self.va_to_exports.setdefault(self.image_base + rva, []).append(name)

    def write_u64(self, rva: int, val: int):
        struct.pack_into("<Q", self.data, rva, val)


def test_counterexample_param_type_mismatch(v):
    with tempfile.TemporaryDirectory(prefix="gdib-abi-neg1-") as tmp:
        copy_minimal_repo(tmp)
        # 1a) 将 GameEngine::Update 的 int 改为 float（x64 改为 XMM1 传参）
        api_p = os.path.join(tmp, "src/game/api.h")
        orig_api = open(api_p, encoding="utf-8").read()
        mut_api = orig_api.replace(
            "typedef void (*UpdateFn)(void* engine, int deltaTimeMs);",
            "typedef void (*UpdateFn)(void* engine, float deltaTimeMs);",
        )
        assert mut_api != orig_api
        open(api_p, "w", encoding="utf-8").write(mut_api)
        errs, warns = [], []
        v.verify_offline(tmp, errs, warns)
        assert any("update" in e and "float" in e and "int32" in e for e in errs), f"未捕获 int->float 错配: {errs}"

        # 1b) 删除 LocMgrGetPathFn 的隐式 sret 参数，并校验多参 sret 解析器行为
        mut_sret = orig_api.replace(
            "typedef void* (*LocMgrGetPathFn)(const void* locMgr, void* outStdString);",
            "typedef void (*LocMgrGetPathFn)(const void* locMgr);",
        )
        assert mut_sret != orig_api
        open(api_p, "w", encoding="utf-8").write(mut_sret)
        errs, warns = [], []
        v.verify_offline(tmp, errs, warns)
        assert any("locGetLocalizationPath" in e for e in errs), f"未捕获 LocMgrGetPathFn sret 漏参: {errs}"

        multi_sret = v.parse_demangled_sig(
            "?AddItemAndReturnPoint@InventorySack@GAME@@QEAA?AVVector2@2@PEAVItem@2@@Z",
            "public: class GAME::Vector2 __cdecl GAME::InventorySack::AddItemAndReturnPoint(class GAME::Item * __ptr64) __ptr64",
        )
        assert multi_sret is not None and multi_sret["has_sret"] is True and multi_sret["expected_arg_types"] == ["ptr", "ptr", "ptr"], (
            f"多参 sret 签名解析异常: {multi_sret}"
        )

        # 1c) 恢复 api.h，篡改 present.cpp 中 hkPresent1 为 3 参数
        open(api_p, "w", encoding="utf-8").write(orig_api)
        pres_p = os.path.join(tmp, "src/ui/present.cpp")
        orig_pres = open(pres_p, encoding="utf-8").read()
        mut_pres = orig_pres.replace(
            "static HRESULT WINAPI hkPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags,\n                                 const DXGI_PRESENT_PARAMETERS* params)",
            "static HRESULT WINAPI hkPresent1(IDXGISwapChain1* sc, UINT sync, const DXGI_PRESENT_PARAMETERS* params)",
        )
        assert mut_pres != orig_pres
        open(pres_p, "w", encoding="utf-8").write(mut_pres)
        errs, warns = [], []
        v.verify_offline(tmp, errs, warns)
        assert any("hkPresent1" in e for e in errs), f"未捕获 hkPresent1 漏参: {errs}"
    print("  [PASS] 反例 1：参数类型错配 (int->float)、隐式 sret 漏参、hkPresent1 漏参均被离线校验拦截")


def test_counterexample_strict_mode(v):
    # 2a) --offline 与 --require-game 互斥
    rc = v.main(["--repo", REPO, "--offline", "--require-game"])
    assert rc != 0, "同时指定 --offline 与 --require-game 必须返回非 0"

    # 2b) --require-game 模式下缺少 Capstone 必须报错失败，不得返回 0
    saved_cap = v.HAS_CAPSTONE
    try:
        v.HAS_CAPSTONE = False
        with tempfile.TemporaryDirectory(prefix="gdib-abi-neg2-") as tmp:
            # 用真实游戏目录（若有）或只直接测 verify_live_dlls 的 strict 分支
            game_x64 = v.auto_find_game_x64()
            if game_x64:
                rc2 = v.main(["--repo", REPO, "--game-dir", game_x64, "--require-game"])
                assert rc2 != 0, "--require-game 缺少 capstone 时必须失败"
            else:
                # 无本机游戏时仍验证 --require-game 找不到游戏必须失败
                rc2 = v.main(["--repo", REPO, "--game-dir", tmp, "--require-game"])
                assert rc2 != 0
    finally:
        v.HAS_CAPSTONE = saved_cap
    print("  [PASS] 反例 2：互斥参数与严格模式跳过检查均正确失败")


def test_counterexample_vtable_missing_and_icf(v):
    rep_sym = "?GetItemReplicaInfo@Item@GAME@@UEBAXAEAUItemReplicaInfo@2@@Z"
    bmp_name_sym = "?GetBitmapName@ItemEquipment@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z"
    dt_sym = "?GetUIDisplayText@ItemEquipment@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z"
    layout = {"kItemVtableProbeMax": 200}

    # 3a) 6 份主虚表中 5 个子类缺少目标方法，且全部 RTTI 槽留空
    img = FakePEImage()
    img.add_export(rep_sym, 0x2000, is_exec=True)
    img.add_export(bmp_name_sym, 0x2200, is_exec=True)
    img.add_export(dt_sym, 0x2300, is_exec=True)
    for idx, cls in enumerate(v.VTABLE_CHECKED_CLASSES):
        vt_rva = 0x20000 + idx * 0x1000
        img.add_export(f"??_7{cls}@GAME@@6BObject@1@@", vt_rva, is_exec=False)
        if cls == "ItemEquipment":
            # 仅填 1 个子类的非 RTTI 方法，其余 5 个类全空，且 slot[0] 留 0
            img.write_u64(vt_rva + 134 * 8, img.image_base + 0x2200)
            img.write_u64(vt_rva + 139 * 8, img.image_base + 0x2300)
            img.write_u64(vt_rva + 178 * 8, img.image_base + 0x2000)

    errs = []
    v.check_vtable_invariants(img, layout, errs)
    assert any("rtti(slot[0])" in e for e in errs), f"未捕获空 RTTI 槽: {errs}"
    for missing_cls in ("ItemArtifact", "ItemRelic", "OneShot_Potion", "WeaponMelee_Sword"):
        assert any(missing_cls in e and "GetBitmapName" in e for e in errs), f"未捕获 {missing_cls} 缺失 GetBitmapName: {errs}"
        assert any(missing_cls in e and "displayText" in e for e in errs), f"未捕获 {missing_cls} 缺失 displayText: {errs}"

    # 3b) ICF 碰撞：同一子类主虚表中 GetBitmapName 地址出现在两个槽位（125 与 134）
    img2 = FakePEImage()
    img2.add_export(rep_sym, 0x2000, is_exec=True)
    img2.add_export(bmp_name_sym, 0x2200, is_exec=True)
    img2.add_export(dt_sym, 0x2300, is_exec=True)
    for idx, cls in enumerate(v.VTABLE_CHECKED_CLASSES):
        rtti_rva = 0x3000 + idx * 0x10
        img2.add_export(f"?GetRTTIClassInfo@{cls}@GAME@@UEBAAEBVRTTI_ClassInfo@2@XZ", rtti_rva, is_exec=True)
        vt_rva = 0x20000 + idx * 0x1000
        img2.add_export(f"??_7{cls}@GAME@@6BObject@1@@", vt_rva, is_exec=False)
        img2.write_u64(vt_rva + 0 * 8, img2.image_base + rtti_rva)
        img2.write_u64(vt_rva + 134 * 8, img2.image_base + 0x2200)
        img2.write_u64(vt_rva + 139 * 8, img2.image_base + 0x2300)
        img2.write_u64(vt_rva + 178 * 8, img2.image_base + 0x2000)
        if cls == "ItemEquipment":
            img2.write_u64(vt_rva + 125 * 8, img2.image_base + 0x2200)  # ICF 折叠碰撞

    errs2 = []
    v.check_vtable_invariants(img2, layout, errs2)
    assert any("ItemEquipment" in e and "ICF" in e and "125" in e for e in errs2), f"未捕获 ICF 碰撞: {errs2}"
    print("  [PASS] 反例 3：ItemEquipment 锚点与子类虚表缺项、空 RTTI 槽、MSVC ICF 多槽碰撞均被精确拦截")


def test_counterexample_missing_export_resilience(v):
    if not v.HAS_CAPSTONE:
        print("  [SKIP] 未安装 capstone，跳过反汇编缺失导出韧性测试")
        return
    # 模拟缺失 ContributeRacialBonusDamage 与 GetLocalizationPath，但其余独立导出完好
    game = FakePEImage()
    eng = FakePEImage()
    _, layout = v.parse_version_spec_h(os.path.join(REPO, "src/game/abi/version_spec.h"))
    # 只放入 SendRemoveItemFromInventory 的 `mov ecx, 0x18; ret` (B9 18 00 00 00 C3) 验证后续检查继续执行
    sr_sym = "?SendRemoveItemFromInventory@ControllerCharacter@GAME@@QEAAXI@Z"
    game.add_export(sr_sym, 0x4000, is_exec=True)
    game.data[0x4000:0x4006] = bytes([0xB9, 0x18, 0x00, 0x00, 0x00, 0xC3])

    errs, warns = [], []
    # 不应抛出 KeyError
    v.check_binary_abi_invariants(game, eng, layout, errs, warns, strict=False)
    assert any("ContributeRacialBonusDamage" in w for w in warns), f"缺失 ContributeRacialBonusDamage 应在警告汇总说明: {warns}"
    assert any("GetLocalizationPath" in w for w in warns), f"缺失 GetLocalizationPath 应在警告汇总说明: {warns}"
    assert not any("SendRemoveItemFromInventory" in e for e in errs), f"独立检查不应被中断或误报: {errs}"
    print("  [PASS] 反例 4：缺失导出不引发 KeyError，保留跳过汇总并继续执行其余独立反汇编检查")


def test_playtest_fields(v):
    # 合成反汇编结果，让无 Capstone、无游戏的 CI 也能测试字段匹配逻辑。
    img = FakePEImage()
    img.add_export("?GetVersion@Engine@GAME@@SAPEBDXZ", 0x1000)
    img.add_export("?WriteProperties@ItemReplicaInfo@GAME@@QEBAXAEAVCheckedWriter@2@@Z", 0x2000)
    img.add_export("?GetItemReplicaInfo@Item@GAME@@UEBAXAEAUItemReplicaInfo@2@@Z", 0x3000)
    img.add_export("?GetAffixRerolls@Item@GAME@@QEBAIXZ", 0x4000)
    img.add_export("?GetSeedRerolls@Item@GAME@@QEBAIXZ", 0x5000)
    img.cstr_rva = lambda rva: "v1.2.3.4 (x64)" if rva == 0x20000 else None

    def ins(op, operands):
        return SimpleNamespace(mnemonic=op, op_str=operands, size=7)

    fields = [8, 0x28, 0x48, 0x70, 0x100, 0x68, 0x90, 0xB0, 0xD0, 0xD8, 0xF8, 0xFC,
              0x120, 0x140, 0x160, 0x178, 0x180, 0x17C]
    strings = {8, 0x28, 0x48, 0x70, 0x100, 0x90, 0xB0, 0xD8, 0x120, 0x140}
    writes = [ins("lea", f"rdx, [rbx + {off:#x}]") if off in strings else
              ins("mov", f"edx, dword ptr [rbx + {off:#x}]") for off in fields]
    functions = {
        0x1000: [ins("lea", "rax, [rip + 0x1eff9]"), ins("ret", "")],
        0x2000: writes,
        0x3000: [ins("lea", "rdx, [rcx + 0x400]")],
        0x4000: [ins("mov", "eax, dword ptr [rcx + 0x57c]")],
        0x5000: [ins("mov", "eax, dword ptr [rcx + 0x580]")],
    }
    with patch.object(v, "disasm_list", lambda img, rva, size: functions[rva]):
        errs = []
        v.check_display_version(img, "1.2.3.4", errs)
        v.check_replica_fields(img, REPO, errs)
        assert not errs, errs
        v.check_display_version(img, "1.2.3.5", errs)
        assert any("GetVersion" in e for e in errs), errs
        writes[10], writes[11] = writes[11], writes[10]
        functions[0x4000], functions[0x5000] = functions[0x5000], functions[0x4000]
        v.check_replica_fields(img, REPO, errs)
        for field in ("enchantmentLevel", "enchantmentSeed", "GetAffixRerolls", "GetSeedRerolls"):
            assert any(field in e for e in errs), f"未发现 {field} 错位: {errs}"
        del img.exports["?WriteProperties@ItemReplicaInfo@GAME@@QEBAXAEAVCheckedWriter@2@@Z"]
        errs = []
        v.check_replica_fields(img, REPO, errs)
        assert any("WriteProperties" in e for e in errs), errs
    print("  [PASS] 反例 5：显示版本不符、附魔字段互换、重掷 getter 错位和写出接口缺失均被拦截")


def test_clean_repo_offline(v):
    rc = v.main(["--repo", REPO, "--offline"])
    assert rc == 0, "当前仓库离线 ABI 契约校验必须通过"
    print("  [PASS] 基线 6：当前仓库 --offline 校验返回 0")


def main():
    v = load_verifier()
    test_counterexample_param_type_mismatch(v)
    test_counterexample_strict_mode(v)
    test_counterexample_vtable_missing_and_icf(v)
    test_counterexample_missing_export_resilience(v)
    test_playtest_fields(v)
    test_clean_repo_offline(v)
    print("verify-game-abi 反例与回归测试全部通过（6/6）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
