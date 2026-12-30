#!/usr/bin/env python3
"""gen_opcodes.py — 从参考源机械提取 opcode 枚举/名称/opmodes 表 →
src/proto/opcodes_gen.inc（ADR-0007：指令集逐字节照抄，禁手抄错序）。

用法：tools/gen_opcodes.py [参考src目录]（默认取 tools/.refdir 里的参考源码，
先跑 tools/build_ref.sh）
重生成即校验：CI 手工跑，diff 非空即指令集漂移（对参考 luac 是破坏性变更）。
"""
import re
import sys
from pathlib import Path

if len(sys.argv) > 1:
    SRC = sys.argv[1]
else:
    ROOT = Path(__file__).resolve().parent.parent
    refdir = ROOT / "tools" / ".refdir"
    SRC = str(Path(refdir.read_text().strip()) / "src") if refdir.exists() else "../lua-5.5.1/src"

# 1) OpCode 枚举：lopcodes.h 的 typedef enum { OP_*, ... } OpCode;
h = open(f"{SRC}/lopcodes.h").read()
m = re.search(r"typedef enum \{(.*?)\} OpCode;", h, re.S)
assert m, "OpCode enum not found"
ops = re.findall(r"\b(OP_[A-Z0-9_]+)\b", m.group(1))
assert len(ops) == len(set(ops)) and ops[0] == "OP_MOVE"

# 2) 名称表：lopnames.h（5.5.1）或 lopcodes.c 的 opnames
try:
    names_src = open(f"{SRC}/lopnames.h").read()
except FileNotFoundError:
    names_src = open(f"{SRC}/lopcodes.c").read()
names = re.findall(r'"([A-Z0-9_]+)"', names_src)
assert len(names) == len(ops), f"names {len(names)} != ops {len(ops)}"
assert all(n == o[3:] for n, o in zip(names, ops)), "name/enum 错位"

# 3) opmodes：lopcodes.c 的 opmode(mm, ot, it, t, a, m) 表
c = open(f"{SRC}/lopcodes.c").read()
table = re.search(r"luaP_opmodes\[NUM_OPCODES\] = \{(.*?)\};", c, re.S).group(1)
rows = re.findall(r"opmode\((\d), (\d), (\d), (\d), (\d), (i[A-Za-z0-9]+)\)", table)
assert len(rows) == len(ops), f"opmodes {len(rows)} != ops {len(ops)}"
MODE = {"iABC": 0, "ivABC": 1, "iABx": 2, "iAsBx": 3, "iAx": 4, "isJ": 5}
enc = [(int(mm) << 7) | (int(ot) << 6) | (int(it) << 5) | (int(t) << 4) |
       (int(a) << 3) | MODE[md]
       for mm, ot, it, t, a, md in rows]

out = [
    "// 机械提取自 lopcodes.h/lopnames.h/lopcodes.c（tools/gen_opcodes.py）。",
    "// 指令集是差分对拍（第七张网）的规格：改动 = 对参考 luac 的破坏性变更。",
    "// NOLINTBEGIN",
    "enum OpCode : std::uint8_t {",
]
for i, o in enumerate(ops):
    out.append(f"  {o} = {i},")
out += [
    "};",
    f"inline constexpr int kNumOpcodes = {len(ops)};",
    "static_assert(kNumOpcodes == int(OpCode::OP_EXTRAARG) + 1);",
    "inline constexpr const char* const kOpNames[kNumOpcodes] = {",
    "  " + ", ".join(f'"{n}"' for n in names) + ",",
    "};",
    "// bits: 7=MM 6=OT 5=IT 4=test 3=setA 2..0=OpMode",
    "inline constexpr std::uint8_t kOpModes[kNumOpcodes] = {",
    "  " + ", ".join(str(v) for v in enc) + ",",
    "};",
    "// NOLINTEND",
]
open("src/proto/opcodes_gen.inc", "w").write("\n".join(out) + "\n")
print(f"opcodes_gen.inc: {len(ops)} opcodes")
