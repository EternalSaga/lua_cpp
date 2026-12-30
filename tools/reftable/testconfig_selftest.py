#!/usr/bin/env python3
"""testconfig_selftest — 配置层自己的网（ADR-0014）。

为什么要有这个文件：配置层是"测试参数的单一入口"，它坏了不会让任何一条差分网
变红——它只会让网**跑错数量**，或者更糟：让 `testconfig.toml` 里的值静默不生效，
于是"我改了配置"和"什么都没改"看起来一模一样。这类工具在最坏的时候撒谎。

三条纪律：

1. **期望值的来源是"外部化之前的常量"，不是 `DEFAULTS` 自己**（git:AGENTS.md §8）。
   下面 `PRE_EXTERNALIZATION` 是手抄的历史常量表；如果 `DEFAULTS` 与它不一致，
   说明外部化的时候把某个数抄错了——而 `DEFAULTS` 与断言同源的话，这条网
   就只是实现的复述，永远绿（lex_tests L8d 的 46/45 现场）。
2. **每个正向断言配一条"机制缺席必挂"的负对照**（git:AGENTS.md §1.3）。`--negctl`
   档会逐个把解析规则摘掉（忽略 CLI / 忽略文件 / 关掉校验），断言对应的检查
   **必须变红**。没人抓到的就是盲区。
3. **可删除性是可验证的，不是口头承诺**。`src/`、`CMakeLists.txt` 里出现
   `testconfig` 就是耦合，直接判红。

用法：
    python3 tools/reftable/testconfig_selftest.py            # 跑全部检查
    python3 tools/reftable/testconfig_selftest.py --negctl   # 验负对照会响
"""
from __future__ import annotations

import copy
import os
import re
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE))

import testconfig  # noqa: E402
from testconfig import ConfigError, load_config, net_value, parse_seeds  # noqa: E402

# ---------------------------------------------------------------------------
# 外部化之前的常量（手抄，来源见每条注释）。**改配置默认值要同步改这里**，
# 否则这条网就退化成"实现的复述"。
# ---------------------------------------------------------------------------
PRE_EXTERNALIZATION = {
    "paths": {"build": "build", "build_asan": "build-asan"},
    "build": {"jobs": 8},                       # negctl 的 ninja -j8
    "nets": {
        # libdiff 家族：各网 run_net(...) 的 seeds_default/per_default/budget_s
        "basediff":   {"seeds": "1-1", "per": 0, "budget_s": 60.0},
        "dbgdiff":    {"seeds": "1-1", "per": 0, "budget_s": 60.0},
        "matchdiff":  {"seeds": "1-6", "per": 400, "budget_s": 180.0},
        "mathdiff":   {"seeds": "1-6", "per": 400, "budget_s": 120.0,
                       "official": 200},
        "namediff":   {"seeds": "1-6", "per": 200, "budget_s": 60.0},
        "packdiff":   {"seeds": "1-6", "per": 400, "budget_s": 120.0},
        "tablediff":  {"seeds": "1-6", "per": 200, "budget_s": 120.0},
        "utf8diff":   {"seeds": "1-6", "per": 300, "budget_s": 90.0},
        "weakdiff":   {"seeds": "1-1", "per": 0, "budget_s": 60.0},
        # 老网：环境变量名（已作废）的默认值
        "lexdiff":    {"seeds": "11,12,13", "per": 1500, "timeout_s": 300},
        "parsediff":  {"seeds": "31,32,33", "per": 1200, "timeout_s": 600},
        "codediff":   {"seeds": "7,8", "per": 150, "timeout_s": 120},
        "strdiff":    {"seeds": "5,17,23", "per": 800, "timeout_s": 120},
        "floatdiff":  {"seeds": "7", "per": 400, "timeout_s": 120},
        "difftest":   {"nlogs": 24, "seed": "5EED1234", "alt_seed": "ABCD0001",
                       "timeout_s": 60},
        "orderdiff":  {"seed": "0x55aa1234", "alt_seed": "0xdeadbeef",
                       "timeout_s": 600},
        "vmdiff":     {"seeds": "1-20", "per": 200, "timeout_s": 20},
        "dumpdiff":   {"sample_limit": 10},     # 原来写死 files[:10]
    },
    "negctl": {
        "seeds": "1-3", "per": 80,              # argparse 的 --seeds/--per 默认
        "jobs": 8,                              # 原来写死 "-j8"
        "build_timeout_s": 3600,
        "run_timeout_s": 1800,                  # 原来 run(timeout=1800)
        "baseline_min": 1024,                   # 原来 lo, hi = 1024, 8_000_000
        "baseline_max": 8_000_000,
        "baseline_step": 512,
        "coarse_start_div": 16,                 # need // 16
        "coarse_end_mul": 2,                    # need * 2
        "coarse_ratio": 1.25,
        "fine_lo": 0.7,
        "fine_hi": 1.15,
        "fine_step_div": 1024,                  # need // 1024
        "fine_step_min": 32,                    # max(32, ...)
        "fine_max": 400,
    },
    "memcap": {
        "seeds": "1-4", "per": 60, "timeout_s": 120,
        "baseline_min": 1024, "baseline_max": 8_000_000, "baseline_step": 512,
        "relax_offsets": [512, 2048, 8192, 32768, 131072, 524288, 2097152],
        "tight_offsets": [256, 512, 1024, 2048, 4096, 8192, 16384],
    },
    "triage": {"mem_mb": 2048, "timeout_s": 60, "ref_timeout_s": 90,
               "probe_timeout_s": 30},
}

