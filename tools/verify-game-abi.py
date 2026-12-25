#!/usr/bin/env python3
"""
GDIB 游戏本地 API / Hook / ABI 自动化校验工具。

功能：
1. 离线静态契约校验（不依赖本机安装游戏，CI 与本地均可运行）：
   - 校验 game-version.json 与 src/game/symbols.cpp 的 kKnownModules 一致性
   - 通过 Windows dbghelp.dll 解码 kSymbols 全部 MSVC 修饰名，并逐条、逐参数位置与
     src/game/api.h（含 SoundUpdateFn）和 src/game/symbols.cpp 签名核对：
     * 成员函数隐式 this、静态/自由函数无 this、按值返回类/结构的隐式 sret 指针
     * 每个参数位置的寄存器 ABI 类别与位宽（ptr / bool / int16 / int32 / int64 / float / double）
     * 返回值 ABI 类别与数据导出标记
   - 校验 kSymbols 不残留硬编码回退 RVA（rva == 0）
   - 校验 3 组虚函数导出表（GetUIDisplayText / GetBitmap / GetBitmapName）签名与去重
   - 校验 src/ui/present.cpp 中 IDXGISwapChain1::Present1 typedef 与 hkPresent1 均为 4 参数且转发全部参数
   - 校验 src/proxy/winmm_exports.inc 严格包含 180 个唯一导出
2. 实机 DLL 校验（检测到本机 x64 游戏目录或显式传入 --game-dir 时自动运行）：
   - 核对 Engine::GetVersion、Game.dll / Engine.dll 的字节数与 PE TimeDateStamp、Steam 构建号
   - 核对 kSymbols 的游戏/引擎导出与节区、Steam 云存档导出、物品副本持久字段与重掷计数
   - 任意符号缺失时，自动按“方法名@类名”或 Steam 接口版本前缀搜索新 DLL 导出表，给出候选替换建议
   - 扫描新 Game.dll 中所有 Item*/OneShot*/QuestItem* 的同签名虚函数覆写，检查是否漏列新增子类
   - 逐类核对 Item 各子类主虚表（??_7<Cls>@GAME@@6BObject@1@@），先验证每个类的 RTTI/GetBitmap/GetBitmapName/GetUIDisplayText/GetItemReplicaInfo 均有效，再比较跨类槽位一致
   - 反汇编级结构与 ABI 不变量验证（缺失导出时跳过依赖项并继续其余检查；--require-game 严格模式下缺少 capstone 或结论不确定均视为失败）
"""

import argparse
import ctypes
import json
import os
import re
import struct
import sys

try:
    import capstone  # type: ignore
    HAS_CAPSTONE = True
except ImportError:
    HAS_CAPSTONE = False


def demangle(name: str) -> str:
    if not name or not name.startswith("?"):
        return name or ""
    if os.name != "nt":
        return name
    dbghelp = ctypes.windll.dbghelp
    dbghelp.UnDecorateSymbolName.argtypes = [
        ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint32, ctypes.c_uint32
    ]
    dbghelp.UnDecorateSymbolName.restype = ctypes.c_uint32
    buf = ctypes.create_string_buffer(2048)
    n = dbghelp.UnDecorateSymbolName(name.encode("ascii"), buf, 2048, 0)
    return buf.value.decode("ascii", errors="replace") if n else name


class PEImage:
    def __init__(self, path: str):
        self.path = path
        with open(path, "rb") as f:
            self.data = f.read()
        self.size = len(self.data)
        if self.size < 0x100 or struct.unpack_from("<H", self.data, 0)[0] != 0x5A4D:
            raise ValueError(f"{path} 缺少 MZ 文件头")
        e_lfanew = struct.unpack_from("<I", self.data, 0x3C)[0]
        if struct.unpack_from("<I", self.data, e_lfanew)[0] != 0x4550:
            raise ValueError(f"{path} 缺少 PE 文件头")
        machine = struct.unpack_from("<H", self.data, e_lfanew + 4)[0]
        if machine != 0x8664:
            raise ValueError(f"{path} 不是 x64 PE（machine=0x{machine:X}）")
        num_sec = struct.unpack_from("<H", self.data, e_lfanew + 6)[0]
        self.timestamp = struct.unpack_from("<I", self.data, e_lfanew + 8)[0]
        opt_size = struct.unpack_from("<H", self.data, e_lfanew + 20)[0]
        opt_off = e_lfanew + 24
        self.image_base = struct.unpack_from("<Q", self.data, opt_off + 24)[0]
        self.dirs = [struct.unpack_from("<II", self.data, opt_off + 112 + i * 8) for i in range(16)]
        sec_off = opt_off + opt_size
        self.sections = []
        for i in range(num_sec):
            so = sec_off + i * 40
            vsize, va, rsize, roff, chars = struct.unpack_from("<IIII12xI", self.data, so + 8)
            sname = self.data[so:so + 8].rstrip(b"\x00").decode("ascii", errors="replace")
            self.sections.append((sname, va, max(vsize, rsize), roff, rsize, chars))
        self.exports = {}       # name -> (rva, sec_name, is_exec, is_read)
        self.va_to_exports = {} # va -> [name, ...]（保留全部 ICF 合并导出名）
        self._parse_exports()

    def rva_to_off(self, rva: int):
        for _, va, span, roff, rsize, _ in self.sections:
            if va <= rva < va + span:
                off = roff + (rva - va)
                if off < roff + rsize:
                    return off
        return None

    def section_of(self, rva: int):
        for sname, va, span, _, _, chars in self.sections:
            if va <= rva < va + span:
                return sname, bool(chars & 0x20000000), bool(chars & 0x40000000)
        return None, False, False

    def is_exec_va(self, va: int) -> bool:
        rva = va - self.image_base
        if rva <= 0:
            return False
        _, is_exec, _ = self.section_of(rva)
        return is_exec

    def cstr_rva(self, rva: int, limit: int = 512):
        off = self.rva_to_off(rva)
        if off is None:
            return None
        end = self.data.find(b"\x00", off, off + limit)
        if end < 0:
            return None
        return self.data[off:end].decode("ascii", errors="replace")

    def _parse_exports(self):
        exp_rva, _ = self.dirs[0]
        if not exp_rva:
            return
        eo = self.rva_to_off(exp_rva)
        _, _, _, _, _, _, num_names, addr_rva, name_rva, ord_rva = struct.unpack_from("<IIIIIIIIII", self.data, eo)
        ao, no, oo = self.rva_to_off(addr_rva), self.rva_to_off(name_rva), self.rva_to_off(ord_rva)
        for i in range(num_names):
            name = self.cstr_rva(struct.unpack_from("<I", self.data, no + i * 4)[0])
            if not name:
                continue
            ordinal = struct.unpack_from("<H", self.data, oo + i * 2)[0]
            frva = struct.unpack_from("<I", self.data, ao + ordinal * 4)[0]
            sname, is_exec, is_read = self.section_of(frva)
            self.exports[name] = (frva, sname, is_exec, is_read)
            self.va_to_exports.setdefault(self.image_base + frva, []).append(name)


def split_top_level_args(arg_str: str):
    s = arg_str.strip()
    if not s or s == "void":
        return []
    parts, depth, cur = [], 0, []
    for ch in s:
        if ch in "<(":
            depth += 1
        elif ch in ">)":
            depth -= 1
        elif ch == "," and depth == 0:
            parts.append("".join(cur).strip())
            cur = []
            continue
        cur.append(ch)
    if cur:
        parts.append("".join(cur).strip())
    return parts


def strip_param_name(param_decl: str) -> str:
    """从 C++ 形参声明（如 'const void* sack' 或 'uint32_t itemId'）剥离末尾参数名，保留类型。"""
    s = param_decl.strip()
    # 末尾是 * 或 & 时没有参数名
    if not s or s.endswith(("*", "&", ">")):
        return s
    # 如果包含多个词，且最后一词不是类型关键字/修饰符，视为参数名剥离
    type_keywords = {
        "void", "bool", "char", "short", "int", "long", "float", "double",
        "signed", "unsigned", "const", "volatile", "__ptr64",
        "uint8_t", "int8_t", "uint16_t", "int16_t", "uint32_t", "int32_t",
        "uint64_t", "int64_t", "size_t", "uintptr_t", "intptr_t",
        "UINT", "INT", "DWORD", "WORD", "BYTE", "BOOL", "SHORT", "LONG",
        "HWND", "LPMSG", "LPVOID", "WPARAM", "LPARAM", "HRESULT", "DXGI_FORMAT",
    }
    m = re.match(r"^(.*?)(\b[A-Za-z_]\w*)$", s)
    if not m:
        return s
    head, tail = m.group(1).strip(), m.group(2)
    if not head:
        return s
    if tail in type_keywords or "::" in tail or head.endswith(("struct", "class", "enum")):
        return s
    return head


