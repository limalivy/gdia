#!/usr/bin/env python3
"""
verify-game-abi.py 的离线反例与回归测试（由 build.ps1 -Test 自动运行）。

覆盖以下 5 类关键失败模式，防止检查器自身静默放过错误：
1. 参数类型错配：Update(void*, int -> float)、多参 sret 签名解析、Present1 漏参；
2. 严格模式拦截：--offline 与 --require-game 互斥、--require-game 缺少 Capstone 时必须失败；
3. 主虚表锚点与逐类检查：ItemEquipment 锚点/代表类缺项必须失败，ICF 多槽命中必须失败；
4. 缺失导出韧性：缺失 Item::GetItemReplicaInfo 时反汇编检查不得抛 KeyError，且继续执行其余独立检查；
5. 真实仓库基线：--offline 在当前仓库必须通过（0 失败）。
"""

import importlib.util
import os
import shutil
import struct
import sys
import tempfile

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
        "src/proxy/d3dcompiler_43_exports.inc",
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

        # 1b) 校验多参 sret 解析器行为（未来如新增按值返回 UDT 的符号，能自动识别隐式 RDX sret）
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
    print("  [PASS] 反例 1：参数类型错配 (int->float)、多参 sret 解析、hkPresent1 漏参均被离线校验拦截")


def test_counterexample_strict_mode(v):
    # 2a) --offline 与 --require-game 互斥
    rc = v.main(["--repo", REPO, "--offline", "--require-game"])
    assert rc != 0, "同时指定 --offline 与 --require-game 必须返回非 0"

    # 2b) --require-game 模式下缺少 Capstone 必须报错失败，不得返回 0
    saved_cap = v.HAS_CAPSTONE
    try:
        v.HAS_CAPSTONE = False
        with tempfile.TemporaryDirectory(prefix="gdib-abi-neg2-") as tmp:
            game_x64 = v.auto_find_game_x64()
            if game_x64:
                rc2 = v.main(["--repo", REPO, "--game-dir", game_x64, "--require-game"])
                assert rc2 != 0, "--require-game 缺少 capstone 时必须失败"
            else:
                rc2 = v.main(["--repo", REPO, "--game-dir", tmp, "--require-game"])
                assert rc2 != 0
    finally:
        v.HAS_CAPSTONE = saved_cap
    print("  [PASS] 反例 2：互斥参数与严格模式跳过检查均正确失败")


def test_counterexample_vtable_missing_and_icf(v):
    rep_sym = "?GetItemReplicaInfo@Item@GAME@@UEBAXAEAUItemReplicaInfo@2@@Z"
    dt_sym = "?GetUIDisplayText@ItemEquipment@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z"
    layout = {"kItemVtableProbeMax": 200}

    # 3a) 6 份主虚表中 5 个子类缺少目标方法
    img = FakePEImage()
    img.add_export(rep_sym, 0x2000, is_exec=True)
    img.add_export(dt_sym, 0x2300, is_exec=True)
    for idx, cls in enumerate(v.VTABLE_CHECKED_CLASSES):
        vt_rva = 0x20000 + idx * 0x1000
        img.add_export(f"??_7{cls}@GAME@@6BObject@1@@", vt_rva, is_exec=False)
        if cls == "ItemEquipment":
            img.write_u64(vt_rva + 139 * 8, img.image_base + 0x2300)
            img.write_u64(vt_rva + 178 * 8, img.image_base + 0x2000)

    errs = []
    v.check_vtable_invariants(img, layout, errs)
    for missing_cls in ("ItemArtifact", "ItemRelic", "OneShot_Potion", "WeaponMelee_Sword"):
        assert any(missing_cls in e and "displayText" in e for e in errs), f"未捕获 {missing_cls} 缺失 displayText: {errs}"
        assert any(missing_cls in e and "replica" in e for e in errs), f"未捕获 {missing_cls} 缺失 replica: {errs}"

    # 3b) ICF 碰撞：同一子类主虚表中 GetUIDisplayText 地址出现在两个槽位（125 与 139）
    img2 = FakePEImage()
    img2.add_export(rep_sym, 0x2000, is_exec=True)
    img2.add_export(dt_sym, 0x2300, is_exec=True)
    for idx, cls in enumerate(v.VTABLE_CHECKED_CLASSES):
        vt_rva = 0x20000 + idx * 0x1000
        img2.add_export(f"??_7{cls}@GAME@@6BObject@1@@", vt_rva, is_exec=False)
        img2.write_u64(vt_rva + 139 * 8, img2.image_base + 0x2300)
        img2.write_u64(vt_rva + 178 * 8, img2.image_base + 0x2000)
        if cls == "ItemEquipment":
            img2.write_u64(vt_rva + 125 * 8, img2.image_base + 0x2300)  # ICF 折叠碰撞

    errs2 = []
    v.check_vtable_invariants(img2, layout, errs2)
    assert any("ItemEquipment" in e and "ICF" in e and "125" in e for e in errs2), f"未捕获 ICF 碰撞: {errs2}"
    print("  [PASS] 反例 3：ItemEquipment 锚点与子类虚表缺项、MSVC ICF 多槽碰撞均被精确拦截")