# 判据的形状：这些词出现在配置键名里就说明"判据被做成了旋钮"。
CRITERION_WORDS = ("expected", "assert", "anchor", "mutation", "regex",
                   "pattern", "whitelist", "skip_fail", "tolerance")


def _walk_keys(node, prefix=""):
    if isinstance(node, dict):
        for k, v in node.items():
            p = f"{prefix}.{k}" if prefix else k
            yield p, v
            yield from _walk_keys(v, p)


# ---------------------------------------------------------------------------
# 检查项
# ---------------------------------------------------------------------------
def check_defaults_match_history():
    """`LUACPP_TESTCONFIG=off` ⇒ 生效值必须逐字等于外部化之前的常量。

    这是整张网最承重的一条：它保证"外部化"没有顺手改任何一个数。
    """
    cfg = load_config(enabled=False).effective()
    for section, want in PRE_EXTERNALIZATION["nets"].items():
        for key, val in want.items():
            got = cfg["nets"][section].get(key)
            assert got == val, f"nets.{section}.{key}: 生效 {got!r} ≠ 历史 {val!r}"
    for section in ("negctl", "memcap", "triage", "build"):
        for key, val in PRE_EXTERNALIZATION[section].items():
            got = cfg[section].get(key)
            assert got == val, f"{section}.{key}: 生效 {got!r} ≠ 历史 {val!r}"
    for key in ("build", "build_asan"):
        got = cfg["paths"][key]
        want = PRE_EXTERNALIZATION["paths"][key]
        assert got == want, f"paths.{key}: {got!r} ≠ {want!r}"


def check_toml_matches_history():
    """入库的 `testconfig.toml` 也不许改行为（它是文档，不是第二套常量）。

    有人把 toml 当"调参现场"随手改一个数，差分扇就少跑 10 倍而没人会注意到
    ——这条把它拦在提交前。真要调参就显式改，并且知道自己在改什么。
    """
    if not testconfig.DEFAULT_PATH.exists():
        return  # 文件被删 ⇒ 本来就该回 DEFAULTS，由上一条兜底
    cfg = load_config().effective()
    for section, want in PRE_EXTERNALIZATION["nets"].items():
        for key, val in want.items():
            got = cfg["nets"][section].get(key)
            assert got == val, (f"testconfig.toml 改了 nets.{section}.{key}："
                                f"{got!r} ≠ 历史 {val!r}")
    for section in ("negctl", "memcap", "triage"):
        for key, val in PRE_EXTERNALIZATION[section].items():
            got = cfg[section].get(key)
            assert got == val, (f"testconfig.toml 改了 {section}.{key}："
                                f"{got!r} ≠ 历史 {val!r}")


