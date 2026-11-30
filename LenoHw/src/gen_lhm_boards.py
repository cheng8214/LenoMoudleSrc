#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gen_lhm_boards.py -- 从 LibreHardwareMonitor 自动生成「主板级」传感器命名表（hw_sio_boards.c）

为什么要生成而不是手抄：
  LHM 的通道名/电压分压比是 **主板厂商 × 主板型号 × SuperIO 芯片** 的三维表（几千行），
  手抄必然漏/错，而且上游会持续修正。这里机械抽取，后续只要重跑本脚本就能跟上上游。

输入（用 curl / Invoke-WebRequest 先下到临时目录）：
  SuperIOHardware.cs   Hardware/Motherboard/SuperIOHardware.cs
  Identification.cs    Hardware/Motherboard/Identification.cs
输出：
  hw_sio_boards.c（与本脚本同目录）

LHM 是 MPL-2.0；本文件只生成"数据"（寄存器通道名、分压比等事实性数据），
代码部分（解析/匹配）是我们自己写的，遵循同样思路但独立实现。

用法：
  python gen_lhm_boards.py <LHM 源码目录> [输出文件]
"""
import os
import re
import sys

SRC = sys.argv[1] if len(sys.argv) > 1 else r"D:\CLeno\LenoTemp\lhm"
OUT = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "hw_sio_boards.c")

# ---------------------------------------------------------------- 工具

def strip_literals(line):
    """去掉字符串字面量，避免里面的 { } 干扰括号计数"""
    out, i, n, in_str = [], 0, len(line), False
    while i < n:
        c = line[i]
        if in_str:
            if c == "\\":
                i += 2
                continue
            if c == '"':
                in_str = False
            i += 1
            continue
        if c == '"':
            in_str = True
            i += 1
            continue
        out.append(c)
        i += 1
    return "".join(out)


def brace_delta(line):
    s = strip_literals(line)
    return s.count("{") - s.count("}")


ENTRY_RE = re.compile(r'\b([vtfc])\.Add\(new (Voltage|Temperature|Fan|Control)\((.*)\)\);')
STR_RE = re.compile(r'"((?:[^"\\]|\\.)*)"')


def parse_args(argtext):
    """把 v.Add(new Voltage(...)) 的参数字符串拆成 token 列表"""
    parts, depth, cur, i, n, in_str = [], 0, [], 0, len(argtext), False
    while i < n:
        c = argtext[i]
        if in_str:
            cur.append(c)
            if c == "\\":
                cur.append(argtext[i + 1] if i + 1 < n else "")
                i += 2
                continue
            if c == '"':
                in_str = False
            i += 1
            continue
        if c == '"':
            in_str = True
            cur.append(c)
        elif c in "([{":
            depth += 1
            cur.append(c)
        elif c in ")]}":
            depth -= 1
            cur.append(c)
        elif c == "," and depth == 0:
            parts.append("".join(cur).strip())
            cur = []
        else:
            cur.append(c)
        i += 1
    if cur:
        parts.append("".join(cur).strip())
    return parts


def parse_float(tok):
    tok = tok.strip().rstrip("fF")
    try:
        return float(tok)
    except ValueError:
        return None


def parse_voltage(argtext):
    """Voltage(name, index[, hidden]) / Voltage(name, index, ri, rf[, vf][, hidden])"""
    parts = parse_args(argtext)
    m = STR_RE.search(parts[0]) if parts else None
    if not m:
        return None                      # 动态名字（"Voltage #" + i）⇒ 不是固定通道
    name = m.group(1)
    if len(parts) < 2:
        return None
    idx = parts[1].strip()
    if not idx.isdigit():
        return None
    idx = int(idx)
    ri, rf, vf, hidden = 0.0, 1.0, 0.0, 0
    rest = parts[2:]
    if rest and STR_RE.search(rest[0]):
        return None
    if rest and rest[0] in ("true", "false"):
        hidden = 1 if rest[0] == "true" else 0
        rest = rest[1:]
    elif len(rest) >= 2:
        ri = parse_float(rest[0])
        rf = parse_float(rest[1])
        if ri is None or rf is None:
            return None
        rest = rest[2:]
        if rest and parse_float(rest[0]) is not None:
            vf = parse_float(rest[0])
            rest = rest[1:]
        if rest and rest[0] in ("true", "false"):
            hidden = 1 if rest[0] == "true" else 0
    return (name, idx, ri, rf, vf, hidden)


def parse_chan(argtext):
    parts = parse_args(argtext)
    m = STR_RE.search(parts[0]) if parts else None
    if not m:
        return None
    name = m.group(1)
    if len(parts) < 2 or not parts[1].strip().isdigit():
        return None
    idx = int(parts[1].strip())
    if name.startswith("Temperature #") or name.startswith("Fan #"):
        return None                      # 通用名 ⇒ 不写表（界面按序号显示）
    return (name, idx)


# ---------------------------------------------------------------- 解析 SuperIOHardware.cs

def load(name):
    p = os.path.join(SRC, name)
    with open(p, encoding="utf-8-sig", errors="replace") as f:
        return f.read().splitlines()


def chip_to_func(lines):
    """switch (superIO.Chip) { case Chip.A: ... Func(...); break; } -> {chipName: funcName}"""
    mapping, pending, in_chip_switch = {}, [], False
    for raw in lines:
        s = strip_literals(raw).strip()
        if re.match(r"switch \(superIO\.Chip\)", s):
            in_chip_switch = True
            continue
        if not in_chip_switch:
            continue
        m = re.match(r"case Chip\.(\w+):", s)
        if m:
            pending.append(m.group(1))
            continue
        m = re.match(r"(\w+)\(", s)
        if m and pending and m.group(1) not in ("if", "for", "switch", "while", "return"):
            for c in pending:
                mapping[c] = m.group(1)
            pending = []
            continue
        if s.startswith("break;"):
            pending = []
            continue
    return mapping


def parse_config_blocks(lines, start_idx):
    """从 start_idx 处的函数体开始，按 (厂商, 型号) 收集 v/t/f 条目。
    返回 (blocks, end_idx)。blocks: {(mfr, model): {'v':[], 't':[], 'f':[]}}"""
    blocks = {}
    depth = 0
    started = False
    mfr_stack = []      # (depth, mfrName)
    model_stack = []    # (depth, modelName)
    cur_mfr = "*"
    cur_model = "*"

    def bucket():
        key = (cur_mfr, cur_model)
        return blocks.setdefault(key, {"v": [], "t": [], "f": []})

    i = start_idx
    while i < len(lines):
        raw = lines[i]
        s = strip_literals(raw)
        st = s.strip()
        if not started:
            if "{" in s:
                started = True
                depth += brace_delta(raw)
            i += 1
            continue

        # 先处理 case 标签（它们出现在 "{" 之前）
        m = re.match(r"case (Manufacturer\.(\w+))(?:\s+when model == Model\.(\w+))?:\s*$", st)
        if m:
            cur_mfr = m.group(2)
            cur_model = m.group(3) if m.group(3) else "*"
        else:
            m = re.match(r"case Manufacturer\.(\w+):", st)
            if m:
                cur_mfr = m.group(1)
                cur_model = "*"
            else:
                m = re.match(r"case Model\.(\w+):", st)
                if m:
                    cur_model = m.group(1)
                elif st == "default:":
                    # 最近的 switch 决定是"厂商默认"还是"型号默认"
                    if model_stack and model_stack[-1][0] == depth:
                        cur_model = "*"
                    elif mfr_stack and mfr_stack[-1][0] == depth:
                        cur_mfr = "*"
                        cur_model = "*"

        if re.match(r"switch \(manufacturer\)", st):
            mfr_stack.append((depth, cur_mfr))
        elif re.match(r"switch \(model\)", st):
            model_stack.append((depth, cur_model))

        # 注意：条目要在**未剥字符串**的原始行上匹配（strip_literals 会把通道名删掉）
        m = ENTRY_RE.search(raw.strip())
        if m:
            kind, cls, argtext = m.group(1), m.group(2), m.group(3)
            if cls == "Voltage":
                e = parse_voltage(argtext)
                if e:
                    bucket()["v"].append(e)
            elif cls == "Temperature":
                e = parse_chan(argtext)
                if e:
                    bucket()["t"].append(e)
            elif cls == "Fan":
                e = parse_chan(argtext)
                if e:
                    bucket()["f"].append(e)
            # Control 跳过（本模块不做调速）

        depth += brace_delta(raw)
        if started and depth <= 0:
            # 函数体结束
            return blocks, i + 1
        # 弹出离开作用域的 switch
        while mfr_stack and depth <= mfr_stack[-1][0]:
            mfr_stack.pop()
            if model_stack:
                model_stack.pop()
        while model_stack and depth <= model_stack[-1][0]:
            model_stack.pop()
        i += 1
    return blocks, i


def parse_superio(path_lines):
    chip2func = chip_to_func(path_lines)
    func2chips = {}
    for chip, fn in chip2func.items():
        func2chips.setdefault(fn, []).append(chip)

    boards = {}   # (chip, mfr, model) -> blocks
    for idx, raw in enumerate(path_lines):
        # 注意：GetIteConfigurationsA 的签名是跨行的（"(" 在下一行），所以参数部分可有可无
        m = re.match(r"\s*(?:private|internal)\s+static\s+void\s+(\w+)\s*(\(.*)?$", raw)
        if not m:
            continue
        fn = m.group(1)
        if fn not in func2chips:
            continue
        blocks, _ = parse_config_blocks(path_lines, idx)
        for chip in func2chips[fn]:
            for (mfr, model), data in blocks.items():
                if not (data["v"] or data["t"] or data["f"]):
                    continue
                boards.setdefault((chip, mfr, model), data)
    return boards


# ---------------------------------------------------------------- 解析 Identification.cs

def parse_identification(lines):
    mfr_pats = []    # (pat, mode, mfrName)  mode: 0=StartsWith 1=Equals 2=Contains
    model_pats = []  # (pat, mode, modelName)
    pending = []
    for raw in lines:
        s = raw.strip()
        m = re.match(r'case var _ when name\.(StartsWith|Equals|IndexOf)\("((?:[^"\\]|\\.)*)"', s)
        if m:
            mode = {"StartsWith": 0, "Equals": 1, "IndexOf": 2}[m.group(1)]
            pending.append((m.group(2), mode))
            continue
        m = re.match(r"return (Manufacturer|Model)\.(\w+);", s)
        if m and pending:
            kind, name = m.group(1), m.group(2)
            for pat, mode in pending:
                if kind == "Manufacturer":
                    mfr_pats.append((pat, mode, name))
                else:
                    model_pats.append((pat, mode, name))
            pending = []
    return mfr_pats, model_pats


# ---------------------------------------------------------------- 生成 C

def cstr(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def fnum(v):
    r = repr(float(v))
    return r if "." in r or "e" in r else r + ".0"


def main():
    sup = load("SuperIOHardware.cs")
    ident = load("Identification.cs")
    boards = parse_superio(sup)
    mfr_pats, model_pats = parse_identification(ident)

    # 清理：占位名（"Voltage #n"）不携带信息（LHM 自己也标 hidden）⇒ 丢掉，
    # 否则同一份默认表在 1000 多个板子上被复制，生成文件会膨胀到 2 MB。
    for data in boards.values():
        data["v"] = [e for e in data["v"] if not e[0].startswith("Voltage #")]

    mfr_names = sorted({m for (_, m, _) in boards if m != "*"})
    model_names = sorted({md for (_, _, md) in boards if md != "*"})
    mfr_id = {n: i for i, n in enumerate(mfr_names)}
    model_id = {n: i for i, n in enumerate(model_names)}

    out = []
    ap = out.append
    ap("/*")
    ap(" * hw_sio_boards.c -- 由 gen_lhm_boards.py 从 LibreHardwareMonitor 自动生成，勿手改")
    ap(" *")
    ap(" * 内容：主板级传感器命名表（温度/风扇通道名、电压通道名 + 分压比 Ri/Rf/Vf）。")
    ap(" *   LHM 的通道名/分压比是「主板厂商 × 主板型号」级的 —— 同一颗 IT8772E，")
    ap(" *   技嘉和华硕的通道含义完全不同，所以只能按板子查表，不能按芯片猜。")
    ap(" *   数据来源：LibreHardwareMonitor (MPL-2.0) SuperIOHardware.cs / Identification.cs。")
    ap(" *   重新生成：python gen_lhm_boards.py <LHM 源码目录>")
    ap(" */")
    ap('#include "hw_internal.h"')
    ap("#include <string.h>")
    ap("")
    ap("/* ---- 厂商枚举名（仅用于查表比对） ---- */")
    ap("static const char *const kMfrNames[] = {")
    for n in mfr_names:
        ap("    %s," % cstr(n))
    ap("};")
    ap("")
    ap("static const char *const kModelNames[] = {")
    for n in model_names:
        ap("    %s," % cstr(n))
    ap("};")
    ap("")

    # 计数
    nv = sum(len(b["v"]) for b in boards.values())
    nt = sum(len(b["t"]) for b in boards.values())
    nf = sum(len(b["f"]) for b in boards.values())
    ap("/* 共 %d 条板级配置：电压 %d 行 / 温度 %d 行 / 风扇 %d 行 */" % (len(boards), nv, nt, nf))
    ap("")

    ap("static const char *const kChipNames[] = {")
    chips = sorted({c for (c, _, _) in boards})
    for c in chips:
        ap("    %s," % cstr(c))
    ap("};")
    ap("")

    # 数据数组：内容相同的表只保留一份（默认表在几百块板子上重复，去重后文件小一个数量级）
    volt_pool, temp_pool, fan_pool = {}, {}, {}

    def pool_ref(pool, rows, prefix):
        key = tuple(rows)
        if key not in pool:
            pool[key] = "%s%d" % (prefix, len(pool))
        return pool[key]

    refs = {}
    for key, data in sorted(boards.items()):
        refs[key] = (
            pool_ref(volt_pool, data["v"], "kv_") if data["v"] else None,
            pool_ref(temp_pool, data["t"], "kt_") if data["t"] else None,
            pool_ref(fan_pool, data["f"], "kf_") if data["f"] else None,
        )

    for key, name in sorted(volt_pool.items(), key=lambda kv: kv[1]):
        ap("static const HwLhmVolt %s[] = {" % name)
        for (nm, idx, ri, rf, vf, hidden) in key:
            ap("    { %s, %d, %sf, %sf, %sf, %d }," % (cstr(nm), idx, fnum(ri), fnum(rf), fnum(vf), hidden))
        ap("};")
    for key, name in sorted(temp_pool.items(), key=lambda kv: kv[1]):
        ap("static const HwLhmChan %s[] = {" % name)
        for (nm, idx) in key:
            ap("    { %s, %d }," % (cstr(nm), idx))
        ap("};")
    for key, name in sorted(fan_pool.items(), key=lambda kv: kv[1]):
        ap("static const HwLhmChan %s[] = {" % name)
        for (nm, idx) in key:
            ap("    { %s, %d }," % (cstr(nm), idx))
        ap("};")

    ap("")
    ap("static const HwLhmBoard kBoards[] = {")
    for (chip, mfr, model), data in sorted(boards.items()):
        vr, tr, fr = refs[(chip, mfr, model)]
        v = "%s, %d" % (vr, len(data["v"])) if vr else "0, 0"
        t = "%s, %d" % (tr, len(data["t"])) if tr else "0, 0"
        f = "%s, %d" % (fr, len(data["f"])) if fr else "0, 0"
        ap("    { %s, %s, %s, %s, %s, %s }," % (
            cstr(chip),
            cstr(mfr) if mfr != "*" else "0",
            cstr(model) if model != "*" else "0",
            v, t, f))
    ap("};")
    ap("")

    # 匹配表
    ap("static const HwLhmPat kMfrPats[] = {")
    for pat, mode, name in mfr_pats:
        if name not in mfr_id:
            continue
        ap("    { %s, %d, %d }," % (cstr(pat), mode, mfr_id[name]))
    ap("};")
    ap("")
    ap("static const HwLhmPat kModelPats[] = {")
    for pat, mode, name in model_pats:
        if name not in model_id:
            continue
        ap("    { %s, %d, %d }," % (cstr(pat), mode, model_id[name]))
    ap("};")
    ap("")

    ap(r"""