def classify_type(t: str) -> str:
    """将类型归类到决定 Windows x64 寄存器/宽度 ABI 的精确类别。"""
    s = strip_param_name(t)
    s = re.sub(r"\b(__ptr64|const|volatile)\b", "", s)
    s = re.sub(r"\s+", " ", s).strip()
    if "*" in s or "&" in s or s in ("LPMSG", "HWND", "LPVOID", "HMODULE", "HANDLE"):
        return "ptr"
    if s.startswith("enum "):
        return "int32"
    s = re.sub(r"\b(struct|class)\b", "", s).strip()
    s = re.sub(r"\s+", " ", s).strip()
    if s == "void":
        return "void"
    if s == "bool":
        return "bool"
    if s in ("char", "signed char", "unsigned char", "int8_t", "uint8_t", "BYTE"):
        return "int8"
    if s in ("short", "unsigned short", "int16_t", "uint16_t", "SHORT", "WORD"):
        return "int16"
    if s in ("int", "unsigned int", "signed int", "int32_t", "uint32_t", "long", "unsigned long",
             "UINT", "INT", "BOOL", "DWORD", "LONG", "DXGI_FORMAT"):
        return "int32"
    if s in ("long long", "unsigned long long", "__int64", "unsigned __int64",
             "int64_t", "uint64_t", "size_t", "uintptr_t", "intptr_t", "WPARAM", "LPARAM"):
        return "int64"
    if s == "float":
        return "float"
    if s == "double":
        return "double"
    # 按值传递/返回的非内建类或结构体（如 GAME::Vec2）
    return "value_udt"


def parse_api_h(api_path: str):
    src = open(api_path, encoding="utf-8").read()
    typedefs = {}
    for m in re.finditer(r"typedef\s+([^(;]+?)\(\s*(?:WINAPI\s*)?\*\s*(\w+)\s*\)\s*\(([^;]*?)\)\s*;", src):
        ret_t, name, args_s = m.group(1).strip(), m.group(2).strip(), m.group(3).strip()
        typedefs[name] = (ret_t, split_top_level_args(args_s))

    m_struct = re.search(r"struct Api\s*\{(.*?)\n\};", src, re.S)
    if not m_struct:
        raise RuntimeError("无法在 src/game/api.h 中找到 struct Api")
    body = re.sub(r"//[^\n]*", "", m_struct.group(1))
    fields = {}
    for line in body.splitlines():
        line = line.strip()
        if not line or not line.endswith(";"):
            continue
        m_fn = re.match(r"(.+?)\(\s*\*\s*(\w+)\s*\)\s*\(([^)]*)\)\s*(?:=\s*nullptr)?\s*;", line)
        if m_fn:
            fields[m_fn.group(2)] = ("fn", m_fn.group(1).strip(), split_top_level_args(m_fn.group(3)))
            continue
        m_var = re.match(r"(.+?)\s+(\w+)\s*(?:=\s*nullptr)?\s*;", line)
        if m_var:
            tname, fname = m_var.group(1).strip(), m_var.group(2).strip()
            if tname in typedefs:
                ret_t, args = typedefs[tname]
                fields[fname] = ("fn", ret_t, args)
            else:
                fields[fname] = ("raw", tname, [])
    return fields, typedefs


def parse_version_spec_h(spec_path: str):
    src = open(spec_path, encoding="utf-8").read()
    m_km = re.search(r"(?:inline\s+constexpr|const)\s+KnownModule\s+kKnownModules\[\]\s*=\s*\{(.*?)\n\};", src, re.S)
    known_mods = {}
    if m_km:
        for m in re.finditer(r'\{\s*"([^"]+)"\s*,\s*(\d+)ULL\s*,\s*(0x[0-9A-Fa-f]+)u?\s*\}', m_km.group(1)):
            known_mods.setdefault(m.group(1), set()).add((int(m.group(2)), int(m.group(3), 16)))

    layout = {}
    for m in re.finditer(r"static\s+constexpr\s+(?:size_t|int)\s+(\w+)\s*=\s*(0x[0-9A-Fa-f]+|\d+)\s*;", src):
        layout[m.group(1)] = int(m.group(2), 0)
    return known_mods, layout


def parse_symbols_cpp(sym_path: str):
    src = open(sym_path, encoding="utf-8").read()

    m_ks = re.search(r"static const SymDef kSymbols\[\]\s*=\s*\{(.*?)\n\};", src, re.S)
    ksymbols = []
    for raw in re.findall(r"\{([^{}]+)\}", m_ks.group(1)):
        clean = re.sub(r"//[^\n]*", "", raw)
        parts = [p.strip() for p in clean.split(",")]
        mod = parts[0].strip('"')
        name = parts[1].strip('"')
        rva = int(parts[2], 0)
        req = parts[3] == "true"
        slot = parts[4].replace("(void**)&", "").strip()
        is_data = len(parts) > 5 and parts[5] == "true"
        ksymbols.append({
            "module": mod, "name": name, "rva": rva, "required": req, "slot": slot, "data": is_data
        })

    # 文件作用域槽位函数指针签名（如 GetStaticClassInfoFn）
    local_slots = {}
    using_map = {}
    for m in re.finditer(r"using\s+(\w+)\s*=\s*([^(;]+?)\(\s*\*\s*\)\s*\(([^;]*?)\)\s*;", src):
        using_map[m.group(1)] = (m.group(2).strip(), split_top_level_args(m.group(3)))
    for m in re.finditer(r"\b(\w+)\s+(g_\w+)\s*=\s*nullptr\s*;", src):
        if m.group(1) in using_map:
            local_slots[m.group(2)] = using_map[m.group(1)]

    return ksymbols, local_slots


def parse_demangled_sig(mangled: str, dem: str):
    """解析 MSVC 解码签名，生成逐参数位置的 x64 ABI 类型列表与返回值 ABI 类型。"""
    if "(" not in dem:
        return {"kind": "data"}

    is_ctor = mangled.startswith("??0")
    is_dtor = mangled.startswith("??1")
    is_static = "static " in dem
    sym_qual = dem.split("(")[0].split()[-1]
    is_free = "::" not in sym_qual or (sym_qual.count("::") == 1 and sym_qual.startswith("GAME::"))
    is_member = is_ctor or is_dtor or (not is_static and not is_free)

    m = re.match(r"^(.*?)\s+__cdecl\s+([^(]+)\((.*)\)(?:\s*const)?(?:\s*__ptr64)?\s*$", dem)
    if not m:
        return {"kind": "unknown", "dem": dem}

    prefix, _, args_s = m.group(1).strip(), m.group(2).strip(), m.group(3).strip()
    args = split_top_level_args(args_s)

    if is_ctor:
        ret_cat = "ptr"
    elif is_dtor:
        ret_cat = "void"
    else:
        ret_str = re.sub(r"(?:public:|protected:|private:|\bvirtual\b|\bstatic\b)", "", prefix).strip()
        ret_cat = classify_type(ret_str)

    has_sret = (ret_cat == "value_udt")
    expected_arg_types = []
    if is_member:
        expected_arg_types.append("ptr")  # RCX = this
    if has_sret:
        expected_arg_types.append("ptr")  # RDX = hidden sret output pointer
    for a in args:
        expected_arg_types.append(classify_type(a))
    effective_ret_cat = "ptr" if has_sret else ret_cat

    return {
        "kind": "fn",
        "is_member": is_member,
        "has_sret": has_sret,
        "expected_arg_types": expected_arg_types,
        "expected_ret_cat": effective_ret_cat,
        "cpp_args": args,
        "dem": dem,
    }


# 已知按值返回 UDT、需显式核对隐式 sret 约定的生产接口清单
KNOWN_SRET_SLOTS = {
    "api().locGetLocalizationPath": {
        "mangled": "?GetLocalizationPath@LocalizationManager@GAME@@QEBA?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ",
        "expected_args": ["ptr", "ptr"],
        "expected_ret": "ptr",
    }
}


def check_fn_sig_match(label: str, actual_ret_raw: str, actual_args_raw: list, parsed: dict, errors: list):
    actual_arg_types = [classify_type(a) for a in actual_args_raw]
    expected_arg_types = parsed["expected_arg_types"]
    if len(actual_arg_types) != len(expected_arg_types):
        errors.append(
            f"参数个数不匹配: {label} C++={len(actual_arg_types)} 个 {actual_arg_types} "
            f"vs 真实 ABI 期望 {len(expected_arg_types)} 个 {expected_arg_types}"
            f" (member={parsed['is_member']} sret={parsed['has_sret']})\n    demangled: {parsed['dem']}"
        )
    else:
        for idx, (act, exp) in enumerate(zip(actual_arg_types, expected_arg_types)):
            if act != exp:
                errors.append(
                    f"参数 #{idx} ABI 类型错配: {label} C++='{actual_args_raw[idx]}'({act}) "
                    f"vs 真实 ABI={exp}\n    demangled: {parsed['dem']}"
                )
    actual_ret = classify_type(actual_ret_raw)
    if actual_ret != parsed["expected_ret_cat"]:
        errors.append(
            f"返回值 ABI 类型不匹配: {label} C++='{actual_ret_raw}'({actual_ret}) "
            f"vs 真实 ABI={parsed['expected_ret_cat']}\n    demangled: {parsed['dem']}"
        )