def check_toml_overrides_defaults():
    """文件里的值必须真的生效（否则"我改了配置"是一句空话）。"""
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "t.toml"
        p.write_text("""
schema = 1
[nets.vmdiff]
seeds = "41-44"
per = 7
[negctl]
per = 3
jobs = 1
""", encoding="utf-8")
        cfg = load_config(p)
        assert cfg.net("vmdiff")["seeds"] == "41-44", "文件里的 seeds 没生效"
        assert cfg.net("vmdiff")["per"] == 7, "文件里的 per 没生效"
        assert cfg.get("negctl.per") == 3, "文件里的 negctl.per 没生效"
        assert cfg.get("build.jobs") == 8, "没写的键不该变"
        # 部分表只覆盖写到的键，没写的仍来自 DEFAULTS
        assert cfg.net("vmdiff")["timeout_s"] == 20
        assert "vmdiff.seeds" in cfg.source("nets.vmdiff.seeds") or \
            cfg.source("nets.vmdiff.seeds").startswith("file:"), \
            "provenance 应指向文件"


def check_env_overrides_toml():
    """环境变量在 toml **之上**（老脚本靠它切构建目录，必须继续有效）。"""
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "t.toml"
        p.write_text('[paths]\nbuild = "from-toml"\n', encoding="utf-8")
        old = os.environ.get("LUACPP_BUILD")
        os.environ["LUACPP_BUILD"] = "from-env"
        try:
            cfg = load_config(p)
            assert cfg.get("paths.build") == "from-env", "env 没盖过 toml"
            assert cfg.source("paths.build") == "env:LUACPP_BUILD"
        finally:
            if old is None:
                del os.environ["LUACPP_BUILD"]
            else:
                os.environ["LUACPP_BUILD"] = old


def check_cli_overrides_env():
    """CLI 在最上层：`--seeds=` 必须压过环境变量与文件。"""
    old = os.environ.get("LEX_SEEDS")
    os.environ["LEX_SEEDS"] = "5,6"
    try:
        cfg = load_config(enabled=False)
        assert net_value(cfg, "lexdiff", "seeds", argv=[],
                         env=("LEX_SEEDS",)) == "5,6", "env 没生效"
        got = net_value(cfg, "lexdiff", "seeds", argv=["--seeds=9"],
                        env=("LEX_SEEDS",))
        assert got == "9", f"CLI 没压过 env（得到 {got!r}）"
        assert net_value(cfg, "lexdiff", "seeds", argv=[],
                         env=("LEX_SEEDS",), default="1") == "5,6"
    finally:
        if old is None:
            del os.environ["LEX_SEEDS"]
        else:
            os.environ["LEX_SEEDS"] = old


def check_unknown_key_rejected():
    """未知键必须报错：typo 掉的配置比没有配置更危险（它看着像生效了）。"""
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "t.toml"
        p.write_text('[nets.vmdiff]\nseedz = "1-20"\n', encoding="utf-8")
        try:
            load_config(p)
        except ConfigError:
            pass
        else:
            raise AssertionError("未知配置键被静默接受了")


def check_wrong_type_rejected():
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "t.toml"
        p.write_text('[nets.vmdiff]\nper = "200"\n', encoding="utf-8")
        try:
            load_config(p)
        except ConfigError:
            pass
        else:
            raise AssertionError("字符串塞进整数键没报错")


def check_missing_file_rejected():
    """显式 `--config=` 指一个不存在的文件必须报错（静默回退 = 白改）。"""
    try:
        load_config("/nonexistent/nope.toml")
    except ConfigError:
        pass
    else:
        raise AssertionError("显式指定的配置文件不存在却没报错")


def check_missing_toml_falls_back():
    """默认路径的 toml 不在 ⇒ 用 DEFAULTS 且**不报错**（文件是可选层）。"""
    with tempfile.TemporaryDirectory() as td:
        real = testconfig.DEFAULT_PATH
        testconfig.DEFAULT_PATH = Path(td) / "absent.toml"
        try:
            cfg = load_config()
            assert cfg.file_path is None or not cfg.file_path.exists()
            assert cfg.net("vmdiff")["per"] == \
                PRE_EXTERNALIZATION["nets"]["vmdiff"]["per"]
        finally:
            testconfig.DEFAULT_PATH = real


def check_disabled_switch():
    """`LUACPP_TESTCONFIG=off` ⇒ 连文件都不读（逃生阀本身要能验）。"""
    old = os.environ.get("LUACPP_TESTCONFIG")
    os.environ["LUACPP_TESTCONFIG"] = "off"
    try:
        cfg = load_config()
        assert cfg.file_path is None, "关掉配置层却还在读文件"
        assert cfg.net("vmdiff")["per"] == \
            PRE_EXTERNALIZATION["nets"]["vmdiff"]["per"]
    finally:
        if old is None:
            del os.environ["LUACPP_TESTCONFIG"]
        else:
            os.environ["LUACPP_TESTCONFIG"] = old


