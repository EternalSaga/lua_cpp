#!/usr/bin/env python3
"""gapcheck.py —— 口子台账的**双向**机器核对（git:docs/长程计划-M6收尾与M8.md §1）。

台账本身（`gaps.json`）是给人看的；这个脚本的职责是**不许它腐烂**。判据两个方向
都要响，缺一个方向就会得到一份"永远正确"的台账——那和一条不可能失败的检查一样
有害（git:AGENTS.md §1.3）：

  ① **过期登记**：台账说"这里是个口子"，实际已经能用了（PLANNED 的活干完了没删、
     或 HOST 空壳被换成了真实现）⇒ 报。
  ② **未登记缺口**：本侧确实缺一个库符号，而台账里没有任何一行覆盖它 ⇒ 报。
     这一向的数据来自 `libsurface.py --json`（它自己扫参考的 luaL_Reg 表，
     不手维护列表，防漂移）。

三类口子的机器判据（`check` 字段）：

  absent  符号在本侧仍不存在（对 ② 的同一份数据核对）
  stub    符号存在但是空壳：**跑一段 Lua 探针**，输出必须匹配 `expect`
  none    眼下没有机器判据。必须写 `why-not-checkable`，且脚本会**数出来**——
          "没判据"是允许的，"悄悄没判据"不允许。

用法：gapcheck.py [--build=build] [--quiet]
退出码：0 = 台账与实际一致；1 = 有漂移（打印每一条）；2 = 台账/依赖本身坏了。
"""
import argparse
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
GAPS = os.path.join(HERE, "gaps.json")
KINDS = {"PLANNED", "HOST", "ASSET", "DIALECT"}
CHECKS = {"absent", "stub", "none"}


def libsurface_missing(build: str) -> dict:
    """{库: [缺的名字]}。数据源是参考的 luaL_Reg 表 + 本侧注册体的文本扫描。"""
    r = subprocess.run([sys.executable, os.path.join(HERE, "libsurface.py"),
                        "--json"], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"libsurface.py 失败：{r.stderr[:300]}")
    return {k: set(v["missing"]) for k, v in json.loads(r.stdout).items()}


def run_probe(chunk: str, build: str) -> str:
    """把台账里的**单行 chunk** 用 vmdriver 跑一遍，返回 stdout+stderr。

    探针自己 print（而不是 return）：这样"返回 0 个值"与"返回 nil"在输出上也
    分得开。解码走 latin-1 —— 空壳消息里可能有任意字节，text=True 的 utf-8
    解码会抛（与 negctl 的 run() 同一条理由）。
    """
    import tempfile

    drv = os.path.join(ROOT, build, "vmdriver")
    if not os.path.exists(drv):
        raise SystemExit(f"缺 {drv}（先 ./build.sh）")
    with tempfile.NamedTemporaryFile("w", suffix=".lua", delete=False,
                                     encoding="utf-8") as f:
        f.write(chunk + "\n")
        path = f.name
    try:
        r = subprocess.run([drv, path], capture_output=True, timeout=60)
    finally:
        os.unlink(path)
    dec = lambda b: b.decode("latin-1", errors="replace")  # noqa: E731
    return (dec(r.stdout) + dec(r.stderr)).rstrip("\n")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default="build")
    ap.add_argument("--gaps", default=GAPS,
                    help="换一份台账跑（负对照用：故意登记一条已经实现的符号，"
                         "必须报『过期登记』）")
    ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args()
    try:
        doc = json.load(open(a.gaps, encoding="utf-8"))
    except Exception as e:  # noqa: BLE001
        print(f"读不了 {a.gaps}：{e}")
        return 2
    gaps = doc["gaps"]
    missing = libsurface_missing(a.build)

    stale, unreg, unchecked, bad = [], [], [], []
    covered = {lib: set() for lib in missing}
    for g in gaps:
        kind = g.get("kind")
        if kind not in KINDS:
            bad.append(f"{g.get('id')}：kind={kind!r} 不是 {sorted(KINDS)}")
        if g.get("check") not in CHECKS:
            bad.append(f"{g.get('id')}：check={g.get('check')!r} 不是 {sorted(CHECKS)}")
        for req in ("id", "reason", "evidence"):
            if not g.get(req):
                bad.append(f"{g.get('id')}：缺 {req} 字段")
        if g.get("check") == "none" and not g.get("why-not-checkable"):
            bad.append(f"{g.get('id')}：check=none 但没写 why-not-checkable")
        if kind == "PLANNED" and not g.get("wave"):
            bad.append(f"{g.get('id')}：PLANNED 必须写 wave（哪个波次做）")
        lib = g.get("lib")
        if g.get("all_missing_for_lib"):
            if not lib:
                bad.append(f"{g.get('id')}：all_missing_for_lib 需要 lib")
            covered.setdefault(lib, set()).update(missing.get(lib, set()))
        for sym in g.get("symbols", []):
            covered.setdefault(lib, set()).add(sym)

    # ① 过期登记
    for g in gaps:
        lib = g.get("lib")
        for sym in g.get("symbols", []):
            if sym not in missing.get(lib, set()):
                if g["check"] == "absent":
                    stale.append(f"{g['id']}：{lib}.{sym} 本侧已存在，"
                                 f"但台账还登记为 {g['kind']}/absent ⇒ 删掉这一行")
                elif g["check"] == "stub":
                    # 空壳被换成真实现也是过期登记：探针必须还响
                    out = run_probe(g["probe"], a.build)
                    if not re.search(g["expect"], out):
                        stale.append(f"{g['id']}：{lib}.{sym} 的口子探针不再匹配 "
                                     f"{g['expect']!r}（实际 {out[:80]!r}）"
                                     f"⇒ 空壳被换成真实现，或消息改了")
        if g["check"] == "stub" and not g.get("symbols"):
            out = run_probe(g["probe"], a.build)
            if not re.search(g["expect"], out):
                stale.append(f"{g['id']}：口子探针不匹配 {g['expect']!r}"
                             f"（实际 {out[:80]!r}）")
        if g["check"] == "none":
            unchecked.append(g["id"])

    # ② 未登记缺口
    for lib, names in missing.items():
        for sym in sorted(names - covered.get(lib, set())):
            unreg.append(f"{lib}.{sym} 本侧没有，台账里也没有对应行")

    if not a.quiet:
        print(f"台账 {len(gaps)} 行；"
              f"过期登记 {len(stale)}；未登记缺口 {len(unreg)}；"
              f"无机器判据 {len(unchecked)}；字段问题 {len(bad)}")
        for tag, rows in (("字段问题", bad), ("过期登记", stale),
                          ("未登记缺口", unreg)):
            for r in rows:
                print(f"  ✗ {tag}：{r}")
        for gid in unchecked:
            print(f"  · 无判据（已说明原因）：{gid}")
    ok = not (stale or unreg or bad)
    if not a.quiet:
        print("== gapcheck: 台账与实际一致 ==" if ok
              else "== gapcheck: 台账腐烂了 ==")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