def verify_offline(repo: str, errors: list, warnings: list):
    print("== [1/2] 离线静态契约与 ABI 签名核对 ==")
    ver = json.load(open(os.path.join(repo, "game-version.json"), encoding="utf-8"))
    known_mods, layout = parse_version_spec_h(os.path.join(repo, "src/game/abi/version_spec.h"))
    ksymbols, local_slots = parse_symbols_cpp(os.path.join(repo, "src/game/symbols.cpp"))
    api_fields, api_typedefs = parse_api_h(os.path.join(repo, "src/game/api.h"))

    # 1. game-version.json <-> version_spec.h::kKnownModules
    for mod_name in ("Game.dll", "Engine.dll"):
        j = ver["modules"][mod_name]
        if not isinstance(j, dict) or set(j) != {"size", "peTimestamp"}:
            errors.append(f"{mod_name} 应只登记一组 size 和 peTimestamp")
            continue
        expected = {(int(j["size"]), int(j["peTimestamp"], 16))}
        if known_mods.get(mod_name) != expected:
            errors.append(f"{mod_name} 的 JSON 指纹与 version_spec.h::kKnownModules 不一致")
    print(f"  [OK] game-version.json ({ver['gameVersion']} build {ver['steamBuildId']}) 与 version_spec.h::kKnownModules 一致（读取 {len(layout)} 项布局常量）")

    # 2. kSymbols <-> api.h / symbols.cpp 逐参数 ABI 核对 + 零硬编码 RVA + 显式 sret 核对
    checked_sigs = 0
    sret_seen = set()
    for s in ksymbols:
        if s["rva"] != 0:
            errors.append(f"禁止残留硬编码回退 RVA: {s['module']}!{s['name']} rva=0x{s['rva']:X}")
        if s["module"] not in ("Game.dll", "Engine.dll"):
            continue
        dem = demangle(s["name"])
        if os.name == "nt" and dem == s["name"]:
            errors.append(f"无法解码 MSVC 修饰名: {s['name']}")
            continue
        parsed = parse_demangled_sig(s["name"], dem)

        if s["slot"] in KNOWN_SRET_SLOTS:
            sret_seen.add(s["slot"])
            spec = KNOWN_SRET_SLOTS[s["slot"]]
            if parsed.get("kind") != "fn" or not parsed.get("has_sret"):
                errors.append(f"sret 契约核对失败: {s['slot']} 期望隐式 sret，实际解析={parsed}")
            elif parsed["expected_arg_types"] != spec["expected_args"] or parsed["expected_ret_cat"] != spec["expected_ret"]:
                errors.append(f"sret 契约参数变化: {s['slot']} 实际={parsed['expected_arg_types']}->{parsed['expected_ret_cat']}")

        if s["slot"].startswith("api()."):
            fname = s["slot"][len("api()."):]
            if fname not in api_fields:
                errors.append(f"api.h 缺少槽位字段: {fname}")
                continue
            fkind, fret, fargs = api_fields[fname]
            if s["data"]:
                if parsed["kind"] != "data":
                    errors.append(f"数据导出标记错误: {fname} 解码为函数 {dem}")
                if fkind != "raw" or "**" not in fret:
                    errors.append(f"数据导出槽位类型应为指针的指针: {fname} 实际为 {fret}")
                checked_sigs += 1
                continue

            if parsed["kind"] != "fn":
                errors.append(f"无法解析函数签名: {fname} -> {dem}")
                continue
            # soundUpdate 字段本身是 void*，用同文件 SoundUpdateFn 核对真实 Hook 签名
            if fname == "soundUpdate" and fkind == "raw" and fret == "void*":
                if "SoundUpdateFn" not in api_typedefs:
                    errors.append("api.h 缺少 SoundUpdateFn 签名定义")
                else:
                    su_ret, su_args = api_typedefs["SoundUpdateFn"]
                    check_fn_sig_match("SoundUpdateFn(soundUpdate)", su_ret, su_args, parsed, errors)
                checked_sigs += 1
                continue
            if fkind != "fn":
                errors.append(f"函数符号绑定到了非函数指针字段: {fname} ({fret})")
                continue
            check_fn_sig_match(f"api().{fname}", fret, fargs, parsed, errors)
            checked_sigs += 1
        elif s["slot"] in local_slots:
            if parsed["kind"] != "fn":
                errors.append(f"无法解析文件作用域函数签名: {s['slot']} -> {dem}")
                continue
            lret, largs = local_slots[s["slot"]]
            check_fn_sig_match(s["slot"], lret, largs, parsed, errors)
            checked_sigs += 1
        else:
            errors.append(f"未识别的符号槽位（无法核对签名）: {s['slot']} ({s['name']})")

    for req_sret in KNOWN_SRET_SLOTS:
        if req_sret not in sret_seen:
            errors.append(f"sret 契约列表中的槽位缺失: {req_sret}")
    print(f"  [OK] 已逐条逐参数核对 {checked_sigs} 个游戏/引擎符号的 x64 MSVC ABI 签名（含隐式 this / sret / 参数位宽与浮点寄存器类别）且无硬编码 RVA")

    # 3. DXGI Present1 4 参数与转发校验（同时核对 typedef 与生产 hkPresent1）
    pres_src = open(os.path.join(repo, "src/ui/present.cpp"), encoding="utf-8").read()
    m_p1 = re.search(r"typedef\s+HRESULT\s*\(\s*WINAPI\s*\*\s*Present1Fn\s*\)\s*\(([^)]+)\)", pres_src)
    m_hk1 = re.search(r"static\s+HRESULT\s+WINAPI\s+hkPresent1\s*\(([^)]+)\)\s*\{([^}]+)\}", pres_src, re.S)
    expected_p1 = ["ptr", "int32", "int32", "ptr"]
    if not m_p1 or [classify_type(a) for a in split_top_level_args(m_p1.group(1))] != expected_p1:
        errors.append("src/ui/present.cpp 的 Present1Fn 必须为 4 参数 (IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*)")
    if not m_hk1 or [classify_type(a) for a in split_top_level_args(m_hk1.group(1))] != expected_p1:
        errors.append("src/ui/present.cpp 的 hkPresent1 必须声明完整 4 参数")
    elif not re.search(r"o_present1\s*\([^,]+,[^,]+,[^,]+,[^)]+\)", m_hk1.group(2)):
        errors.append("src/ui/present.cpp 的 hkPresent1 必须向 o_present1 转发全部 4 个参数")
    else:
        print("  [OK] IDXGISwapChain1::Present1 typedef 与生产 hkPresent1 均为完整 4 参数且转发全部参数")

    # 4. winmm 代理 180 导出校验
    winmm_inc = open(os.path.join(repo, "src/proxy/winmm_exports.inc"), encoding="utf-8").read()
    winmm_names = re.findall(r"FORWARD\(\s*(\w+)\s*\)", winmm_inc)
    if len(winmm_names) != 180 or len(set(winmm_names)) != 180:
        errors.append(f"src/proxy/winmm_exports.inc 必须包含 180 个唯一导出（当前 total={len(winmm_names)} unique={len(set(winmm_names))}）")
    else:
        print("  [OK] x64 winmm.dll 代理转发导出 = 180（无重复）")

    return ver, known_mods, ksymbols, layout


def suggest_candidates(pe_img: PEImage, missing_name: str, limit: int = 5):
    if missing_name.startswith("?"):
        m = re.match(r"^(\?\??\w+@\w+@)", missing_name)
        prefix = m.group(1) if m else missing_name[:20]
        cands = [n for n in pe_img.exports if n.startswith(prefix)]
        if not cands:
            m2 = re.match(r"^(\?\??\w+@)", missing_name)
            if m2:
                cands = [n for n in pe_img.exports if n.startswith(m2.group(1))]
        return [(c, demangle(c)) for c in sorted(cands)[:limit]]
    else:
        base = re.sub(r"_v\d+$", "_v", missing_name)
        cands = [n for n in pe_img.exports if n.startswith(base)]
        return [(c, c) for c in sorted(cands)[:limit]]