def check_probe_registry():
    """探针表必须自洽，且与 negctl 的 MUTATIONS 引用的名字**双向**对得上。

    写错一个字母 ⇒ `wanted` 匹配不到任何探针 ⇒ 那条变异"没有探针响应"，
    看起来像盲区，其实是配置残废。
    """
    import negctl

    cfg = load_config()
    names = [p["name"] for p in cfg.get("negctl.probes")]
    assert names, "探针注册表是空的"
    assert len(names) == len(set(names)), "探针名重复"
    known = set(names)
    for m in negctl.MUTATIONS:
        for key in ("probes", "blind"):
            for p in m.get(key, []):
                assert p in known, (f"变异 {m['name']} 的 {key} 引用了未登记的"
                                    f"探针 {p!r}")
    # 反向：注册表里挂一个 MUTATIONS 谁都不用的探针只是浪费，不算错；
    # 但 net 型探针指向不存在的网是硬错。
    nets = set(cfg.effective()["nets"])
    for p in cfg.get("negctl.probes"):
        if p["kind"] == "net":
            assert p["net"] in nets and p["net"] != "default", \
                f"探针 {p['name']} 指向不存在的网 {p.get('net')!r}"
        if p["kind"] == "exe":
            assert p.get("target"), f"exe 探针 {p['name']} 缺 target"


def check_probe_flags_match_negctl_shape():
    """探针的 flags 必须是 vmdriver 认识的开关（拼错的 flag 会被驱动忽略）。"""
    cfg = load_config()
    allowed = {"--gc-stress", "--inv-check", "--gc-gen", "--load-gc-stress",
               "--max-mem"}
    for p in cfg.get("negctl.probes"):
        for f in p.get("flags", []) + p.get("vmflags", []):
            name = f.split("=", 1)[0]
            assert name in allowed, (f"探针 {p['name']} 的 {f!r} 不在已知开关里："
                                     f"{sorted(allowed)}")


def check_no_criteria_configurable():
    """判据不许变成旋钮（git:AGENTS.md §1.3：给"把红改绿"开后门）。"""
    cfg = load_config(enabled=False).effective()
    for path, _ in _walk_keys(cfg):
        leaf = path.rsplit(".", 1)[-1].lower()
        for w in CRITERION_WORDS:
            assert w not in leaf, f"配置键 {path} 像是判据（含 {w!r}）"


def check_derived_values_not_persisted():
    """内存帽必须**相对基线现量**：配置里只许有偏移量，不许有绝对帽梯子。

    写死的梯子已经腐化过三次（memcap 松帽、negctl 紧帽、memcap 的 tight），
    方向还不固定——所以这条不是风格问题。
    """
    cfg = load_config(enabled=False).effective()
    for section in ("memcap", "negctl"):
        for key, val in cfg[section].items():
            if "cap" in key or "ladder" in key:
                raise AssertionError(f"{section}.{key} 像是绝对帽梯子")
        for key in ("relax_offsets", "tight_offsets"):
            if key in cfg[section]:
                assert all(isinstance(x, int) for x in cfg[section][key])
    # 基线边界必须是"区间"而不是"值"：真正的基线在运行时量。
    for section in ("memcap", "negctl"):
        assert cfg[section]["baseline_min"] < cfg[section]["baseline_max"]


def _scan_for_coupling(root: Path):
    """在 root 下搜生产/构建侧对配置层的引用。返回命中文件的相对路径。"""
    hits = []
    for rel in COUPLING_TARGETS:
        p = root / rel
        if p.is_file():
            targets = [p]
        elif p.is_dir():
            targets = [q for q in p.rglob("*") if q.is_file()]
        else:
            continue
        for q in targets:
            if q.suffix in {".o", ".a", ".so"}:
                continue
            try:
                text = q.read_text(encoding="utf-8")
            except (UnicodeDecodeError, OSError):
                continue
            if "testconfig" in text.lower():
                hits.append(str(q.relative_to(root)))
    return hits


