#!/usr/bin/env python3
"""
GDIB 游戏本地 API / Hook / ABI 自动化校验工具（Vault-Only 精简零偏移版）。

功能：
1. 离线静态契约校验（不依赖本机安装游戏，CI 与本地均可运行）：
   - 校验 game-version.json 参考元数据结构与 src/game/abi/version_spec.h 布局常量
   - 通过 Windows dbghelp.dll 解码 kSymbols 全部 MSVC 修饰名，并逐条、逐参数位置与
     src/game/api.h 签名核对：
     * 成员函数隐式 this、静态/自由函数无 this、按值返回类/结构的隐式 sret 指针
     * 每个参数位置的寄存器 ABI 类别与位宽（ptr / bool / int16 / int32 / int64 / float / double）
     * 返回值 ABI 类别与数据导出标记
   - 校验 kSymbols 不残留硬编码回退 RVA（rva == 0）
   - 校验 src/ui/present.cpp 中 IDXGISwapChain1::Present1 typedef 与 hkPresent1 均为 4 参数且转发全部参数
   - 校验 src/proxy/d3dcompiler_43_exports.inc 严格包含 17 个唯一导出
2. 实机 DLL 校验（检测到本机 x64 游戏目录或显式传入 --game-dir 时自动运行）：
   - 汇报 Game.dll / Engine.dll 的字节数、PE TimeDateStamp 与 Steam 构建号（仅信息提示，不做强阻断）
   - 核对 kSymbols 全部游戏/引擎符号、steam_api64.dll 云存档符号是否存在且落于正确节区
   - 任意符号缺失时，自动按“方法名@类名”或 Steam 接口版本前缀搜索新 DLL 导出表，给出候选替换建议
   - 校验 ItemEquipment 主虚表锚点与全部 Item 族主虚表（??_7<Cls>@GAME@@6BObject@1@@）中
     GetUIDisplayText 与 GetItemReplicaInfo 的唯一命中与跨类槽位一致性
   - 反汇编级公共交换结构与派发链验证（ItemReplicaInfo 0x190 布局、GameTextLine 64B 步长与 2 钩子地面拾取链）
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
    if not s or s.endswith(("*", "&", ">")):
        return s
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
    layout = {}
    for m in re.finditer(r"static\s+constexpr\s+(?:size_t|int)\s+(\w+)\s*=\s*(0x[0-9A-Fa-f]+|\d+)\s*;", src):
        layout[m.group(1)] = int(m.group(2), 0)
    return layout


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

    return ksymbols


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
    layout = parse_version_spec_h(os.path.join(repo, "src/game/abi/version_spec.h"))
    ksymbols = parse_symbols_cpp(os.path.join(repo, "src/game/symbols.cpp"))
    api_fields, _ = parse_api_h(os.path.join(repo, "src/game/api.h"))

    # 1. game-version.json 参考元数据检查 + version_spec.h 零内部偏移布局检查
    for mod_name in ("Game.dll", "Engine.dll"):
        j = ver.get("modules", {}).get(mod_name)
        if not isinstance(j, dict) or set(j) != {"size", "peTimestamp"}:
            errors.append(f"game-version.json 缺少有效的 {mod_name} 参考指纹")
    for req_const in ("kItemVtableProbeMax",):
        if req_const not in layout:
            errors.append(f"src/game/abi/version_spec.h 缺少常量 {req_const}")
    print(f"  [OK] 参考基线 game-version.json ({ver['gameVersion']} build {ver['steamBuildId']})；version_spec.h 共 {len(layout)} 项公共常量（零内部偏移与栈命令尺寸）")

    # 2. kSymbols <-> api.h / symbols.cpp 逐参数 ABI 核对 + 零硬编码 RVA
    checked_sigs = 0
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
            if fkind != "fn":
                errors.append(f"函数符号绑定到了非函数指针字段: {fname} ({fret})")
                continue
            check_fn_sig_match(f"api().{fname}", fret, fargs, parsed, errors)
            checked_sigs += 1
        else:
            errors.append(f"未识别的符号槽位（无法核对签名）: {s['slot']} ({s['name']})")

    print(f"  [OK] 已逐条逐参数核对 {checked_sigs} 个游戏/引擎符号的 x64 MSVC ABI 签名（含隐式 this / sret / 参数位宽）且无硬编码 RVA")

    # 3. DXGI Present1 4 参数与转发校验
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

    # 4. d3dcompiler_43 代理 17 导出校验
    d3dc_inc = open(os.path.join(repo, "src/proxy/d3dcompiler_43_exports.inc"), encoding="utf-8").read()
    d3dc_names = re.findall(r"FORWARD\(\s*(\w+)\s*\)", d3dc_inc)
    if len(d3dc_names) != 17 or len(set(d3dc_names)) != 17:
        errors.append(f"src/proxy/d3dcompiler_43_exports.inc 必须包含 17 个唯一导出（当前 total={len(d3dc_names)} unique={len(set(d3dc_names))}）")
    else:
        print("  [OK] x64 d3dcompiler_43.dll 代理转发导出 = 17（无重复）")

    return ver, ksymbols, layout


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


def report_steam_build_id(game_x64: str, ref_build: int):
    steamapps = os.path.abspath(os.path.join(game_x64, "..", "..", ".."))
    acf = os.path.join(steamapps, "appmanifest_219990.acf")
    if not os.path.isfile(acf):
        return
    txt = open(acf, encoding="utf-8", errors="ignore").read()
    m = re.search(r'"buildid"\s+"(\d+)"', txt)
    if not m:
        return
    actual_build = int(m.group(1))
    if actual_build == ref_build:
        print(f"  [INFO] Steam buildid = {actual_build}（与参考基线一致）")
    else:
        print(f"  [INFO] Steam buildid = {actual_build}（参考基线={ref_build}；跨热修由导出符号与 ABI 校验保障）")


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

    # 1. 仅记录本机模块指纹与 Steam 构建号（不做 PE 强阻断，验证跨版本 ABI 兼容性）
    report_steam_build_id(game_x64, int(ver["steamBuildId"]))
    for mod_name in ("Game.dll", "Engine.dll"):
        img = mods[mod_name]
        print(f"  [INFO] {mod_name}: size={img.size} stamp=0x{img.timestamp:08X}")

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

    # 3. steam_api64.dll 云存档符号核对（扁平导出 + 版本化工厂前缀自动发现）
    game_img = mods["Game.dll"]
    sc_src = open(os.path.join(repo, "src/platform/steam_cloud.cpp"), encoding="utf-8").read()
    sc_syms = re.findall(r'\bload<[^>]+>\(steam,\s*"([^"]+)"\)', sc_src)
    sc_prefixes = re.findall(r'\bloadVersioned<[^>]+>\(steam,\s*"([^"]+)"\)', sc_src)
    steam_img = mods["steam_api64.dll"]
    sc_missing = 0
    matched_versioned = []
    for pfx in sc_prefixes:
        cands = sorted(n for n in steam_img.exports if re.match(r"^" + re.escape(pfx) + r"\d+$", n))
        if not cands:
            sc_missing += 1
            errors.append(f"steam_api64.dll 未匹配到版本化工厂前缀: {pfx}*")
        else:
            matched_versioned.append(cands[-1])
    for sym in sc_syms:
        if sym not in steam_img.exports:
            sc_missing += 1
            errors.append(f"steam_api64.dll 缺失符号: {sym}")
            for cm, _ in suggest_candidates(steam_img, sym):
                print(f"  [候选] steam_api64.dll!{cm}")
    if sc_missing == 0:
        print(f"  [OK] steam_api64.dll 云存档导出齐全（{len(sc_syms)} 扁平 + {len(matched_versioned)} 版本化自动匹配: {', '.join(matched_versioned)}）")

    # 4. ItemEquipment 锚点与全物品族主虚表一致校验 + 反汇编级公共交换结构校验
    check_vtable_invariants(game_img, layout, errors)
    if HAS_CAPSTONE:
        check_binary_abi_invariants(game_img, errors, warnings, strict=strict)
    else:
        msg = "未安装 Python capstone，无法执行公共交换结构与命令尺寸反汇编检查"
        if strict:
            errors.append(f"严格模式（--require-game）禁止跳过关键检查：{msg}")
        else:
            warnings.append(f"{msg}（非严格模式已跳过，大版本验证前请安装 capstone）")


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
    probe_max = int(layout.get("kItemVtableProbeMax", 200))

    rep_entry = game_img.exports.get(rep_sym)
    rep_va = (game_img.image_base + rep_entry[0]) if rep_entry is not None else None
    ie_dt_va = (game_img.image_base + game_img.exports[ie_dt_sym][0]) if ie_dt_sym in game_img.exports else None

    # 核对是否有任何子类导出了 GetItemReplicaInfo 覆写
    rep_overrides = [n for n in game_img.exports if "GetItemReplicaInfo@" in n and n != rep_sym]
    if rep_overrides:
        errors.append(f"检测到 Item 子类覆写了 GetItemReplicaInfo（当前直接调用基类实现，需改为虚表分发）: {rep_overrides}")

    # 从 PE 自动收集全部 GetUIDisplayText 导出名，供全物品族交叉验证
    dt_set = {
        n for n in game_img.exports
        if n.startswith("?GetUIDisplayText@")
        and n.endswith("UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z")
    }

    # 1) 校验 ItemEquipment 主虚表锚点（与运行时 symbols.cpp::resolveSymbols 逻辑完全一致）
    ie_vt_sym = "??_7ItemEquipment@GAME@@6BObject@1@@"
    ie_vt_ent = game_img.exports.get(ie_vt_sym)
    anchor_dt_slot = None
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
            if len(dt_hits) == 1:
                anchor_dt_slot = dt_hits[0]
            else:
                errors.append(f"ItemEquipment 主虚表锚定失败: GetUIDisplayText 在前 {ie_slots} 槽命中 {dt_hits}（疑似缺失或 ICF 碰撞）")

    # 2) 校验 6 个代表类 + PE 中自动发现的全部 Item 族主虚表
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

        hits = {"displayText": [], "replica": []}
        for slot, ptr in enumerate(ptrs):
            if ptr == 0 or not game_img.is_exec_va(ptr):
                continue
            if rep_va is not None and ptr == rep_va:
                hits["replica"].append(slot)
            names = game_img.va_to_exports.get(ptr, ())
            if any(n in dt_set for n in names):
                hits["displayText"].append(slot)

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

        per_class[cls] = cls_slots

    summary_slots = {}
    for method in ("displayText", "replica"):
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

    if all_ok and len(summary_slots) == 2:
        print(
            f"  [OK] ItemEquipment 主虚表锚点与全部 {len(discovered_classes)} 个 Item 族主虚表完全一致："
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


def check_binary_abi_invariants(game_img: PEImage, errors: list, warnings: list,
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
                errors.append(f"ItemReplicaInfo 最高字段偏移变化：实机=0x{max_off:X}，期望=0x188（msvc_abi.h 可能已过时！）")
            else:
                print("  [OK] ItemReplicaInfo::operator= 最高偏移 = 0x188（sizeof 0x190 与 msvc_abi.h 一致）")

    # 2. ItemReplicaInfo::WriteProperties 18 个持久字段精确偏移核对（拦截结构体中间插字段/重排）
    wp_sym = "?WriteProperties@ItemReplicaInfo@GAME@@QEBAXAEAVCheckedWriter@2@@Z"
    wp_entry = game_img.exports.get(wp_sym)
    expected_wp_offs = [
        0x008, 0x028, 0x048, 0x070, 0x100, 0x068,
        0x090, 0x0B0, 0x0D0, 0x0D8, 0x0F8, 0x0FC,
        0x120, 0x140, 0x160, 0x178, 0x180, 0x17C,
    ]
    if wp_entry is None:
        skipped.append(("ItemReplicaInfo::WriteProperties 18 字段偏移", f"Game.dll!{wp_sym}", "装备持久字段布局核对"))
    else:
        wp_insns = disasm_list(game_img, wp_entry[0], 0x200)
        actual_offs = []
        for i in wp_insns:
            if i.mnemonic in ("lea", "mov"):
                m = re.match(r"^(?:rdx|edx),\s*(?:dword ptr\s+)?\[(?:rcx|rbx)\s*\+\s*(0x[0-9a-fA-F]+|\d+)\]$", i.op_str.lower())
                if m:
                    actual_offs.append(int(m.group(1), 0))
            if i.mnemonic in ("ret", "jmp"):
                break
        if actual_offs != expected_wp_offs:
            errors.append(
                f"ItemReplicaInfo::WriteProperties 持久字段偏移变化：\n"
                f"    期望={[hex(x) for x in expected_wp_offs]}\n"
                f"    实机={[hex(x) for x in actual_offs]}"
            )
        else:
            print(f"  [OK] ItemReplicaInfo::WriteProperties 全部 {len(actual_offs)} 个持久字段偏移与 msvc_abi.h 精确一致")

    # 3. GameTextLine 布局与步长 0x40 (64B) 反汇编核对（通过 Item::GetUIGameDescription -> push_back）
    gd_sym = "?GetUIGameDescription@Item@GAME@@UEBAXAEAV?$vector@UGameTextLine@GAME@@@mem@@@Z"
    gd_entry = game_img.exports.get(gd_sym)
    if gd_entry is None:
        skipped.append(("GameTextLine 步长 (0x40) 与字段偏移", f"Game.dll!{gd_sym}", "装备本地化描述读取"))
    else:
        gd_insns = disasm_list(game_img, gd_entry[0], 0x300)
        push_rva = None
        for idx in range(1, len(gd_insns)):
            if gd_insns[idx].mnemonic == "call" and gd_insns[idx].op_str.startswith("0x") and \
               gd_insns[idx - 1].mnemonic == "mov" and gd_insns[idx - 1].op_str.lower() == "rcx, r15":
                push_rva = int(gd_insns[idx].op_str, 16) - game_img.image_base
                break
        if push_rva is None:
            report_uncertain("Item::GetUIGameDescription 未匹配到 vector<GameTextLine>::push_back 调用，无法自动确认 GameTextLine 步长")
        else:
            pb_insns = disasm_list(game_img, push_rva, 0x100)
            pb_ops = " ".join(i.op_str.lower() for i in pb_insns)
            stride_ok = ("0xffffffffffffffc0" in pb_ops) or (", 0x40" in pb_ops)
            fields_ok = all(tok in pb_ops for tok in ("+ 8]", "+ 0x28]", "+ 0x30]"))
            if not (stride_ok and fields_ok):
                errors.append(f"GameTextLine 步长或字段偏移疑似变化（stride_ok={stride_ok} fields_ok={fields_ok}）")
            else:
                print("  [OK] GameTextLine 步长 = 0x40 (64B) 且核心字段 (+0x08/+0x28/+0x30) 与 msvc_abi.h 一致")

    # 4. CharPickUpConfigCmd::Execute 进包前直存不变量：验证 Player 主虚表包含 GiveItemToCharacter 且 Execute 通过该槽派发
    pu_sym = "?Execute@CharPickUpConfigCmd@GAME@@UEAAXXZ"
    gi_sym = "?GiveItemToCharacter@Player@GAME@@UEAAXPEAVItem@2@_N1@Z"
    pl_vt_sym = "??_7Player@GAME@@6BObject@1@@"
    pu_entry = game_img.exports.get(pu_sym)
    gi_entry = game_img.exports.get(gi_sym)
    pl_vt_entry = game_img.exports.get(pl_vt_sym)
    if pu_entry is None or gi_entry is None or pl_vt_entry is None:
        skipped.append(("地面拾取 2 钩子派发链 (CharPickUpConfigCmd -> Player::GiveItemToCharacter)",
                        f"Game.dll!{pu_sym}", "单人地面拾取直存"))
    else:
        gi_va = game_img.image_base + gi_entry[0]
        vt_off = game_img.rva_to_off(pl_vt_entry[0])
        gi_slot_off = None
        if vt_off is not None:
            n_slots = min(256, (len(game_img.data) - vt_off) // 8)
            for s in range(n_slots):
                if struct.unpack_from("<Q", game_img.data, vt_off + s * 8)[0] == gi_va:
                    gi_slot_off = s * 8
                    break
        if gi_slot_off is None:
            errors.append("Player 主虚表中未找到 GiveItemToCharacter 槽位，2 钩子地面拾取链可能变更")
        else:
            pu_insns = disasm_list(game_img, pu_entry[0], 0x280)
            needle = f"qword ptr [rax + 0x{gi_slot_off:x}]"
            calls_gi = any(i.mnemonic == "call" and needle in i.op_str.lower() for i in pu_insns)
            if not calls_gi:
                errors.append(f"CharPickUpConfigCmd::Execute 未通过 Player 主虚表槽 +0x{gi_slot_off:X} 调用 GiveItemToCharacter")
            else:
                print(f"  [OK] 地面拾取 2 钩子链路核对一致：CharPickUpConfigCmd::Execute -> Player::GiveItemToCharacter (vtable+0x{gi_slot_off:X})")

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
    ap = argparse.ArgumentParser(description="GDIB 游戏本地 API / Hook / ABI 自动化校验工具（Vault-Only）")
    ap.add_argument("--repo", default=os.path.abspath(os.path.join(os.path.dirname(__file__), "..")))
    ap.add_argument("--game-dir", default="", help="Grim Dawn 根目录或 x64 子目录")
    ap.add_argument("--offline", action="store_true", help="仅运行离线静态 ABI 契约校验（不读取本机游戏 DLL）")
    ap.add_argument("--require-game", action="store_true", help="严格模式：必须找到本机游戏 DLL 且全部关键检查均实际执行")
    args = ap.parse_args(argv)

    if args.offline and args.require_game:
        print("FAIL  参数冲突：--offline 与 --require-game 互斥，禁止同时指定")
        return 2

    errors, warnings = [], []
    ver, ksymbols, layout = verify_offline(args.repo, errors, warnings)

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