def check_steam_build_id(game_x64: str, expected_build: int, errors: list, warnings: list):
    # <SteamLibrary>/steamapps/common/Grim Dawn/x64 -> <SteamLibrary>/steamapps/appmanifest_219990.acf
    steamapps = os.path.abspath(os.path.join(game_x64, "..", "..", ".."))
    acf = os.path.join(steamapps, "appmanifest_219990.acf")
    if not os.path.isfile(acf):
        return
    txt = open(acf, encoding="utf-8", errors="ignore").read()
    m = re.search(r'"buildid"\s+"(\d+)"', txt)
    if not m:
        return
    actual_build = int(m.group(1))
    if actual_build != expected_build:
        errors.append(f"Steam 构建号不匹配: 本机 appmanifest_219990.acf={actual_build} vs game-version.json={expected_build}")
    else:
        print(f"  [OK] Steam appmanifest_219990.acf buildid = {actual_build}")


def verify_live_dlls(repo: str, game_x64: str, ver: dict, ksymbols: list, layout: dict,
                     errors: list, warnings: list, strict: bool = False):
    print(f"\n== [2/2] 实机 x64 游戏 DLL 校验（目录：{game_x64}） ==")
    mods = {}
    for mod_name in ("Game.dll", "Engine.dll", "steam_api64.dll"):
        p = os.path.join(game_x64, mod_name)
        if not os.path.isfile(p):
            errors.append(f"缺少游戏模块: {p}")
            return
        mods[mod_name] = PEImage(p)

    # 1. 模块指纹与 Steam 构建号核对
    check_steam_build_id(game_x64, int(ver["steamBuildId"]), errors, warnings)
    fp_mismatch = False
    for mod_name in ("Game.dll", "Engine.dll"):
        img = mods[mod_name]
        spec = ver["modules"][mod_name]
        size, stamp = int(spec["size"]), int(spec["peTimestamp"], 16)
        if (img.size, img.timestamp) != (size, stamp):
            fp_mismatch = True
            errors.append(
                f"模块版本指纹变化: {mod_name} 实机=(size={img.size}, stamp=0x{img.timestamp:08X}) "
                f"vs 记录=(size={size}, stamp=0x{stamp:08X})"
            )
    if fp_mismatch:
        print("  [提示] 如正在适配新版本，可将下列指纹同步到 game-version.json 与 src/game/abi/version_spec.h：")
        for mod_name in ("Game.dll", "Engine.dll"):
            img = mods[mod_name]
            print(f'    {{"{mod_name}", {img.size}ULL, 0x{img.timestamp:08X}u}},')
    else:
        print("  [OK] Game.dll / Engine.dll 文件大小与 PE 时间戳完全匹配")

    # 2. kSymbols 全量存在性与节区属性检查
    missing_count = 0
    for s in ksymbols:
        mod_name = s["module"]
        if mod_name not in mods:
            continue
        img = mods[mod_name]
        entry = img.exports.get(s["name"])
        if entry is None:
            missing_count += 1
            tag = "必需" if s["required"] else "可选"
            errors.append(f"缺失{tag}符号: {mod_name}!{s['name']} ({demangle(s['name'])})")
            cands = suggest_candidates(img, s["name"])
            if cands:
                print(f"  [候选] {mod_name}!{s['name']} 可能的替代导出：")
                for cm, cd in cands:
                    print(f"         {cm}\n           -> {cd}")
            continue
        rva, sname, is_exec, is_read = entry
        if s["data"]:
            if not is_read or is_exec:
                errors.append(f"数据符号节区异常: {mod_name}!{s['name']} sec={sname} exec={is_exec} read={is_read}")
        else:
            if not is_exec:
                errors.append(f"函数符号不在可执行节: {mod_name}!{s['name']} sec={sname}")
            off = img.rva_to_off(rva)
            first_byte = img.data[off] if off is not None else 0
            if first_byte in (0x00, 0xCC):
                errors.append(f"函数入口首字节异常 (0x{first_byte:02X}): {mod_name}!{s['name']}")
    if missing_count == 0:
        print(f"  [OK] kSymbols 全部 {sum(1 for s in ksymbols if s['module'] in mods)} 个游戏/引擎导出齐全且节区正确")

    # 3. steam_api64.dll 云存档符号核对
    game_img = mods["Game.dll"]
    sc_src = open(os.path.join(repo, "src/platform/steam_cloud.cpp"), encoding="utf-8").read()
    sc_syms = re.findall(r'load<[^>]+>\(steam,\s*"([^"]+)"\)', sc_src)
    steam_img = mods["steam_api64.dll"]
    sc_missing = 0
    for sym in sc_syms:
        if sym not in steam_img.exports:
            sc_missing += 1
            errors.append(f"steam_api64.dll 缺失符号: {sym}")
            for cm, _ in suggest_candidates(steam_img, sym):
                print(f"  [候选] steam_api64.dll!{cm}")
    if sc_missing == 0:
        print(f"  [OK] steam_api64.dll 全部 {len(sc_syms)} 个云存档导出齐全")

    # 4. ItemEquipment 锚定与全物品族主虚表一致校验 + 基于 version_spec.h 的反汇编校验
    check_vtable_invariants(game_img, layout, errors)
    if HAS_CAPSTONE:
        check_display_version(mods["Engine.dll"], ver["gameVersion"], errors)
        check_replica_fields(game_img, repo, errors)
        check_binary_abi_invariants(game_img, mods["Engine.dll"], layout, errors, warnings, strict=strict)
    else:
        msg = "未安装 Python capstone，无法执行 version_spec.h 偏移与二进制 ABI 反汇编检查"
        if strict:
            errors.append(f"严格模式（--require-game）禁止跳过关键检查：{msg}")
        else:
            warnings.append(f"{msg}（非严格模式已跳过，版本适配前请安装 capstone 或人工核对）")


VTABLE_CHECKED_CLASSES = (
    "Item",
    "ItemEquipment",
    "ItemArtifact",
    "ItemRelic",
    "OneShot_Potion",
    "WeaponMelee_Sword",
)