# 会被装进发布版的文件/目录：这里出现 `testconfig` 就是删不掉的耦合。
COUPLING_TARGETS = ("src", "CMakeLists.txt", "build.sh", "tests",
                    "DIALECT.md")


def check_deletable():
    """可删除性（用户定的硬要求）：生产侧必须完全不认识配置层。

    判据不是"我觉得没引用"，是**可执行的搜索**：`src/`、`CMakeLists.txt`、
    `build.sh` 里出现 `testconfig` 就是耦合。
    """
    hits = _scan_for_coupling(ROOT)
    assert not hits, ("生产/构建侧引用了配置层，删不掉："
                      f"{hits[:8]}")


def _scan_build_for_negctl_macro(root: Path):
    """构建系统里有没有**定义变异开关**（`LUACPP_NEGCTL`）。

    判据是宏名，不是"negctl 这个字"。上一版扫的是裸词 `negctl`，结果它把
    `build.sh` 里一句指向 `./test.sh negctl` 的**注释**判成了违规——一条会因为
    无关文本变红的检查，教人去做的事是把它削弱，而不是去修真正的错。
    真正承重的是：**发布构建不许定义那个宏**（定义了变异分支才会进二进制）。
    """
    hits = []
    for name in ("CMakeLists.txt", "build.sh"):
        p = root / name
        if p.exists() and "LUACPP_NEGCTL" in p.read_text(encoding="utf-8"):
            hits.append(name)
    return hits


def check_gate_scanner_not_vacuous():
    """上面那个扫描器自己必须会响：造一份"build.sh 里定义了宏"的假树。

    没有这条，`_scan_build_for_negctl_macro` 与"搜错了词所以永远搜不到"无法区分
    （git:AGENTS.md §1.3）。这条尤其必要：它守的是"发布版零痕迹"，而它一旦空转，
    没有任何别的检查会发现。
    """
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / "CMakeLists.txt").write_text("# 无宏\n", encoding="utf-8")
        (root / "build.sh").write_text(
            "# 指向 ./test.sh negctl 的注释不算违规\n", encoding="utf-8")
        assert _scan_build_for_negctl_macro(root) == [], \
            "干净假树不该有命中（含裸词 negctl 的注释也不该命中）"
        (root / "build.sh").write_text(
            "cmake … -DCMAKE_CXX_FLAGS=-DLUACPP_NEGCTL\n", encoding="utf-8")
        hits = _scan_build_for_negctl_macro(root)
        assert hits == ["build.sh"], f"扫描器漏掉了 planted 的宏定义：{hits}"


def check_negctl_source_has_no_instrumentation():
    """源码必须保持干净：没有运行期插桩头/站点，且模块函数不能 inline 进探针。

    共享库变异工装的两个承重前提：
      1. `CMakeLists.txt` / `build.sh` 不再定义 `LUACPP_NEGCTL`，源码里没有
         `MUT(...)` 站点、也没有 `src/core/lua.negctl.h`；
      2. `.cppm` 里的普通函数**不许再写 `inline`**——否则 clang 会把函数体编进
         每个探针插件（或内联进插件），变异只重链 `liblua_core.so` 时探针仍在
         跑旧副本，读数变成"漏了"而不是"没生效"。`constexpr` 函数/变量与
         `inline namespace` 不在此列（constexpr 函数隐式 inline，不是变异靶）。
    """
    hits = _scan_build_for_negctl_macro(ROOT)
    assert not hits, (f"{hits} 里定义了 LUACPP_NEGCTL ⇒ 发布构建会带变异分支；"
                      "共享库工装不需要源码插桩开关")
    mech = ROOT / "src" / "core" / "lua.negctl.h"
    assert not mech.exists(), "插桩机制头 src/core/lua.negctl.h 应已删除"

    import re as _re
    offenders = []
    for q in (ROOT / "src").rglob("*"):
        if not q.is_file() or q.suffix not in {".cppm", ".cpp", ".h"}:
            continue
        t = q.read_text(encoding="utf-8")
        if _re.search(r"\bMUT\s*\(", t):
            offenders.append(f"{q.relative_to(ROOT)}: MUT(...) 站点")
        if q.suffix != ".cppm":
            continue
        for i, ln in enumerate(t.splitlines(), 1):
            m = _re.match(r"^\s*(?:\[\[[^\]]*\]\]\s*)*inline\b(.*)$", ln)
            if not m:
                continue
            rest = m.group(1).lstrip()
            if rest.startswith(("namespace", "constexpr")):
                continue
            head = _re.split(r"[=;]", rest, maxsplit=1)[0]
            if "(" in head:
                offenders.append(f"{q.relative_to(ROOT)}:{i}: inline 函数会把实现编进探针")
    assert not offenders, "共享库变异工装前提被破坏：\n  " + "\n  ".join(offenders[:20])


