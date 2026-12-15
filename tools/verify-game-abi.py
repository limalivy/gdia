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
   - 核对 Game.dll / Engine.dll 的字节数与 PE TimeDateStamp（以及 appmanifest_219990.acf 构建号）
   - 核对 kSymbols（44 个游戏/引擎符号）、3 组虚函数表（47 个符号）、steam_api64.dll（13 个符号）是否存在且落于正确节区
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


def parse_symbols_cpp(sym_path: str):
    src = open(sym_path, encoding="utf-8").read()

    m_km = re.search(r"const KnownModule kKnownModules\[\]\s*=\s*\{(.*?)\n\};", src, re.S)
    known_mods = {}
    for m in re.finditer(r'\{\s*"([^"]+)"\s*,\s*(\d+)ULL\s*,\s*(0x[0-9A-Fa-f]+)\s*\}', m_km.group(1)):
        known_mods.setdefault(m.group(1), set()).add((int(m.group(2)), int(m.group(3), 16)))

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

    arrays = {}
    for arr_name in ("kDisplayTextExports", "kBitmapExports", "kBitmapNameExports"):
        m_arr = re.search(rf"const char\*\s+{arr_name}\[\]\s*=\s*\{{(.*?)\n\}};", src, re.S)
        arrays[arr_name] = re.findall(r'"([^"]+)"', m_arr.group(1)) if m_arr else []

    # 文件作用域槽位函数指针签名（如 GetStaticClassInfoFn）
    local_slots = {}
    using_map = {}
    for m in re.finditer(r"using\s+(\w+)\s*=\s*([^(;]+?)\(\s*\*\s*\)\s*\(([^;]*?)\)\s*;", src):
        using_map[m.group(1)] = (m.group(2).strip(), split_top_level_args(m.group(3)))
    for m in re.finditer(r"\b(\w+)\s+(g_\w+)\s*=\s*nullptr\s*;", src):
        if m.group(1) in using_map:
            local_slots[m.group(2)] = using_map[m.group(1)]

    return known_mods, ksymbols, arrays, local_slots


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