def test_counterexample_missing_export_resilience(v):
    if not v.HAS_CAPSTONE:
        print("  [SKIP] 未安装 capstone，跳过反汇编缺失导出韧性测试")
        return
    # 模拟缺失 Item::GetItemReplicaInfo，但 CharPickUpConfigCmd::Execute -> Player::GiveItemToCharacter 完好
    game = FakePEImage()
    pu_sym = "?Execute@CharPickUpConfigCmd@GAME@@UEAAXXZ"
    gi_sym = "?GiveItemToCharacter@Player@GAME@@UEAAXPEAVItem@2@_N1@Z"
    pl_vt_sym = "??_7Player@GAME@@6BObject@1@@"
    game.add_export(gi_sym, 0x3000, is_exec=True)
    game.add_export(pl_vt_sym, 0x22000, is_exec=False)
    game.write_u64(0x22000 + 0x10, game.image_base + 0x3000)  # slot offset +0x10
    game.add_export(pu_sym, 0x4000, is_exec=True)
    # `call qword ptr [rax + 0x10]; ret` -> FF 50 10 C3
    game.data[0x4000:0x4004] = bytes([0xFF, 0x50, 0x10, 0xC3])

    errs, warns = [], []
    v.check_binary_abi_invariants(game, errs, warns, strict=False)
    assert any("GetItemReplicaInfo" in w for w in warns), f"缺失 GetItemReplicaInfo 应在警告汇总说明: {warns}"
    assert not any("CharPickUpConfigCmd" in e for e in errs), f"独立检查不应被中断或误报: {errs}"

    # 4b) 模拟 ItemReplicaInfo::WriteProperties 中间字段漂移，必须精确拦截报错
    wp_sym = "?WriteProperties@ItemReplicaInfo@GAME@@QEBAXAEAVCheckedWriter@2@@Z"
    game.add_export(wp_sym, 0x5000, is_exec=True)
    # 写入错误的 `lea rdx, [rcx + 0x10]; ret` (48 8D 51 10 C3)，期望首字段为 +0x08
    game.data[0x5000:0x5005] = bytes([0x48, 0x8D, 0x51, 0x10, 0xC3])
    errs2, warns2 = [], []
    v.check_binary_abi_invariants(game, errs2, warns2, strict=False)
    assert any("WriteProperties" in e for e in errs2), f"未捕获 WriteProperties 偏移漂移: {errs2}"
    print("  [PASS] 反例 4：缺失导出韧性 + WriteProperties 18 字段漂移拦截均验证通过")


def test_clean_repo_offline(v):
    rc = v.main(["--repo", REPO, "--offline"])
    assert rc == 0, "当前仓库离线 ABI 契约校验必须通过"
    print("  [PASS] 基线 5：当前仓库 --offline 校验返回 0")


def main():
    v = load_verifier()
    test_counterexample_param_type_mismatch(v)
    test_counterexample_strict_mode(v)
    test_counterexample_vtable_missing_and_icf(v)
    test_counterexample_missing_export_resilience(v)
    test_clean_repo_offline(v)
    print("verify-game-abi 反例与回归测试全部通过（5/5）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