def check_scanner_not_vacuous():
    """耦合扫描器自己必须会响：造一份"src/ 里引用了 testconfig"的假树。

    没有这条，`check_deletable` 与"搜索写错了所以永远搜不到"无法区分
    （git:AGENTS.md §1.3：一个不可能失败的检查比没有检查更糟）。
    """
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / "src").mkdir()
        (root / "CMakeLists.txt").write_text("# 无引用\n", encoding="utf-8")
        assert _scan_for_coupling(root) == [], "干净假树不该有命中"
        (root / "src" / "lua.foo.cppm").write_text(
            "// #include \"testconfig.h\"\n", encoding="utf-8")
        hits = _scan_for_coupling(root)
        assert hits == [str(Path("src") / "lua.foo.cppm")], \
            f"扫描器漏掉了 planted 的耦合：{hits}"


# 指针文件的**代码级**读法。注释里提"tools/.refdir"是文档，不算耦合；
# `open(... ".refdir")` 才是绕过配置层且 import 就炸的写法。
POINTER_READ = re.compile(r"""open\([^)]*\.(?:refdir|testsdir)""")


def _scan_pointer_reads(dirpath: Path):
    return [q.name for q in sorted(dirpath.glob("*.py"))
            if q.name not in {"testconfig.py", "testconfig_selftest.py"}
            and POINTER_READ.search(q.read_text(encoding="utf-8"))]


def check_probe_validator_rejects_malformed():
    """`_validate_probes` 的契约逐条验：它是探针表唯一的守门人。

    为什么单独立一条：`check_probe_registry` 靠**自己**与 MUTATIONS 交叉核对，
    把 `_validate_probes` 整个摘掉它照样绿（负对照当场抓到的盲区）。所以配置层
    自己的校验必须有**直接**打它的检查，否则"配置校验"是装饰。
    """
    base = copy.deepcopy(testconfig.DEFAULTS)

    def validate(mutate):
        cfg = copy.deepcopy(base)
        cfg["negctl"]["probes"] = []
        mutate(cfg["negctl"]["probes"])
        testconfig._validate_probes(cfg)

    def expect_reject(label, mutate):
        try:
            validate(mutate)
        except ConfigError:
            return
        raise AssertionError(f"{label}：畸形探针条目被接受了")

    expect_reject("未知字段", lambda ps: ps.append(
        {"name": "x", "kind": "exe", "target": "gc_tests", "tagets": "y"}))
    expect_reject("缺 name", lambda ps: ps.append({"kind": "exe", "target": "t"}))
    expect_reject("kind 不认识", lambda ps: ps.append(
        {"name": "x", "kind": "sparkle"}))
    expect_reject("exe 缺 target", lambda ps: ps.append({"name": "x", "kind": "exe"}))
    expect_reject("driver 缺 corpus", lambda ps: ps.append(
        {"name": "x", "kind": "driver"}))
    expect_reject("net 不存在", lambda ps: ps.append(
        {"name": "x", "kind": "net", "net": "nope"}))
    expect_reject("net 写了 default", lambda ps: ps.append(
        {"name": "x", "kind": "net", "net": "default"}))
    expect_reject("探针名重复", lambda ps: (ps.append({"name": "d", "kind": "exe",
                                                      "target": "t"}),
                                            ps.append({"name": "d", "kind": "exe",
                                                       "target": "u"})))
    expect_reject("flags 不是字符串数组", lambda ps: ps.append(
        {"name": "x", "kind": "exe", "target": "t", "flags": "--gc-stress"}))
    expect_reject("env 不是字符串表", lambda ps: ps.append(
        {"name": "x", "kind": "exe", "target": "t", "env": {"A": 1}}))
    expect_reject("per 不是整数", lambda ps: ps.append(
        {"name": "x", "kind": "exe", "target": "t", "per": "80"}))
    # 正例：合法条目必须放行（否则上面十条"全报错"是假的）
    validate(lambda ps: ps.append({"name": "ok", "kind": "exe",
                                   "target": "gc_tests", "flags": ["--gc-gen"],
                                   "env": {"LUA_PATH": "x"}, "per": 10}))