/* ---- 匹配（照 LHM Identification 的口径：首个命中即用） ---- */

static int pat_match(const char *s, const HwLhmPat *p)
{
    size_t n = strlen(p->pat);
    if (!s || !*s) return 0;
    if (p->mode == 0) return _strnicmp(s, p->pat, n) == 0;
    if (p->mode == 1) return _stricmp(s, p->pat) == 0;
    return _strnicmp(s, p->pat, n) == 0 || strstr(s, p->pat) != 0;   /* Contains（惰性近似） */
}

static int resolve_mfr(const char *mfr)
{
    size_t i;
    if (!mfr || !*mfr) return -1;
    for (i = 0; i < sizeof(kMfrPats) / sizeof(kMfrPats[0]); i++)
        if (pat_match(mfr, &kMfrPats[i])) return kMfrPats[i].id;
    return -1;
}

static int resolve_model(const char *model)
{
    size_t i;
    if (!model || !*model) return -1;
    for (i = 0; i < sizeof(kModelPats) / sizeof(kModelPats[0]); i++)
        if (pat_match(model, &kModelPats[i])) return kModelPats[i].id;
    return -1;
}

/* 三级匹配：①(厂商,型号) ②(厂商,任意) ③(任意,型号) */
const HwLhmBoard *HwLhmFindBoard(const char *chipName, const char *smbiosMfr, const char *smbiosProd)
{
    int m, md, want;
    size_t i;
    if (!chipName || !*chipName) return 0;
    m  = resolve_mfr(smbiosMfr);
    md = resolve_model(smbiosProd);

    for (want = 0; want < 3; want++) {
        for (i = 0; i < sizeof(kBoards) / sizeof(kBoards[0]); i++) {
            const HwLhmBoard *b = &kBoards[i];
            if (strcmp(b->chip, chipName) != 0) continue;
            if (want == 0) {
                if (m < 0 || md < 0) continue;
                if (b->mfr && b->model && strcmp(b->mfr, kMfrNames[m]) == 0
                    && strcmp(b->model, kModelNames[md]) == 0) return b;
            } else if (want == 1) {
                if (m < 0 || !b->mfr || b->model) continue;
                if (strcmp(b->mfr, kMfrNames[m]) == 0) return b;
            } else {
                if (md < 0 || b->mfr) continue;
                if (b->model && strcmp(b->model, kModelNames[md]) == 0) return b;
            }
        }
    }
    return 0;
}
""")

    text = "\n".join(out) + "\n"
    with open(OUT, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print("wrote %s : %d boards, %d chips, %d mfr pats, %d model pats, %d KB"
          % (OUT, len(boards), len(chips), sum(1 for p in mfr_pats if p[2] in mfr_id),
             sum(1 for p in model_pats if p[2] in model_id), len(text) // 1024))


if __name__ == "__main__":
    main()