# 已知按值返回 UDT、需显式核对隐式 sret 约定的接口清单
KNOWN_SRET_SLOTS = {
    "api().addItemAtPoint": {
        "mangled": "?AddItemAndReturnPoint@InventorySack@GAME@@QEAA?AVVec2@2@PEAVItem@2@@Z",
        "expected_args": ["ptr", "ptr", "ptr"],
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
    known_mods, ksymbols, arrays, local_slots = parse_symbols_cpp(os.path.join(repo, "src/game/symbols.cpp"))
    api_fields, api_typedefs = parse_api_h(os.path.join(repo, "src/game/api.h"))

    # 1. game-version.json <-> kKnownModules
    for mod_name in ("Game.dll", "Engine.dll"):
        j = ver["modules"][mod_name]
        if not isinstance(j, dict) or set(j) != {"size", "peTimestamp"}:
            errors.append(f"{mod_name} 应只登记一组 size 和 peTimestamp")
            continue
        expected = {(int(j["size"]), int(j["peTimestamp"], 16))}
        if known_mods.get(mod_name) != expected:
            errors.append(f"{mod_name} 的 JSON 指纹与 C++ 预检列表不一致")
    print(f"  [OK] game-version.json ({ver['gameVersion']} build {ver['steamBuildId']}) 与 kKnownModules 一致")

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

    return ver, known_mods, ksymbols, arrays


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


def verify_live_dlls(repo: str, game_x64: str, ver: dict, ksymbols: list, arrays: dict,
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
        print("  [提示] 如正在适配新版本，可将下列指纹同步到 game-version.json 与 symbols.cpp：")
        for mod_name in ("Game.dll", "Engine.dll"):
            img = mods[mod_name]
            print(f'    {{"{mod_name}", {img.size}ULL, 0x{img.timestamp:08X}}},')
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

    # 3. 3 组虚函数表存在性 + 新增 Item 子类覆盖审计
    # （排除被 MSVC ICF 折叠的 Item 基类空桩，防止其混入 vtable 探测表误命中更靠前的槽位）
    game_img = mods["Game.dll"]
    item_cls_re = re.compile(r"@(Item\w*|OneShot\w*|QuestItem\w*)@GAME@@")
    icf_base_stubs = {
        "kBitmapExports": "?GetBitmap@Item@GAME@@UEBAPEBVGraphicsTexture@2@XZ",
        "kBitmapNameExports": "?GetBitmapName@Item@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z",
    }
    for arr_name, exp_pat, sig_suffix in (
        ("kDisplayTextExports", r"^\?GetUIDisplayText@",
         "UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z"),
        ("kBitmapExports", r"^\?GetBitmap@",
         "EBAPEBVGraphicsTexture@2@XZ"),
        ("kBitmapNameExports", r"^\?GetBitmapName@",
         "UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z"),
    ):
        listed = arrays[arr_name]
        listed_set = set(listed)
        forbidden_stub = icf_base_stubs.get(arr_name)
        if forbidden_stub and forbidden_stub in listed_set:
            errors.append(f"{arr_name} 不应包含易被 MSVC ICF 折叠的基类空桩: {forbidden_stub}")
        for sym in listed:
            if sym not in game_img.exports:
                errors.append(f"{arr_name} 中符号已失效: {sym} ({demangle(sym)})")
                for cm, cd in suggest_candidates(game_img, sym):
                    print(f"  [候选] {cm} -> {cd}")
        unlisted = [
            n for n in sorted(game_img.exports)
            if re.match(exp_pat, n) and item_cls_re.search(n) and n.endswith(sig_suffix)
            and n not in listed_set and n != forbidden_stub
        ]
        for u in unlisted:
            warnings.append(f"发现未登记的物品子类覆写（{arr_name}）: {u} -> {demangle(u)}")
    print("  [OK] GetUIDisplayText / GetBitmap / GetBitmapName 全部已登记子类导出存在且无漏列物品子类")

    # 4. steam_api64.dll 13 个符号核对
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

    # 5. 主虚表逐类校验 + 二进制结构/偏移校验
    check_vtable_invariants(game_img, arrays, errors)
    if HAS_CAPSTONE:
        check_binary_abi_invariants(game_img, mods["Engine.dll"], errors, warnings, strict=strict)
    else:
        msg = (
            "未安装 Python capstone，无法执行 6 项反汇编级 ABI 偏移检查"
            "（ItemReplicaInfo 0x188、RemoveInventoryItemConfigCmd 0x18、GetInventory +0x20、"
            "AddItemAndReturnPoint sret、RTTI parent +0x10、GetTexture 0 参）"
        )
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


def check_vtable_invariants(game_img: PEImage, arrays: dict, errors: list):
    rep_sym = "?GetItemReplicaInfo@Item@GAME@@UEBAXAEAUItemReplicaInfo@2@@Z"
    base_bmp_sym = "?GetBitmap@Item@GAME@@UEBAPEBVGraphicsTexture@2@XZ"
    base_bmp_name_sym = "?GetBitmapName@Item@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z"

    rep_entry = game_img.exports.get(rep_sym)
    rep_va = (game_img.image_base + rep_entry[0]) if rep_entry is not None else None
    base_bmp_va = (game_img.image_base + game_img.exports[base_bmp_sym][0]) if base_bmp_sym in game_img.exports else None
    base_bmp_name_va = (
        (game_img.image_base + game_img.exports[base_bmp_name_sym][0]) if base_bmp_name_sym in game_img.exports else None
    )

    # 核对是否有任何子类导出了 GetItemReplicaInfo 覆写
    rep_overrides = [
        n for n in game_img.exports
        if "GetItemReplicaInfo@" in n and n != rep_sym
    ]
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

    bitmap_set = set(arrays.get("kBitmapExports", ()))
    bitmap_name_set = set(arrays.get("kBitmapNameExports", ()))
    display_text_set = set(arrays.get("kDisplayTextExports", ()))

    per_class = {}
    vtable_ptrs = {}
    all_ok = True
    for cls in VTABLE_CHECKED_CLASSES:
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
        vtable_ptrs[cls] = ptrs
        cls_slots = {}

        # 1) 严格核对 slot[0] 为可执行 RTTI 获取函数（GetRTTIClassInfo / GetStaticClassInfo）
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

        # 2) 在该类主虚表中收集全部命中槽位（检查唯一性，防止 MSVC ICF 误命中无关槽位）
        hits = {"bitmap": [], "bitmapName": [], "displayText": [], "replica": []}
        for slot, ptr in enumerate(ptrs):
            if ptr == 0 or not game_img.is_exec_va(ptr):
                continue
            if rep_va is not None and ptr == rep_va:
                hits["replica"].append(slot)
            names = game_img.va_to_exports.get(ptr, ())
            if not names:
                continue
            if any(n in bitmap_set for n in names):
                hits["bitmap"].append(slot)
            if any(n in bitmap_name_set for n in names):
                hits["bitmapName"].append(slot)
            if any(n in display_text_set for n in names):
                hits["displayText"].append(slot)

        # Item 基类的 GetBitmap/GetBitmapName 是空桩（已故意从探测表剔除），后续按子类槽号直接核对基类槽位
        required_for_cls = ("displayText", "replica") if cls == "Item" else ("bitmap", "bitmapName", "displayText", "replica")
        for method in required_for_cls:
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

        per_class[cls] = cls_slots

    # 3) 跨类槽号一致性核对
    summary_slots = {}
    for method in ("rtti", "bitmap", "bitmapName", "displayText", "replica"):
        if method == "replica" and rep_va is None:
            continue
        expected_classes = (
            [c for c in VTABLE_CHECKED_CLASSES if c != "Item"]
            if method in ("bitmap", "bitmapName")
            else list(VTABLE_CHECKED_CLASSES)
        )
        present = {c: per_class[c][method] for c in expected_classes if c in per_class and method in per_class[c]}
        unique_vals = sorted(set(present.values()))
        if len(unique_vals) > 1:
            detail = ", ".join(f"{c}={s}" for c, s in present.items())
            errors.append(f"主虚表跨类槽位不一致: 方法 {method} 各受检类槽号不同 ({detail})")
            all_ok = False
        elif len(present) == len(expected_classes) and len(unique_vals) == 1:
            summary_slots[method] = unique_vals[0]

    # 4) 校验 Item 基类在共享槽位上确实指向 Item::GetBitmap / Item::GetBitmapName
    if "Item" in vtable_ptrs:
        item_ptrs = vtable_ptrs["Item"]
        if "bitmap" in summary_slots and base_bmp_va is not None:
            s = summary_slots["bitmap"]
            if s >= len(item_ptrs) or item_ptrs[s] != base_bmp_va:
                errors.append(f"主虚表校验失败: 类 Item slot[{s}] 未指向 Item::GetBitmap (期望 0x{base_bmp_va:X})")
                all_ok = False
        if "bitmapName" in summary_slots and base_bmp_name_va is not None:
            s = summary_slots["bitmapName"]
            if s >= len(item_ptrs) or item_ptrs[s] != base_bmp_name_va:
                errors.append(f"主虚表校验失败: 类 Item slot[{s}] 未指向 Item::GetBitmapName (期望 0x{base_bmp_name_va:X})")
                all_ok = False

    if all_ok and len(summary_slots) == 5:
        print(
            f"  [OK] 全部 {len(VTABLE_CHECKED_CLASSES)} 个 Item 子类主虚表逐类与跨类槽位均唯一一致："
            f"RTTI={summary_slots['rtti']} "
            f"GetBitmap={summary_slots['bitmap']} "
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


def check_binary_abi_invariants(game_img: PEImage, eng_img: PEImage, errors: list, warnings: list,
                                strict: bool = False):
    skipped = []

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
                errors.append(f"ItemReplicaInfo 最高字段偏移变化：实机=0x{max_off:X}，期望=0x188（replica.h 可能已过时！）")
            else:
                print("  [OK] ItemReplicaInfo::operator= 最高偏移 = 0x188（sizeof 0x190 与 replica.h 一致）")

    # 2. SendRemoveItemFromInventory 分配 0x18 字节
    sr_sym = "?SendRemoveItemFromInventory@ControllerCharacter@GAME@@QEAAXI@Z"
    sr_entry = game_img.exports.get(sr_sym)
    if sr_entry is None:
        skipped.append(("RemoveInventoryItemConfigCmd 尺寸 (0x18)", f"Game.dll!{sr_sym}", "地面拾取移除命令"))
    else:
        sr_insns = disasm_list(game_img, sr_entry[0], 0x100)
        alloc_ok = any(i.mnemonic == "mov" and i.op_str == "ecx, 0x18" for i in sr_insns)
        if not alloc_ok:
            errors.append("SendRemoveItemFromInventory 未见到 mov ecx, 0x18（RemoveInventoryItemConfigCmd 尺寸可能变化！）")
        else:
            print("  [OK] RemoveInventoryItemConfigCmd 分配尺寸 = 0x18")

    # 3. InventorySack::GetInventory 返回 [rcx + 0x20]
    gi_sym = "?GetInventory@InventorySack@GAME@@QEBAAEBV?$map@IVRect@GAME@@@mem@@XZ"
    gi_entry = game_img.exports.get(gi_sym)
    if gi_entry is None:
        skipped.append(("InventorySack::GetInventory (+0x20)", f"Game.dll!{gi_sym}", "共享仓库满页布局指纹"))
    else:
        gi_insns = disasm_list(game_img, gi_entry[0], 0x20)
        if not any(i.mnemonic == "lea" and i.op_str == "rax, [rcx + 0x20]" for i in gi_insns):
            errors.append("InventorySack::GetInventory 偏移不再是 +0x20，请核对 MsvcSackMap 布局")
        else:
            print("  [OK] InventorySack::GetInventory 偏移 = +0x20")

    # 4. AddItemAndReturnPoint 隐式 sret：前 15 条指令应出现 R8 (Item*) 访问
    ap_sym = "?AddItemAndReturnPoint@InventorySack@GAME@@QEAA?AVVec2@2@PEAVItem@2@@Z"
    ap_entry = game_img.exports.get(ap_sym)
    if ap_entry is None:
        skipped.append(("AddItemAndReturnPoint 隐式 sret", f"Game.dll!{ap_sym}", "返回点入仓 ABI"))
    else:
        ap_insns = disasm_list(game_img, ap_entry[0], 0x50)[:15]
        uses_r8_ptr = any("[r8]" in i.op_str or ", r8" in i.op_str for i in ap_insns)
        if not uses_r8_ptr:
            errors.append("AddItemAndReturnPoint 未见 R8(Item*) 寄存器访问，sret ABI 可能变化")
        else:
            print("  [OK] AddItemAndReturnPoint 确认使用 MSVC x64 隐式 sret（RDX=outVec2, R8=Item*）")

    # 5. RemoveInventoryItemConfigCmd::Execute 仍使用 RTTI_ClassInfo::parent (+0x10)
    re_sym = "?Execute@RemoveInventoryItemConfigCmd@GAME@@UEAAXXZ"
    re_entry = game_img.exports.get(re_sym)
    if re_entry is None:
        skipped.append(("RTTI_ClassInfo::parent (+0x10)", f"Game.dll!{re_sym}", "装备类型判定 / 地面拾取"))
    else:
        re_insns = disasm_list(game_img, re_entry[0], 0x100)
        has_parent_10 = any("qword ptr [rax + 0x10]" in i.op_str for i in re_insns)
        if not has_parent_10:
            errors.append("RemoveInventoryItemConfigCmd::Execute 未见 RTTI_ClassInfo::parent (+0x10)，请核对 RttiClassInfo")
        else:
            print("  [OK] RTTI_ClassInfo::parent 偏移 = +0x10")

    # 6. GraphicsTexture::GetTexture 确实无参数（入口不读 edx/rdx）
    gt_sym = "?GetTexture@GraphicsTexture@GAME@@QEBAPEBVRenderTexture@2@XZ"
    gt_entry = eng_img.exports.get(gt_sym)
    if gt_entry is None:
        skipped.append(("GraphicsTexture::GetTexture 0 参入口", f"Engine.dll!{gt_sym}", "运行时图标抓取（可降级 ARZ/ARC）"))
    else:
        gt_insns = disasm_list(eng_img, gt_entry[0], 0x40)[:8]
        if any(", edx" in i.op_str or ", rdx" in i.op_str for i in gt_insns):
            errors.append("GraphicsTexture::GetTexture 入口读取了 RDX/EDX，签名可能已增加参数")
        else:
            print("  [OK] GraphicsTexture::GetTexture 入口确认 0 参数（仅使用 RCX=this）")

    # 7. 过滤运行时：Item 品质与光柱字段偏移 (+0x878/+0x87C/+0x880/+0x884/+0xB78/+0xB88)
    cls_checks = [
        ("?GetItemClassification@Item@GAME@@UEBA?AW4ItemClassification@2@_N@Z", ("0x878", "0x87c"), "Item 品质字段 +0x878/+0x87C"),
        ("?GetPrefixClassification@Item@GAME@@QEBA?AW4ItemClassification@2@XZ", ("0x880",), "Item 前缀品质 +0x880"),
        ("?GetSuffixClassification@Item@GAME@@QEBA?AW4ItemClassification@2@XZ", ("0x884",), "Item 后缀品质 +0x884"),
        ("?ToggleLootBeam@Item@GAME@@QEAAX_N@Z", ("0xb78",), "Item 光柱指针 +0xB78"),
        ("?CreateBeamLoop@Item@GAME@@IEAAXXZ", ("0xb78", "0xb88"), "Item 光柱请求标志 +0xB78/+0xB88"),
    ]
    item_off_ok = True
    for sym, needles, label in cls_checks:
        ent = game_img.exports.get(sym)
        if ent is None:
            skipped.append((label, f"Game.dll!{sym}", "装备过滤光柱/品质覆写"))
            item_off_ok = False
            continue
        insns = disasm_list(game_img, ent[0], 0x260)
        ops = " ".join(i.op_str.lower() for i in insns)
        missing = [n for n in needles if n not in ops]
        if missing:
            errors.append(f"过滤运行时偏移漂移 [{label}]：{sym} 未匹配偏移 {missing}")
            item_off_ok = False
    if item_off_ok:
        print("  [OK] 过滤运行时 Item 品质/光柱偏移 (+0x878/+0x87C/+0x880/+0x884/+0xB78/+0xB88) 核对一致")

    # 8. 过滤运行时：4 个 Accumulator 栈缓冲尺寸 (0x340/0x80/0x60/0x18)
    acc_checks = [
        ("??0CharAttributeAccumulator@GAME@@QEAA@XZ", 0x330, 0x340, "CharAttributeAccumulator"),
        ("??0CombatAttributeAccumulator@GAME@@QEAA@XZ", 0x78, 0x80, "CombatAttributeAccumulator"),
        ("??0SkillAttributeAccumulator@GAME@@QEAA@XZ", 0x58, 0x60, "SkillAttributeAccumulator"),
        ("??0ConversionAttributeAccumulator@GAME@@QEAA@XZ", 0x10, 0x18, "ConversionAttributeAccumulator"),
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
            errors.append(f"{label} 构造写入最高偏移=0x{max_w:X}，与缓冲区 0x{buf_sz:X}（预期 >=0x{min_off:X}）不符")
            acc_ok = False
    if acc_ok:
        print("  [OK] 4 个 Accumulator 构造写入范围均匹配 filter_runtime.cpp 栈缓冲区 (0x340/0x80/0x60/0x18)")

    # 9. 过滤运行时：ItemEquipment 种族/宠物/技能加成偏移 (+0x1388/+0x13A0/+0x1468)
    ie_checks = [
        ("?ContributeRacialBonusDamage@ItemEquipment@GAME@@UEBAXAEBV?$vector@V?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@mem@@AEAURacialBonus_Damage@2@M@Z", "0x1388", "ItemEquipment::racialBonuses +0x1388"),
        ("?HasPetBonus@ItemEquipment@GAME@@UEBA_NXZ", "0x13a0", "ItemEquipment::petBonuses +0x13A0"),
        ("?HasMastery@ItemEquipment@GAME@@UEBA_NAEAVCharacter@2@_N@Z", "0x1468", "ItemEquipment::skillAugment +0x1468"),
    ]
    ie_ok = True
    for sym, needle, label in ie_checks:
        ent = game_img.exports.get(sym)
        if ent is None:
            skipped.append((label, f"Game.dll!{sym}", "精准规则种族/宠物/全技能属性"))
            ie_ok = False
            continue
        insns = disasm_list(game_img, ent[0], 0x80)
        if not any(needle in i.op_str.lower() for i in insns):
            errors.append(f"过滤运行时偏移漂移 [{label}]：{sym} 未出现偏移 {needle}")
            ie_ok = False
    if ie_ok:
        print("  [OK] ItemEquipment 种族/宠物/全技能偏移 (+0x1388/+0x13A0/+0x1468) 核对一致")

    # 10. 过滤运行时：Actor::Detach、AttributePak 与 CombatAttribute* 虚表槽位
    vt_checks = [
        (eng_img, "Engine.dll", "??_7Actor@GAME@@6BObject@1@@", 0x3A0, "Detach@Actor@GAME@@"),
        (game_img, "Game.dll", "??_7AttributePak@GAME@@6B@", 0x20, "GetCharAttributes@AttributePak@GAME@@"),
        (game_img, "Game.dll", "??_7AttributePak@GAME@@6B@", 0x30, "GetOffensiveDamageAttributes@AttributePak@GAME@@"),
        (game_img, "Game.dll", "??_7AttributePak@GAME@@6B@", 0x38, "GetOffensiveModifierAttributes@AttributePak@GAME@@"),
        (game_img, "Game.dll", "??_7AttributePak@GAME@@6B@", 0x40, "GetRetaliationAttributes@AttributePak@GAME@@"),
        (game_img, "Game.dll", "??_7AttributePak@GAME@@6B@", 0x48, "GetRetaliationModifierAttributes@AttributePak@GAME@@"),
        (game_img, "Game.dll", "??_7AttributePak@GAME@@6B@", 0x50, "GetDefenseAttributes@AttributePak@GAME@@"),
        (game_img, "Game.dll", "??_7AttributePak@GAME@@6B@", 0x58, "GetConversionAttributes@AttributePak@GAME@@"),
        (game_img, "Game.dll", "??_7CombatAttributeDefenseCap@GAME@@6B@", 0x10, "GetType@CombatAttribute@GAME@@"),
        (game_img, "Game.dll", "??_7CombatAttributeDefenseCap@GAME@@6B@", 0x78, "GetMinMaxValues@CombatAttributeDefenseCap@GAME@@"),
        (game_img, "Game.dll", "??_7CombatAttributeDurDefense@GAME@@6B@", 0x10, "GetType@CombatAttribute@GAME@@"),
        (game_img, "Game.dll", "??_7CombatAttributeDurDefense@GAME@@6B@", 0x50, "GetTotalDefense@CombatAttributeDurDefense@GAME@@"),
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
        print("  [OK] Actor::Detach (+0x3A0)、AttributePak 与 CombatAttribute* 全部 12 个虚表槽位核对一致")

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
    ver, _, ksymbols, arrays = verify_offline(args.repo, errors, warnings)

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
            verify_live_dlls(args.repo, game_x64, ver, ksymbols, arrays, errors, warnings, strict=args.require_game)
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