def check_parallel_defaults_are_faithful():
    """并行默认值必须**保真**：libdiff 家族默认 `workers=1`。

    为什么这条要钉住：libdiff 的 `SLOW` 判据拿的是**每个种子的墙钟**，阈值按
    串行定；并行下墙钟因争抢变差 ⇒ 直接把一张网改成默认并行，会把"机器在忙"
    报成"本侧变慢"，而且是**判红**方向的红（看起来像发现了 bug）。
    所以开并行必须连带重定 `budget_s`，不能只改一个数。

    vmdiff 是**唯一**的例外，理由写在其配置项注释里：它没有墙钟类判据，
    只有每例 `timeout_s`，且用例之间零共享（一例一进程一 VM）。
    """
    cfg = load_config().effective()
    nets = cfg["nets"]
    assert nets["default"].get("workers", 1) == 1, \
        "nets.default.workers 不是 1：所有 libdiff 网被静默改成并行"
    parallel = sorted(n for n, v in nets.items()
                      if n != "default" and v.get("workers", 1) != 1)
    assert parallel == ["vmdiff"], (
        f"默认并行的网应当只有 vmdiff，实际 {parallel}；"
        "新增一张要连带重定 budget_s 并说明它没有墙钟类判据")


def check_nets_have_no_hardcoded_paths():
    """接了配置层的网不该再从模块级读指针文件（那会绕过配置且 import 就炸）。"""
    offenders = _scan_pointer_reads(HERE)
    assert not offenders, (f"这些文件还在直接读指针文件：{offenders}"
                           "（应走 cfg.refdir()/cfg.testsdir()）")


def check_pointer_scanner_not_vacuous():
    """上一条的扫描器必须会响：造一份直接读指针文件的假脚本。"""
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        (d / "clean.py").write_text(
            "# 注释里提 tools/.refdir 不算\nREFDIR = str(cfg.refdir())\n",
            encoding="utf-8")
        assert _scan_pointer_reads(d) == [], "干净假脚本不该命中"
        (d / "bad.py").write_text(
            'X = open(os.path.join(HERE, "..", ".refdir")).read()\n',
            encoding="utf-8")
        assert _scan_pointer_reads(d) == ["bad.py"], "扫描器漏掉了直接读法"


def check_parse_seeds():
    assert parse_seeds("1-3") == [1, 2, 3]
    assert parse_seeds("7") == [7]
    assert parse_seeds("11,12,13") == [11, 12, 13]
    assert parse_seeds("1-2,7") == [1, 2, 7]
    for bad in ("", "  ", "a-b", "3-1", "x"):
        try:
            parse_seeds(bad)
        except ConfigError:
            continue
        raise AssertionError(f"parse_seeds({bad!r}) 本该报错")


def check_digest_stable():
    """digest 必须只随生效值变（它是"这一轮跑的是什么配置"的指纹）。"""
    a = load_config(enabled=False).digest()
    b = load_config(enabled=False).digest()
    assert a == b, "同一份配置的 digest 不稳定"
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "t.toml"
        p.write_text('[nets.vmdiff]\nper = 999\n', encoding="utf-8")
        assert load_config(p).digest() != a, "改了值 digest 却没变"