def check_vtable_invariants(game_img: PEImage, layout: dict, errors: list):
    rep_sym = "?GetItemReplicaInfo@Item@GAME@@UEBAXAEAUItemReplicaInfo@2@@Z"
    ie_dt_sym = "?GetUIDisplayText@ItemEquipment@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z"
    ie_bn_sym = "?GetBitmapName@ItemEquipment@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z"
    base_bn_sym = "?GetBitmapName@Item@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z"
    probe_max = int(layout.get("kItemVtableProbeMax", 200))

    rep_entry = game_img.exports.get(rep_sym)
    rep_va = (game_img.image_base + rep_entry[0]) if rep_entry is not None else None
    ie_dt_va = (game_img.image_base + game_img.exports[ie_dt_sym][0]) if ie_dt_sym in game_img.exports else None
    ie_bn_va = (game_img.image_base + game_img.exports[ie_bn_sym][0]) if ie_bn_sym in game_img.exports else None
    base_bn_va = (game_img.image_base + game_img.exports[base_bn_sym][0]) if base_bn_sym in game_img.exports else None

    # 核对是否有任何子类导出了 GetItemReplicaInfo 覆写
    rep_overrides = [n for n in game_img.exports if "GetItemReplicaInfo@" in n and n != rep_sym]
    if rep_overrides:
        errors.append(f"检测到 Item 子类覆写了 GetItemReplicaInfo（当前直接调用基类实现，需改为虚表分发）: {rep_overrides}")

    # 核对是否有除 Item/ItemEquipment 外的子类覆写了 GetLevelRequirement
    lvl_overrides = [
        n for n in game_img.exports
        if "GetLevelRequirement@" in n and n not in (
            "?GetLevelRequirement@Item@GAME@@UEBAIXZ",
            "?GetLevelRequirement@ItemEquipment@GAME@@UEBAIXZ",
        )
    ]
    if lvl_overrides:
        errors.append(f"检测到更多子类覆写了 GetLevelRequirement（当前直接绑定 ItemEquipment::GetLevelRequirement）: {lvl_overrides}")

    # 从 PE 自动收集全部非空 GetUIDisplayText 与非空 GetBitmapName 导出名，供全物品族交叉验证
    dt_set = {
        n for n in game_img.exports
        if n.startswith("?GetUIDisplayText@")
        and n.endswith("UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z")
    }
    bn_set = {
        n for n in game_img.exports
        if n.startswith("?GetBitmapName@")
        and n.endswith("UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z")
        and n != base_bn_sym
    }

    # 1) 校验 ItemEquipment 主虚表锚点（与运行时 symbols.cpp::resolveSymbols 逻辑完全一致）
    ie_vt_sym = "??_7ItemEquipment@GAME@@6BObject@1@@"
    ie_vt_ent = game_img.exports.get(ie_vt_sym)
    anchor_dt_slot = None
    anchor_bn_slot = None
    if not ie_vt_ent:
        errors.append(f"主虚表锚点缺失: {ie_vt_sym}")
    else:
        ie_off = game_img.rva_to_off(ie_vt_ent[0])
        if ie_off is None:
            errors.append(f"主虚表锚点 RVA 无法映射: {ie_vt_sym}")
        else:
            ie_slots = min(probe_max, (len(game_img.data) - ie_off) // 8)
            ie_ptrs = [struct.unpack_from("<Q", game_img.data, ie_off + s * 8)[0] for s in range(ie_slots)]
            dt_hits = [s for s, p in enumerate(ie_ptrs) if ie_dt_va is not None and p == ie_dt_va]
            bn_hits = [s for s, p in enumerate(ie_ptrs) if ie_bn_va is not None and p == ie_bn_va]
            if len(dt_hits) == 1:
                anchor_dt_slot = dt_hits[0]
            else:
                errors.append(f"ItemEquipment 主虚表锚定失败: GetUIDisplayText 在前 {ie_slots} 槽命中 {dt_hits}（疑似缺失或 ICF 碰撞）")
            if len(bn_hits) == 1:
                anchor_bn_slot = bn_hits[0]
            else:
                errors.append(f"ItemEquipment 主虚表锚定失败: GetBitmapName 在前 {ie_slots} 槽命中 {bn_hits}（疑似缺失或 ICF 碰撞）")

    # 2) 校验 6 个代表类 + PE 中自动发现的全部 Item 族主虚表（通过 Replica 槽或代表类集合）
    discovered_classes = list(VTABLE_CHECKED_CLASSES)
    seen_cls = set(discovered_classes)
    if rep_va is not None:
        for sym, ent in sorted(game_img.exports.items()):
            m = re.match(r"^\?\?_7(\w+)@GAME@@6BObject@1@@$", sym)
            if not m or m.group(1) in seen_cls:
                continue
            off = game_img.rva_to_off(ent[0])
            if off is None:
                continue
            n_slots = min(220, (len(game_img.data) - off) // 8)
            ptrs = [struct.unpack_from("<Q", game_img.data, off + s * 8)[0] for s in range(n_slots)]
            if rep_va in ptrs:
                discovered_classes.append(m.group(1))
                seen_cls.add(m.group(1))

    per_class = {}
    all_ok = True
    for cls in discovered_classes:
        vt_sym = f"??_7{cls}@GAME@@6BObject@1@@"
        entry = game_img.exports.get(vt_sym)
        if not entry:
            errors.append(f"主虚表校验失败: 类 {cls} 缺少主虚表导出 {vt_sym}")
            all_ok = False
            continue
        off = game_img.rva_to_off(entry[0])
        if off is None:
            errors.append(f"主虚表校验失败: 类 {cls} 主虚表 RVA=0x{entry[0]:X} 无法映射到文件偏移")
            all_ok = False
            continue

        max_slots = min(220, (len(game_img.data) - off) // 8)
        ptrs = [struct.unpack_from("<Q", game_img.data, off + s * 8)[0] for s in range(max_slots)]
        cls_slots = {}

        slot0_ptr = ptrs[0] if ptrs else 0
        slot0_names = game_img.va_to_exports.get(slot0_ptr, [])
        rtti_ok = (
            slot0_ptr != 0
            and game_img.is_exec_va(slot0_ptr)
            and any(("GetRTTIClassInfo@" in n or "GetStaticClassInfo@" in n) for n in slot0_names)
        )
        if rtti_ok:
            cls_slots["rtti"] = 0
        else:
            errors.append(
                f"主虚表校验失败: 类 {cls} 方法 rtti(slot[0]) 期望可执行 GetRTTIClassInfo/GetStaticClassInfo，"
                f"实际 ptr=0x{slot0_ptr:X} exports={slot0_names}"
            )
            all_ok = False

        hits = {"bitmapName": [], "displayText": [], "replica": []}
        for slot, ptr in enumerate(ptrs):
            if ptr == 0 or not game_img.is_exec_va(ptr):
                continue
            if rep_va is not None and ptr == rep_va:
                hits["replica"].append(slot)
            names = game_img.va_to_exports.get(ptr, ())
            if not names:
                continue
            if any(n in bn_set for n in names):
                hits["bitmapName"].append(slot)
            if any(n in dt_set for n in names):
                hits["displayText"].append(slot)

        # displayText 与 replica 必须全类唯一命中；bitmapName 允许部分无图标子类指向基类空桩
        for method in ("displayText", "replica"):
            if method == "replica" and rep_va is None:
                continue
            mslots = hits[method]
            if len(mslots) == 1:
                cls_slots[method] = mslots[0]
            elif len(mslots) == 0:
                errors.append(f"主虚表校验失败: 类 {cls} 缺少方法 {method}（期望唯一命中，实际缺失）")
                all_ok = False
            else:
                errors.append(f"主虚表校验失败: 类 {cls} 方法 {method} 命中多个槽位 {mslots}（疑似 MSVC ICF 碰撞）")
                all_ok = False

        if len(hits["bitmapName"]) == 1:
            cls_slots["bitmapName"] = hits["bitmapName"][0]
        elif len(hits["bitmapName"]) > 1:
            errors.append(f"主虚表校验失败: 类 {cls} 方法 bitmapName 命中多个槽位 {hits['bitmapName']}（疑似 MSVC ICF 碰撞）")
            all_ok = False
        elif anchor_bn_slot is not None:
            # 非空集合未命中时，该槽必须指向 Item::GetBitmapName 空桩（或代表类之一不可缺项）
            at_anchor = ptrs[anchor_bn_slot] if anchor_bn_slot < len(ptrs) else 0
            if cls in VTABLE_CHECKED_CLASSES and cls != "Item":
                errors.append(f"主虚表校验失败: 代表类 {cls} 缺少非平凡 GetBitmapName 实现")
                all_ok = False
            elif base_bn_va is not None and at_anchor != base_bn_va:
                errors.append(f"主虚表校验失败: 类 {cls} slot[{anchor_bn_slot}] 既非已导出 GetBitmapName 也非基类空桩")
                all_ok = False

        per_class[cls] = cls_slots

    summary_slots = {}
    for method in ("rtti", "bitmapName", "displayText", "replica"):
        if method == "replica" and rep_va is None:
            continue
        present = {c: per_class[c][method] for c in discovered_classes if c in per_class and method in per_class[c]}
        unique_vals = sorted(set(present.values()))
        if len(unique_vals) > 1:
            detail = ", ".join(f"{c}={s}" for c, s in list(present.items())[:8])
            errors.append(f"主虚表跨类槽位不一致: 方法 {method} 各受检类槽号不同 ({detail})")
            all_ok = False
        elif len(unique_vals) == 1:
            summary_slots[method] = unique_vals[0]

    if anchor_dt_slot is not None and "displayText" in summary_slots and anchor_dt_slot != summary_slots["displayText"]:
        errors.append(f"ItemEquipment 锚点 displayText={anchor_dt_slot} 与全族槽位 {summary_slots['displayText']} 不一致")
        all_ok = False
    if anchor_bn_slot is not None and "bitmapName" in summary_slots and anchor_bn_slot != summary_slots["bitmapName"]:
        errors.append(f"ItemEquipment 锚点 bitmapName={anchor_bn_slot} 与全族槽位 {summary_slots['bitmapName']} 不一致")
        all_ok = False

    if all_ok and len(summary_slots) == 4:
        print(
            f"  [OK] ItemEquipment 主虚表锚点与全部 {len(discovered_classes)} 个 Item 族主虚表完全一致："
            f"RTTI={summary_slots['rtti']} "
            f"GetBitmapName={summary_slots['bitmapName']} "
            f"GetUIDisplayText={summary_slots['displayText']} "
            f"GetItemReplicaInfo={summary_slots['replica']}"
        )


def disasm_list(img: PEImage, rva: int, max_bytes: int = 0x300):
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    off = img.rva_to_off(rva)
    if off is None:
        return []
    va = img.image_base + rva
    insns = []
    for ins in md.disasm(img.data[off:off + max_bytes], va):
        insns.append(ins)
        if ins.mnemonic == "int3" and len(insns) > 2:
            break
    return insns


def check_display_version(img: PEImage, version: str, errors: list):
    # 两个 Steam 分支可能同名。只读 GetVersion 引用的字符串，仍须独立核对两个模块指纹。
    entry = img.exports.get("?GetVersion@Engine@GAME@@SAPEBDXZ")
    code = disasm_list(img, entry[0], 16) if entry else []
    actual = None
    if len(code) >= 2 and code[0].mnemonic == "lea" and code[1].mnemonic == "ret":
        ref = re.fullmatch(r"rax, \[rip \+ (0x[0-9a-f]+)\]", code[0].op_str)
        if ref:
            actual = img.cstr_rva(entry[0] + code[0].size + int(ref[1], 16))
    expected = f"v{version} (x64)"
    if actual != expected:
        errors.append(f"Engine::GetVersion 显示版本核对失败：读取={actual!r}，期望={expected!r}")
    else:
        print(f"  [OK] Engine::GetVersion = {actual}")


# 按 WriteProperties 的调用顺序排列。字段偏移只从参与编译的 offsetof 断言读取。
REPLICA_WRITE_FIELDS = (
    "baseRecord", "prefixRecord", "suffixRecord", "modifierRecord", "transmuteRecord", "seed",
    "materiaRecord", "relicBonus", "relicSeed", "enchantmentRecord", "enchantmentLevel",
    "enchantmentSeed", "ascendant1", "ascendant2", "var1", "stackSize", "gameSeedRerolls", "gameAffixRerolls",
)


def check_replica_fields(img: PEImage, repo: str, errors: list):
    with open(os.path.join(repo, "src/game/abi/msvc_abi.h"), encoding="utf-8") as header:
        offsets = {name: int(value, 0) for name, value in re.findall(
            r"static_assert\(offsetof\(Replica,\s*(\w+)\)\s*==\s*(0x[0-9a-fA-F]+|\d+)", header.read())}
    missing = set(REPLICA_WRITE_FIELDS) - offsets.keys()
    if missing:
        errors.append(f"Replica 缺少字段偏移断言：{sorted(missing)}")
        return

    def code(symbol, size):
        entry = img.exports.get(symbol)
        return disasm_list(img, entry[0], size) if entry else []

    # 字符串按地址传给写入器，数值走 EDX。即使副本总大小没变，也要拦截中间字段错位。
    start_errors = len(errors)
    actual = []
    for i in code("?WriteProperties@ItemReplicaInfo@GAME@@QEBAXAEAVCheckedWriter@2@@Z", 0x200):
        field = re.fullmatch(r"(?:lea rdx,|mov edx, dword ptr) \[(?:rcx|rbx) \+ (0x[0-9a-f]+|\d+)\]",
                             f"{i.mnemonic} {i.op_str}")
        if field:
            actual.append((i.mnemonic, int(field[1], 0)))
        if i.mnemonic in ("jmp", "ret"):
            break
    if len(actual) != len(REPLICA_WRITE_FIELDS):
        errors.append(f"ItemReplicaInfo::WriteProperties 字段数异常：识别 {len(actual)}，期望 {len(REPLICA_WRITE_FIELDS)}")
    for name, (op, offset) in zip(REPLICA_WRITE_FIELDS, actual):
        string_field = name.endswith("Record") or name in ("relicBonus", "ascendant1", "ascendant2")
        expected_op = "lea" if string_field else "mov"
        if (op, offset) != (expected_op, offsets[name]):
            errors.append(f"WriteProperties 字段 {name}：实机 {op} +{offset:#x}，期望 {expected_op} +{offsets[name]:#x}")

    # 用 getter 独立确认两个计数各自的含义。Item 内副本起点随构建动态取得。
    replica = code("?GetItemReplicaInfo@Item@GAME@@UEBAXAEAUItemReplicaInfo@2@@Z", 0x40)
    base = next((int(m[1], 16) for i in replica if i.mnemonic == "lea" and
                 (m := re.fullmatch(r"rdx, \[rcx \+ (0x[0-9a-f]+)\]", i.op_str))), None)
    if base is None:
        errors.append("GetItemReplicaInfo 未能定位 Item 内的副本，无法核对重掷计数")
        return
    for getter, name in (("GetAffixRerolls", "gameAffixRerolls"), ("GetSeedRerolls", "gameSeedRerolls")):
        body = code(f"?{getter}@Item@GAME@@QEBAIXZ", 16)
        expected = f"eax, dword ptr [rcx + {base + offsets[name]:#x}]"
        if not body or body[0].mnemonic != "mov" or body[0].op_str != expected:
            errors.append(f"Item::{getter} 与 Replica::{name} 不符：实机 {body[0].op_str if body else '缺失'}，期望 {expected}")
    if len(errors) == start_errors:
        print(f"  [OK] ItemReplicaInfo::WriteProperties 全部 {len(actual)} 个持久字段和两种重掷计数偏移一致")


def check_binary_abi_invariants(game_img: PEImage, eng_img: PEImage, layout: dict, errors: list, warnings: list,
                                strict: bool = False):
    skipped = []

    def off_hex(key: str, default: int) -> str:
        return f"0x{int(layout.get(key, default)):x}"

    def off_val(key: str, default: int) -> int:
        return int(layout.get(key, default))

    def report_uncertain(msg: str):
        if strict:
            errors.append(f"严格模式待核对项（禁止静默通过）：{msg}")
        else:
            warnings.append(f"待人工核对：{msg}")

    # 1. Item::GetItemReplicaInfo -> 尾调用 operator=，核对 ItemReplicaInfo 最高偏移 0x188（sizeof=0x190）
    rep_sym = "?GetItemReplicaInfo@Item@GAME@@UEBAXAEAUItemReplicaInfo@2@@Z"
    rep_entry = game_img.exports.get(rep_sym)
    if rep_entry is None:
        skipped.append(("ItemReplicaInfo 布局偏移 (0x188)", f"Game.dll!{rep_sym}", "装备入库/副本读取"))
    else:
        insns = disasm_list(game_img, rep_entry[0], 0x40)
        jmp_ins = next((i for i in insns if i.mnemonic == "jmp" and i.op_str.startswith("0x")), None)
        if not jmp_ins:
            report_uncertain("Item::GetItemReplicaInfo 未匹配到尾调用 operator=，无法自动确认 ItemReplicaInfo 偏移")
        else:
            op_rva = int(jmp_ins.op_str, 16) - game_img.image_base
            op_insns = disasm_list(game_img, op_rva, 0x240)
            max_off = 0
            for i in op_insns:
                for m in re.finditer(r"\[\w+ \+ (0x[0-9a-fA-F]+)\]", i.op_str):
                    v = int(m.group(1), 16)
                    if v < 0x300:
                        max_off = max(max_off, v)
                if i.mnemonic == "ret":
                    break
            if max_off != 0x188:
                errors.append(f"ItemReplicaInfo 最高字段偏移变化：实机=0x{max_off:X}，期望=0x188（msvc_abi.h 可能已过时！）")
            else:
                print("  [OK] ItemReplicaInfo::operator= 最高偏移 = 0x188（sizeof 0x190 与 msvc_abi.h 一致）")

    # 2. SendRemoveItemFromInventory 分配尺寸（读取 version_spec.h::kRemoveCmdSize）
    cmd_sz = off_val("kRemoveCmdSize", 0x18)
    sr_sym = "?SendRemoveItemFromInventory@ControllerCharacter@GAME@@QEAAXI@Z"
    sr_entry = game_img.exports.get(sr_sym)
    if sr_entry is None:
        skipped.append((f"RemoveInventoryItemConfigCmd 尺寸 (0x{cmd_sz:X})", f"Game.dll!{sr_sym}", "地面拾取移除命令"))
    else:
        sr_insns = disasm_list(game_img, sr_entry[0], 0x100)
        alloc_ok = any(i.mnemonic == "mov" and i.op_str.lower() == f"ecx, 0x{cmd_sz:x}" for i in sr_insns)
        if not alloc_ok:
            errors.append(f"SendRemoveItemFromInventory 未见到 mov ecx, 0x{cmd_sz:X}（kRemoveCmdSize 可能变化！）")
        else:
            print(f"  [OK] RemoveInventoryItemConfigCmd 分配尺寸 = 0x{cmd_sz:X}（与 version_spec.h 一致）")

    # 3. LocalizationManager::GetLocalizationPath 隐式 sret（入口应使用 RDX 作为输出指针）
    lp_sym = "?GetLocalizationPath@LocalizationManager@GAME@@QEBA?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ"
    lp_entry = eng_img.exports.get(lp_sym)
    if lp_entry is None:
        skipped.append(("LocalizationManager::GetLocalizationPath 隐式 sret", f"Engine.dll!{lp_sym}", "实时语言同步"))
    else:
        lp_insns = disasm_list(eng_img, lp_entry[0], 0x60)[:20]
        uses_rdx = any("rdx" in i.op_str.lower() for i in lp_insns)
        if not uses_rdx:
            errors.append("LocalizationManager::GetLocalizationPath 入口未见 RDX(sret) 使用，请核对签名")
        else:
            print("  [OK] LocalizationManager::GetLocalizationPath 确认使用 MSVC x64 隐式 sret（RDX=outStdString）")

    # 4. RTTI_ClassInfo::parent 偏移（读取 version_spec.h::kRttiParent）
    rtti_off = off_hex("kRttiParent", 0x10)
    re_sym = "?Execute@RemoveInventoryItemConfigCmd@GAME@@UEAAXXZ"
    re_entry = game_img.exports.get(re_sym)
    if re_entry is None:
        skipped.append((f"RTTI_ClassInfo::parent ({rtti_off})", f"Game.dll!{re_sym}", "装备类型判定 / 地面拾取"))
    else:
        re_insns = disasm_list(game_img, re_entry[0], 0x100)
        has_parent = any(f"qword ptr [rax + {rtti_off}]" in i.op_str.lower() for i in re_insns)
        if not has_parent:
            errors.append(f"RemoveInventoryItemConfigCmd::Execute 未见 RTTI_ClassInfo::parent ({rtti_off})")
        else:
            print(f"  [OK] RTTI_ClassInfo::parent 偏移 = +{rtti_off}（与 version_spec.h 一致）")

    # 5. L1 视觉样式覆盖偏移：Item 4 品质字段与双光柱槽（读取 version_spec.h）
    cls_checks = [
        ("?GetItemClassification@Item@GAME@@UEBA?AW4ItemClassification@2@_N@Z",
         (off_hex("kItemClassEffective", 0x878), off_hex("kItemClassBase", 0x87C)), "Item 品质字段"),
        ("?GetPrefixClassification@Item@GAME@@QEBA?AW4ItemClassification@2@XZ",
         (off_hex("kItemPrefixClass", 0x880),), "Item 前缀品质"),
        ("?GetSuffixClassification@Item@GAME@@QEBA?AW4ItemClassification@2@XZ",
         (off_hex("kItemSuffixClass", 0x884),), "Item 后缀品质"),
        ("?OnPickup@Item@GAME@@UEAAXPEAVCharacter@2@@Z",
         (off_hex("kItemBeamStart", 0xB70), off_hex("kItemBeamLoop", 0xB78)), "Item 双特效槽"),
    ]
    item_off_ok = True
    for sym, needles, label in cls_checks:
        ent = game_img.exports.get(sym)
        if ent is None:
            skipped.append((label, f"Game.dll!{sym}", "L1 装备过滤样式覆盖"))
            item_off_ok = False
            continue
        insns = disasm_list(game_img, ent[0], 0x260)
        ops = " ".join(i.op_str.lower() for i in insns)
        missing = [n for n in needles if n not in ops]
        if missing:
            errors.append(f"L1 样式覆盖偏移漂移 [{label}]：{sym} 未匹配偏移 {missing}")
            item_off_ok = False
    if item_off_ok:
        print("  [OK] L1 样式覆盖偏移（4 品质字段 + 双特效槽，已取消 +0xB88 写）与 version_spec.h 一致")

    # 6. 4 组原生 Accumulator 栈缓冲尺寸（读取 version_spec.h）
    acc_checks = [
        ("??0CharAttributeAccumulator@GAME@@QEAA@XZ", 0x330, off_val("kCharAccSize", 0x340), "CharAttributeAccumulator"),
        ("??0CombatAttributeAccumulator@GAME@@QEAA@XZ", 0x78, off_val("kCombatAccSize", 0x80), "CombatAttributeAccumulator"),
        ("??0SkillAttributeAccumulator@GAME@@QEAA@XZ", 0x58, off_val("kSkillAccSize", 0x60), "SkillAttributeAccumulator"),
        ("??0ConversionAttributeAccumulator@GAME@@QEAA@XZ", 0x10, off_val("kConvAccSize", 0x18), "ConversionAttributeAccumulator"),
    ]
    acc_ok = True
    for sym, min_off, buf_sz, label in acc_checks:
        ent = game_img.exports.get(sym)
        if ent is None:
            skipped.append((f"{label} 栈尺寸 (0x{buf_sz:X})", f"Game.dll!{sym}", "精准规则装备属性读取"))
            acc_ok = False
            continue
        insns = disasm_list(game_img, ent[0], 0x140)
        max_w = 0
        for i in insns:
            for m in re.finditer(r"\[(?:rcx|rbx) \+ (0x[0-9a-fA-F]+)\]", i.op_str):
                v = int(m.group(1), 16)
                if v < 0x1000:
                    max_w = max(max_w, v)
            if i.mnemonic == "ret":
                break
        if max_w < min_off or max_w >= buf_sz:
            errors.append(f"{label} 构造写入最高偏移=0x{max_w:X}，与 version_spec.h 缓冲区 0x{buf_sz:X} 不符")
            acc_ok = False
    if acc_ok:
        print("  [OK] 4 组 Accumulator 构造写入范围均与 version_spec.h 一致")

    # 7. 种族伤害原生聚合函数 + HasRelic / HasEnchantment（已取代直接读 +0x1388/+0x5B0/RacialBonusRaw）
    rb_sym = "?ContributeRacialBonusDamage@ItemEquipment@GAME@@UEBAXAEBV?$vector@V?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@mem@@AEAURacialBonus_Damage@2@M@Z"
    hr_sym = "?HasRelic@ItemEquipment@GAME@@QEBA_NXZ"
    he_sym = "?HasEnchantment@ItemEquipment@GAME@@QEBA_NXZ"
    rb_ent = game_img.exports.get(rb_sym)
    if rb_ent is None:
        skipped.append(("ItemEquipment::ContributeRacialBonusDamage", f"Game.dll!{rb_sym}", "精准规则种族伤害"))
    else:
        rb_ops = " ".join(i.op_str.lower() for i in disasm_list(game_img, rb_ent[0], 0x160))
        if "+ 4]" not in rb_ops:
            errors.append("ContributeRacialBonusDamage 未匹配到 RacialBonus_Damage::percent (+0x4) 浮点写入")
        elif hr_sym not in game_img.exports or he_sym not in game_img.exports:
            errors.append("ItemEquipment::HasRelic 或 HasEnchantment 导出缺失")
        else:
            print("  [OK] ItemEquipment::ContributeRacialBonusDamage (+0x4 百分比输出) 与 HasRelic/HasEnchantment 核对一致")

    # 8. 宠物双布尔门控后的正例布局偏移（读取 version_spec.h::kItemEquipPetBonuses / kItemEquipAscendant / kAscendantPetBonus）
    pet_ok = True
    pet_off = off_hex("kItemEquipPetBonuses", 0x13A0)
    asc_off = off_hex("kItemEquipAscendant", 0x1568)
    asc_pet_off = off_hex("kAscendantPetBonus", 0x5B8)
    for sym, needle, label in (
        ("?HasPetBonus@ItemEquipment@GAME@@UEBA_NXZ", pet_off, "ItemEquipment::petBonuses"),
        ("?HasAscendantBonus@ItemEquipment@GAME@@UEBA_NXZ", asc_off, "ItemEquipment::ascendantBonus"),
    ):
        ent = game_img.exports.get(sym)
        if ent is None:
            skipped.append((label, f"Game.dll!{sym}", "精准规则宠物门控"))
            pet_ok = False
        else:
            ops = " ".join(i.op_str.lower() for i in disasm_list(game_img, ent[0], 0x80))
            if needle not in ops:
                errors.append(f"宠物门控偏移漂移 [{label}]：{sym} 未出现偏移 {needle}")
                pet_ok = False
    add_asc_sym = "?AddAscendantBonus@ItemEquipment@GAME@@QEAAXAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@I@Z"
    add_asc_ent = game_img.exports.get(add_asc_sym)
    if add_asc_ent is None:
        skipped.append(("ItemAscendantBonus::petBonus", f"Game.dll!{add_asc_sym}", "飞升宠物属性"))
        pet_ok = False
    else:
        found_asc_pet = False
        for ins in disasm_list(game_img, add_asc_ent[0], 0x200):
            if ins.mnemonic == "call" and ins.op_str.startswith("0x"):
                t_rva = int(ins.op_str, 16) - game_img.image_base
                t_ops = " ".join(x.op_str.lower() for x in disasm_list(game_img, t_rva, 0x300))
                if asc_pet_off in t_ops:
                    found_asc_pet = True
                    break
        if not found_asc_pet:
            errors.append(f"ItemAscendantBonus 偏移漂移：AddAscendantBonus 调用链未匹配 {asc_pet_off}")
            pet_ok = False
    # 两次取址必须紧邻 Merge 调用，避免把无关的栈变量偏移误认成 AttributePak。
    pet_create = game_img.exports.get("?CreateItemPetBonus@ItemEquipment@GAME@@AEAAXAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@M@Z")
    merge = game_img.exports.get("?Merge@AttributePak@GAME@@QEAAXAEAV12@@Z")
    pak_offset = layout.get("kPetBonusAttrPak")
    pak_ok = False
    if pet_create and merge and pak_offset is not None:
        body = disasm_list(game_img, pet_create[0], 0x300)
        for index, ins in enumerate(body):
            if index < 2 or ins.mnemonic != "call" or ins.op_str != hex(game_img.image_base + merge[0]):
                continue
            args = [re.fullmatch(r"(rcx|rdx), \[(?!rsp\b)\w+ \+ (0x[0-9a-f]+|\d+)\]", i.op_str)
                    for i in body[index - 2:index] if i.mnemonic == "lea"]
            if {m[1] for m in args if m and int(m[2], 0) == pak_offset} == {"rcx", "rdx"}:
                pak_ok = True
                break
    if not pak_ok:
        report_uncertain("CreateItemPetBonus 调用 AttributePak::Merge 时无法确认 kPetBonusAttrPak 偏移")
    elif pet_ok:
        print(f"  [OK] 宠物门控、飞升宠物 ({pet_off}/{asc_off}->{asc_pet_off}) 与 AttributePak (+{pak_offset:#x}) 偏移一致")

    # 9. AttributePak、CombatAttribute* 虚表槽位 + Engine.dll 具名 Actor::Detach 验证
    vt_checks = [
        (eng_img, "Engine.dll", "??_7Actor@GAME@@6BObject@1@@", 0x3A0, "Detach@Actor@GAME@@"),
        (game_img, "Game.dll", "??_7AttributePak@GAME@@6B@", off_val("kVtAttrPakChar", 0x20), "GetCharAttributes@AttributePak@GAME@@"),
        (game_img, "Game.dll", "??_7AttributePak@GAME@@6B@", off_val("kVtAttrPakOffDmg", 0x30), "GetOffensiveDamageAttributes@AttributePak@GAME@@"),
        (game_img, "Game.dll", "??_7AttributePak@GAME@@6B@", off_val("kVtAttrPakOffMod", 0x38), "GetOffensiveModifierAttributes@AttributePak@GAME@@"),
        (game_img, "Game.dll", "??_7AttributePak@GAME@@6B@", off_val("kVtAttrPakRetDmg", 0x40), "GetRetaliationAttributes@AttributePak@GAME@@"),
        (game_img, "Game.dll", "??_7AttributePak@GAME@@6B@", off_val("kVtAttrPakRetMod", 0x48), "GetRetaliationModifierAttributes@AttributePak@GAME@@"),
        (game_img, "Game.dll", "??_7AttributePak@GAME@@6B@", off_val("kVtAttrPakDef", 0x50), "GetDefenseAttributes@AttributePak@GAME@@"),
        (game_img, "Game.dll", "??_7AttributePak@GAME@@6B@", off_val("kVtAttrPakConv", 0x58), "GetConversionAttributes@AttributePak@GAME@@"),
        (game_img, "Game.dll", "??_7CombatAttributeDefenseCap@GAME@@6B@", off_val("kVtCombatAttrType", 0x10), "GetType@CombatAttribute@GAME@@"),
        (game_img, "Game.dll", "??_7CombatAttributeDefenseCap@GAME@@6B@", off_val("kVtCombatAttrMinMax", 0x78), "GetMinMaxValues@CombatAttributeDefenseCap@GAME@@"),
        (game_img, "Game.dll", "??_7CombatAttributeDurDefense@GAME@@6B@", off_val("kVtCombatAttrType", 0x10), "GetType@CombatAttribute@GAME@@"),
        (game_img, "Game.dll", "??_7CombatAttributeDurDefense@GAME@@6B@", off_val("kVtCombatAttrDef", 0x50), "GetTotalDefense@CombatAttributeDurDefense@GAME@@"),
    ]
    vt_ok = True
    for img, dll_name, vt_sym, slot_off, expect_substr in vt_checks:
        ent = img.exports.get(vt_sym)
        if ent is None:
            skipped.append((f"{vt_sym}+0x{slot_off:X}", f"{dll_name}!{vt_sym}", "过滤运行时虚表派发"))
            vt_ok = False
            continue
        off = img.rva_to_off(ent[0])
        if off is None or off + slot_off + 8 > len(img.data):
            errors.append(f"虚表槽位越界：{dll_name}!{vt_sym}+0x{slot_off:X}")
            vt_ok = False
            continue
        ptr = struct.unpack_from("<Q", img.data, off + slot_off)[0]
        names = img.va_to_exports.get(ptr, ())
        if not any(expect_substr in n for n in names):
            errors.append(f"虚表槽位漂移：{dll_name}!{vt_sym}+0x{slot_off:X} 期望包含 {expect_substr}，实际 ptr=0x{ptr:X}")
            vt_ok = False
    if vt_ok:
        print("  [OK] Engine Actor::Detach、AttributePak 与 CombatAttribute* 全部 12 个虚表槽位与 version_spec.h 一致")

    # 10. CharAttributeVal::AddToAccumulator 保持 1-based level（level==0 直接返回 0）
    cav_sym = "?AddToAccumulator@CharAttributeVal@GAME@@UEBAMAEAVCharAttributeAccumulator@2@IM@Z"
    cav_ent = game_img.exports.get(cav_sym)
    if cav_ent is None:
        skipped.append(("CharAttributeVal 1-based level", f"Game.dll!{cav_sym}", "宠物 AttributePak 属性读取"))
    else:
        cav_insns = disasm_list(game_img, cav_ent[0], 0x40)[:15]
        has_zero_guard = any(
            (i.mnemonic == "test" and "r8d, r8d" in i.op_str.lower())
            or (i.mnemonic == "cmp" and "r8d, 0" in i.op_str.lower())
            for i in cav_insns
        )
        if not has_zero_guard:
            report_uncertain("CharAttributeVal::AddToAccumulator 入口未见 r8d==0 守卫，请人工确认 level 是否仍为 1-based")
        else:
            print("  [OK] CharAttributeVal::AddToAccumulator 入口确认 1-based level 守卫（r8d==0 短路）")

    for check_name, dep_sym, impact in skipped:
        warnings.append(f"跳过反汇编检查 [{check_name}]：依赖导出缺失 ({dep_sym})，受影响能力：{impact}")


def auto_find_game_x64():
    candidates = [
        r"C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn\x64",
        r"C:\Program Files\Steam\steamapps\common\Grim Dawn\x64",
    ]
    if os.name == "nt":
        try:
            import winreg
            with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam") as k:
                steam_path, _ = winreg.QueryValueEx(k, "SteamPath")
                candidates.insert(0, os.path.join(steam_path, "steamapps", "common", "Grim Dawn", "x64"))
                vdf = os.path.join(steam_path, "steamapps", "libraryfolders.vdf")
                if os.path.isfile(vdf):
                    txt = open(vdf, encoding="utf-8", errors="ignore").read()
                    for m in re.finditer(r'"path"\s+"([^"]+)"', txt):
                        lib = m.group(1).replace("\\\\", "\\")
                        candidates.append(os.path.join(lib, "steamapps", "common", "Grim Dawn", "x64"))
        except OSError:
            pass
    for c in candidates:
        if os.path.isfile(os.path.join(c, "Game.dll")) and os.path.isfile(os.path.join(c, "Engine.dll")):
            return c
    return None


def main(argv=None):
    ap = argparse.ArgumentParser(description="GDIB 游戏本地 API / Hook / ABI 自动化校验工具")
    ap.add_argument("--repo", default=os.path.abspath(os.path.join(os.path.dirname(__file__), "..")))
    ap.add_argument("--game-dir", default="", help="Grim Dawn 根目录或 x64 子目录")
    ap.add_argument("--offline", action="store_true", help="仅运行离线静态 ABI 契约校验（不读取本机游戏 DLL）")
    ap.add_argument("--require-game", action="store_true", help="严格模式：必须找到本机游戏 DLL 且全部关键检查均实际执行")
    args = ap.parse_args(argv)

    if args.offline and args.require_game:
        print("FAIL  参数冲突：--offline 与 --require-game 互斥，禁止同时指定")
        return 2

    errors, warnings = [], []
    ver, _, ksymbols, layout = verify_offline(args.repo, errors, warnings)

    if not args.offline:
        game_x64 = None
        if args.game_dir:
            candidate = os.path.abspath(args.game_dir)
            if os.path.basename(candidate).lower() != "x64":
                candidate = os.path.join(candidate, "x64")
            if os.path.isfile(os.path.join(candidate, "Game.dll")):
                game_x64 = candidate
            else:
                errors.append(f"指定的游戏目录中未找到 x64 Game.dll: {args.game_dir}")
        else:
            game_x64 = auto_find_game_x64()

        if game_x64:
            verify_live_dlls(args.repo, game_x64, ver, ksymbols, layout, errors, warnings, strict=args.require_game)
        elif args.require_game:
            errors.append("未找到本机 Grim Dawn x64 目录（请通过 --game-dir 指定）")
        else:
            print("\n== [2/2] 未检测到本机 Grim Dawn 安装目录，跳过实机 DLL 检查（仅离线校验） ==")

    print()
    for w in warnings:
        print(f"WARN  {w}")
    for e in errors:
        print(f"FAIL  {e}")

    if errors:
        print(f"\n校验未通过：失败 {len(errors)} 项，警告 {len(warnings)} 项")
        return 1
    print(f"全部校验通过（失败 0 项，警告 {len(warnings)} 项）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