CHECKS = [
    ("defaults == 历史常量", check_defaults_match_history),
    ("toml == 历史常量", check_toml_matches_history),
    ("文件覆盖默认值", check_toml_overrides_defaults),
    ("env 覆盖文件", check_env_overrides_toml),
    ("CLI 覆盖 env", check_cli_overrides_env),
    ("未知键报错", check_unknown_key_rejected),
    ("类型错误报错", check_wrong_type_rejected),
    ("显式文件缺失报错", check_missing_file_rejected),
    ("默认文件缺失回退", check_missing_toml_falls_back),
    ("LUACPP_TESTCONFIG=off", check_disabled_switch),
    ("探针注册表自洽", check_probe_registry),
    ("探针校验器契约", check_probe_validator_rejects_malformed),
    ("探针开关合法", check_probe_flags_match_negctl_shape),
    ("判据不可配", check_no_criteria_configurable),
    ("推导值不落盘", check_derived_values_not_persisted),
    ("生产侧零耦合", check_deletable),
    ("源码干净且无 inline 实现", check_negctl_source_has_no_instrumentation),
    ("门控扫描器自己会响", check_gate_scanner_not_vacuous),
    ("耦合扫描器会响", check_scanner_not_vacuous),
    ("并行默认值保真", check_parallel_defaults_are_faithful),
    ("网内无硬编码路径", check_nets_have_no_hardcoded_paths),
    ("路径扫描器会响", check_pointer_scanner_not_vacuous),
    ("parse_seeds", check_parse_seeds),
    ("digest 稳定", check_digest_stable),
]


# ---------------------------------------------------------------------------
# 负对照：把机制摘掉，上面的检查必须变红
# ---------------------------------------------------------------------------
# 每个 sabotage 返回一个还原函数——变异工具最常见的坑是"改完没还原"，
# 下一条检查就建立在被摘掉的机制上（negctl 的权威快照就是为这个而存在）。
def _sab_ignore_cli():
    real = testconfig._cli_value
    testconfig._cli_value = lambda argv, key: None
    return lambda: setattr(testconfig, "_cli_value", real)


def _sab_ignore_file():
    real = testconfig.tomllib.loads
    testconfig.tomllib.loads = lambda *a, **k: {}
    return lambda: setattr(testconfig.tomllib, "loads", real)


def _sab_no_validate():
    real = testconfig._validate
    testconfig._validate = lambda node, default, path: None
    return lambda: setattr(testconfig, "_validate", real)


def _sab_env_ignored():
    real = testconfig._apply_env
    testconfig._apply_env = lambda cfg, prov: None
    return lambda: setattr(testconfig, "_apply_env", real)


def _sab_probe_no_check():
    real = testconfig._validate_probes
    testconfig._validate_probes = lambda cfg: None
    return lambda: setattr(testconfig, "_validate_probes", real)


NEGCTL_CASES = [
    # (说明, sabotage, 必须变红的检查名)
    ("CLI 优先级", _sab_ignore_cli, ["CLI 覆盖 env"]),
    ("文件层", _sab_ignore_file, ["文件覆盖默认值", "digest 稳定"]),
    ("未知键校验", _sab_no_validate, ["未知键报错", "类型错误报错"]),
    ("环境覆盖", _sab_env_ignored, ["env 覆盖文件"]),
    ("探针校验", _sab_probe_no_check, ["探针校验器契约"]),
]


def run_checks(names=None):
    failed = []
    for name, fn in CHECKS:
        if names and name not in names:
            continue
        try:
            fn()
            print(f"  ok   {name}")
        except AssertionError as e:
            print(f"  FAIL {name}：{e}")
            failed.append(name)
        except Exception as e:  # noqa: BLE001 - 意外异常也算这条检查没过
            print(f"  ERR  {name}：{type(e).__name__}: {e}")
            failed.append(name)
    return failed


def run_negctl():
    """每条负对照：摘掉机制 ⇒ 对应检查必须失败。没人抓到的就是盲区。"""
    print("== 负对照：摘掉机制后，对应检查必须变红 ==")
    blind = []
    for label, sabotage, expected in NEGCTL_CASES:
        restore = sabotage()
        try:
            failed = set(run_checks(names=expected))
            missed = [n for n in expected if n not in failed]
            if missed:
                print(f"  BLIND {label}：摘掉后这些检查仍然通过 {missed}")
                blind.append(label)
            else:
                print(f"  ok    {label}：摘掉后 {len(expected)} 条检查全部变红")
        finally:
            restore()
    return blind


def main() -> int:
    if "--negctl" in sys.argv:
        blind = run_negctl()
        print("== testconfig 负对照:", "全部有网响应 ==" if not blind
              else f"{blind} 无人抓到 ==")
        return 1 if blind else 0
    print("== testconfig 自测 ==")
    failed = run_checks()
    print(f"\n{len(CHECKS) - len(failed)}/{len(CHECKS)} 通过")
    if failed:
        print("失败：" + ", ".join(failed))
    print("== testconfig_selftest:", "全部通过 ==" if not failed else "失败 ==")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
