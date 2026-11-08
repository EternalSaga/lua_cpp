#!/usr/bin/env python3
"""testconfig — 测试参数的单一外部入口（**可选层**）。

设计约束（2026-10-31 用户定）：

  * **零第三方依赖**：只用 Python stdlib；TOML 用 3.11+ 的 `tomllib`。
  * **生产零耦合**：只有 `tools/reftable/*.py` import 本模块。`src/`、`CMakeLists.txt`、
    `luacpp` 不认识它；发布版删掉整个 `tools/reftable/` 不需要改一行生产代码。
  * **文件可删**：`testconfig.toml` 不存在 ⇒ 用 `DEFAULTS`，与外部化之前逐字同；
    `LUACPP_TESTCONFIG=off` ⇒ 连文件都不读。删文件不会让测试失效，只回到旧常量。
  * **判据不可配**：这里只放"跑多少 / 跑多久 / 在哪跑 / 用哪些探针"。
    expected、映射、锚点、ASan 报告形状、错误文案统统留在代码里——把判据做成
    config，等于给"把红改绿"开一个后门（AGENTS §1.3）。
  * **推导值不落盘**：内存帽基线、caps 梯子这类"必须现量"的数只在运行时算，
    config 里只放算法边界（见 memcap/negctl 的注释）。写死梯子已经腐化过三次。

用法：
    from testconfig import load_config, parse_seeds
    cfg = load_config()
    seeds = parse_seeds(cfg.get("nets.vmdiff.seeds", "1-20"))

    python3 tools/reftable/testconfig.py print          # 打印生效配置
    python3 tools/reftable/testconfig.py get nets.vmdiff.seeds
"""
from __future__ import annotations

import argparse
import copy
import hashlib
import json
import os
import sys
import tomllib
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
DEFAULT_PATH = HERE / "testconfig.toml"


class ConfigError(SystemExit):
    """配置错误：直接退出，绝不允许静默回退到"看起来能跑"的默认值。"""

    def __init__(self, msg: str):
        super().__init__(f"testconfig: {msg}")


# ---------------------------------------------------------------------------
# 默认值 = 外部化之前的常量。**改这里要同步改 testconfig.toml 的注释与值**；
# 两边不一致时以 toml 为准（文件是用户可编辑层），但默认值必须仍能独立跑通。
# ---------------------------------------------------------------------------
DEFAULTS: dict = {
    "schema": 1,
    "paths": {
        "build": "build",
        "build_asan": "build-asan",
        # 空 = 读 tools/.refdir / tools/.testsdir 指针文件（与旧行为一致）
        "refdir": "",
        "testsdir": "",
    },
    "build": {
        "jobs": 8,
    },
    "seed": {
        # 只记录两侧共同的那颗 hash 种子；改它必须同时改 refrun.c 与 Collector。
        "hash": "0x55aa1234",
    },
    "nets": {
        # libdiff 网的缺省；具体网可以覆盖任意字段
        # workers=1 是**行为保真**的选择：并行只并行"种子之间"，墙钟会变但
        # SLOW 的阈值是按串行定的（见 libdiff 的注释），所以默认不并行，
        # 要快就显式开并连带重定 budget_s。
        "default": {"seeds": "1-6", "per": 200, "budget_s": 90.0,
                    "timeout_s": 180, "workers": 1},
        # os 没有位置参数 ⇒ sides=1、用例固定 ⇒ per=0（生成器不理 --n）
        "osdiff": {"seeds": "1-1", "per": 0, "budget_s": 60.0},
        # io 同理（只差 SEL0 一个字节），用例固定
        "iodiff": {"seeds": "1-1", "per": 0, "budget_s": 60.0},
        "basediff": {"seeds": "1-1", "per": 0, "budget_s": 60.0},
        "dbgdiff": {"seeds": "1-1", "per": 0, "budget_s": 60.0},
        # CLI 端到端网：语料是写死在 clidiff.py 里的静态格（不是生成器撒的随机），
        # 每格都是一条钉住的规格 ⇒ per=0、单轮。
        "clidiff": {"seeds": "1-1", "per": 0, "budget_s": 60.0},
        "matchdiff": {"seeds": "1-6", "per": 400, "budget_s": 180.0},
        "mathdiff": {"seeds": "1-6", "per": 400, "budget_s": 120.0,
                     "official": 200},
        "namediff": {"seeds": "1-6", "per": 200, "budget_s": 60.0},
        "packdiff": {"seeds": "1-6", "per": 400, "budget_s": 120.0},
        "tablediff": {"seeds": "1-6", "per": 200, "budget_s": 120.0},
        "utf8diff": {"seeds": "1-6", "per": 300, "budget_s": 90.0},
        "weakdiff": {"seeds": "1-1", "per": 0, "budget_s": 60.0},
        "lexdiff": {"seeds": "11,12,13", "per": 1500, "timeout_s": 300},
        "parsediff": {"seeds": "31,32,33", "per": 1200, "timeout_s": 600,
                      "strict": False},
        "codediff": {"seeds": "7,8", "per": 150, "timeout_s": 120},
        "strdiff": {"seeds": "5,17,23", "per": 800, "timeout_s": 120},
        "floatdiff": {"seeds": "7", "per": 400, "timeout_s": 120},
        "difftest": {"nlogs": 24, "seed": "5EED1234",
                     "alt_seed": "ABCD0001", "timeout_s": 60},
        "orderdiff": {"seed": "0x55aa1234", "alt_seed": "0xdeadbeef",
                      "timeout_s": 600},
        "vmdiff": {"seeds": "1-20", "per": 200, "timeout_s": 20,
                   # vmdiff 没有墙钟类判据（只有每例 timeout），并行不改任何可观测
                   # 行为：实测 4000 例在 workers=1/8/16/24/32 下通过数逐字相同。
                   # 实测 ×8 = 3.3×（4.21s → 1.28s），再多就饱和。
                   "workers": 8},
        "dumpdiff": {"sample_limit": 10},
    },
    "negctl": {
        "seeds": "1-3",
        "per": 80,
        "jobs": 8,
        "build_timeout_s": 3600,
        "run_timeout_s": 1800,
        # 单次探针的超时（见 testconfig.toml 的注释）：正常探针 <5s，
        # 没有它一条让语料进长循环的变异能把并行分片拖到 400s+。
        # 2026-11-08：预检只跑一次（--preflight-only），m8-errors 单跑 ~12s；
        # 不再有 5 路并发争抢。
        "probe_timeout_s": 30,
        # caps_ladder 的算法边界，不是梯子本身
        "baseline_min": 1024,
        "baseline_max": 8_000_000,
        "baseline_step": 512,
        "coarse_start_div": 16,
        "coarse_end_mul": 2,
        "coarse_ratio": 1.25,
        "fine_lo": 0.7,
        "fine_hi": 1.15,
        "fine_step_div": 1024,
        "fine_step_min": 32,
        "fine_max": 400,
        "probes": [],
    },
    "memcap": {
        "seeds": "1-4",
        "per": 60,
        "timeout_s": 120,
        "baseline_min": 1024,
        "baseline_max": 8_000_000,
        "baseline_step": 512,
        "relax_offsets": [512, 2048, 8192, 32768, 131072, 524288, 2097152],
        "tight_offsets": [256, 512, 1024, 2048, 4096, 8192, 16384],
    },
    "triage": {
        "mem_mb": 2048,
        "timeout_s": 60,
        "ref_timeout_s": 90,
        "probe_timeout_s": 30,
    },
}

# 探针条目的合法字段。多一个字段就是 typo，少一个必需字段就是配置残废。
PROBE_KEYS = {
    "name", "kind", "target", "corpus", "net", "seeds", "per",
    "flags", "vmflags", "env", "note", "path", "args", "targets",
}
# `tool` = 跑仓库里的一个 Python 判据工具（`path` 相对仓库根）。
# 为什么要有这一类：契约清单的判据（tools/fficontract.py）不是"跑一段 Lua 看
# 输出"，而是"读注册表清单 + 扫脚本调用点"——它没有 vmdriver 也没有语料，但它
# 同样必须能被"摘掉机制 ⇒ 有东西变红"验一遍，否则那条机制就是没测的机制。
PROBE_KINDS = {"exe", "driver", "caps", "net", "tool"}


# ---------------------------------------------------------------------------
# 合并 / 校验
# ---------------------------------------------------------------------------
def _is_int(v) -> bool:
    return isinstance(v, int) and not isinstance(v, bool)


def _is_num(v) -> bool:
    return isinstance(v, (int, float)) and not isinstance(v, bool)


def _check_type(value, default, path: str) -> None:
    if isinstance(default, dict):
        if not isinstance(value, dict):
            raise ConfigError(f"{path} 应该是表，实际是 {type(value).__name__}")
    elif isinstance(default, list):
        if not isinstance(value, list):
            raise ConfigError(f"{path} 应该是数组，实际是 {type(value).__name__}")
        # 列表元素形状由 _validate_probes 单独检查（探针是唯一的表数组）
    elif isinstance(default, bool):
        if not isinstance(value, bool):
            raise ConfigError(f"{path} 应该是 bool，实际是 {type(value).__name__}")
    elif isinstance(default, int):
        if not _is_int(value):
            raise ConfigError(f"{path} 应该是整数，实际是 {value!r}")
    elif isinstance(default, float):
        if not _is_num(value):
            raise ConfigError(f"{path} 应该是数字，实际是 {value!r}")
    elif isinstance(default, str):
        if not isinstance(value, str):
            raise ConfigError(f"{path} 应该是字符串，实际是 {value!r}")
    else:  # pragma: no cover - DEFAULTS 自己写错时才会到这里
        raise ConfigError(f"{path} 的默认值类型不认识：{type(default).__name__}")


def _validate(node, default, path: str) -> None:
    """按 DEFAULTS 的形状校验：未知键报错，类型必须对。"""
    _check_type(node, default, path)
    if isinstance(default, dict):
        for key, value in node.items():
            if key not in default:
                raise ConfigError(
                    f"未知配置键 {path}.{key}（可用：{', '.join(sorted(default))}）")
            _validate(value, default[key], f"{path}.{key}")
    elif isinstance(default, list):
        return


def _merge(dst, src, prov: dict, prefix: str, source: str) -> None:
    for key, value in src.items():
        p = f"{prefix}.{key}" if prefix else key
        if isinstance(value, dict) and isinstance(dst.get(key), dict):
            _merge(dst[key], value, prov, p, source)
        else:
            dst[key] = copy.deepcopy(value)
            prov[p] = source


def _record(prov: dict, node, prefix: str, source: str) -> None:
    if isinstance(node, dict):
        for key, value in node.items():
            p = f"{prefix}.{key}" if prefix else key
            _record(prov, value, p, source)
    else:
        prov[prefix] = source


def _validate_probes(cfg: dict) -> None:
    probes = cfg["negctl"]["probes"]
    seen = set()
    for i, p in enumerate(probes):
        where = f"negctl.probes[{i}]"
        if not isinstance(p, dict):
            raise ConfigError(f"{where} 应该是表")
        unknown = set(p) - PROBE_KEYS
        if unknown:
            raise ConfigError(f"{where} 有未知字段：{sorted(unknown)}")
        name = p.get("name")
        if not isinstance(name, str) or not name:
            raise ConfigError(f"{where}.name 必须是非空字符串")
        if name in seen:
            raise ConfigError(f"探针名重复：{name}")
        seen.add(name)
        kind = p.get("kind")
        if kind not in PROBE_KINDS:
            raise ConfigError(f"{where}.kind 必须是 {sorted(PROBE_KINDS)}，实际 {kind!r}")
        if kind == "exe" and not p.get("target"):
            raise ConfigError(f"{where}（exe）缺 target")
        if kind in ("driver", "caps") and not p.get("corpus"):
            raise ConfigError(f"{where}（{kind}）缺 corpus")
        if kind == "net":
            net = p.get("net")
            if net not in cfg["nets"] or net == "default":
                raise ConfigError(f"{where}.net 不存在：{net!r}")
        if kind == "tool":
            tp = p.get("path")
            if not isinstance(tp, str) or not tp:
                raise ConfigError(f"{where}（tool）缺 path")
            if not os.path.isfile(os.path.join(ROOT, tp)):
                raise ConfigError(f"{where}.path 指向不存在的文件：{tp}")
        if "args" in p and not (isinstance(p["args"], list)
                                and all(isinstance(x, str) for x in p["args"])):
            raise ConfigError(f"{where}.args 必须是字符串数组")
        for key in ("flags", "vmflags"):
            if key in p and not (isinstance(p[key], list)
                                 and all(isinstance(x, str) for x in p[key])):
                raise ConfigError(f"{where}.{key} 必须是字符串数组")
        if "env" in p and not (isinstance(p["env"], dict)
                               and all(isinstance(k, str) and isinstance(v, str)
                                       for k, v in p["env"].items())):
            raise ConfigError(f"{where}.env 必须是字符串到字符串的表")
        if "seeds" in p and not isinstance(p["seeds"], str):
            raise ConfigError(f"{where}.seeds 必须是字符串")
        if "per" in p and not _is_int(p["per"]):
            raise ConfigError(f"{where}.per 必须是整数")


# ---------------------------------------------------------------------------
# 环境覆盖
# ---------------------------------------------------------------------------
def _apply_env(cfg: dict, prov: dict) -> None:
    """只认这几只旧变量；新变量一律走 toml。

    **不把 LUA_SEED 映射进来**：vmdriver 不读它，映射了只会让参考侧单方面换种子
    （vmdiff 的注释里写着这条坑）。种子是两侧共同的常量，不是运行旋钮。
    """
    mapping = {
        "OURDIR": ("paths.build", str),          # 旧名，保留兼容
        "LUACPP_BUILD": ("paths.build", str),    # 后写 ⇒ 优先级高于 OURDIR
        "NEGCTL_BUILD": ("paths.build_asan", str),
        "LUACPP_REFDIR": ("paths.refdir", str),
        "LUACPP_TESTSDIR": ("paths.testsdir", str),
        "LUACPP_JOBS": ("build.jobs", int),
    }
    for env, (key, typ) in mapping.items():
        if env not in os.environ:
            continue
        raw = os.environ[env]
        try:
            val = typ(raw)
        except ValueError:
            raise ConfigError(f"环境变量 {env}={raw!r} 不是合法 {typ.__name__}")
        node = cfg
        parts = key.split(".")
        for part in parts[:-1]:
            node = node[part]
        node[parts[-1]] = val
        prov[key] = f"env:{env}"


def _disabled() -> bool:
    return os.environ.get("LUACPP_TESTCONFIG", "").strip().lower() in {
        "0", "off", "false", "no"}


# ---------------------------------------------------------------------------
# 对外 API
# ---------------------------------------------------------------------------
class Config:
    def __init__(self, values: dict, provenance: dict, path: Path | None):
        self.values = values
        self._prov = provenance
        self.file_path = path

    def get(self, dotted: str, default=None):
        node = self.values
        for part in dotted.split("."):
            if not isinstance(node, dict) or part not in node:
                if default is not None:
                    return default
                raise ConfigError(f"没有配置键 {dotted}")
            node = node[part]
        return copy.deepcopy(node)

    def net(self, name: str) -> dict:
        if name not in self.values["nets"] or name == "default":
            raise ConfigError(f"没有这张网：{name}")
        out = copy.deepcopy(self.values["nets"]["default"])
        _merge(out, self.values["nets"][name], {}, "", f"nets.{name}")
        return out

    def probe(self, name: str) -> dict:
        for p in self.values["negctl"]["probes"]:
            if p["name"] == name:
                return copy.deepcopy(p)
        raise ConfigError(f"没有这个探针：{name}")

    def path(self, dotted: str) -> Path:
        value = self.get(dotted)
        if not isinstance(value, str) or not value:
            raise ConfigError(f"{dotted} 不是路径字符串：{value!r}")
        p = Path(os.path.expanduser(value))
        return p if p.is_absolute() else (ROOT / p)

    def refdir(self) -> Path:
        override = self.get("paths.refdir", "")
        if override:
            return self.path("paths.refdir")
        return Path((ROOT / "tools" / ".refdir").read_text().strip())

    def testsdir(self) -> Path:
        override = self.get("paths.testsdir", "")
        if override:
            return self.path("paths.testsdir")
        return Path((ROOT / "tools" / ".testsdir").read_text().strip())

    def source(self, dotted: str) -> str:
        return self._prov.get(dotted, "default")

    def effective(self) -> dict:
        return copy.deepcopy(self.values)

    def digest(self) -> str:
        blob = json.dumps(self.values, sort_keys=True, ensure_ascii=False,
                          separators=(",", ":")).encode()
        return hashlib.sha256(blob).hexdigest()[:16]


def load_config(path: str | os.PathLike | None = None, *,
                enabled: bool = True) -> Config:
    values = copy.deepcopy(DEFAULTS)
    prov: dict = {}
    _record(prov, values, "", "default")

    file_path: Path | None = None
    if enabled and not _disabled():
        raw = path or os.environ.get("LUACPP_CONFIG")
        file_path = Path(raw).expanduser() if raw else DEFAULT_PATH
        if not file_path.is_absolute():
            file_path = (ROOT / file_path) if raw else file_path
        if file_path.exists():
            try:
                data = tomllib.loads(file_path.read_text(encoding="utf-8"))
            except tomllib.TOMLDecodeError as e:
                raise ConfigError(f"{file_path} 不是合法 TOML：{e}")
            _validate(data, DEFAULTS, "config")
            _merge(values, data, prov, "", f"file:{file_path}")
        elif raw:
            raise ConfigError(f"配置文件不存在：{file_path}")

    _apply_env(values, prov)
    _validate(values, DEFAULTS, "config")
    _validate_probes(values)
    return Config(values, prov, file_path)


def parse_seeds(spec: str) -> list[int]:
    """`1-3`、`7`、`11,12,13`、`1-3,7` → 有序整数列表。"""
    if not isinstance(spec, str) or not spec.strip():
        raise ConfigError(f"种子规格为空：{spec!r}")
    out: list[int] = []
    for part in spec.split(","):
        part = part.strip()
        if not part:
            continue
        if "-" in part:
            lo_s, hi_s = part.split("-", 1)
            try:
                lo, hi = int(lo_s), int(hi_s)
            except ValueError:
                raise ConfigError(f"种子区间不合法：{part!r}")
            if hi < lo:
                raise ConfigError(f"种子区间倒置：{part!r}")
            out.extend(range(lo, hi + 1))
        else:
            try:
                out.append(int(part))
            except ValueError:
                raise ConfigError(f"种子不合法：{part!r}")
    if not out:
        raise ConfigError(f"种子规格解析为空：{spec!r}")
    return out


def _cli_value(argv, key: str) -> str | None:
    flag = f"--{key}="
    for a in argv or ():
        if a.startswith(flag):
            return a.split("=", 1)[1]
    return None


def net_value(cfg: "Config", net: str, key: str, *, argv=(), env=(),
              default=None):
    """单个参数的优先级：**CLI `--key=` > 旧环境变量 > `[nets.<net>]` > default**。

    老网（lexdiff/parsediff/codediff/strdiff/floatdiff）历史上只有环境变量，
    这里把它们保留成兼容别名——但环境变量**在 toml 之上**，否则改了配置文件
    却发现"怎么改都没用"，那是最难查的一类坑。
    """
    v = _cli_value(argv, key)
    if v is not None:
        return v
    for e in (env if isinstance(env, (tuple, list)) else (env,)):
        if e and e in os.environ:
            return os.environ[e]
    if net and net in cfg.values["nets"]:
        return cfg.net(net).get(key, default)
    return cfg.get(f"{net}.{key}", default)


def split_config_args(argv: list[str]):
    """剥掉 `--config= / --no-config / --print-config`，其余原样返回。

    这几只参数必须在各网自己的 parser 之前处理；否则 `--config=` 会被当成
    未知参数（libdiff 那样）或被静默忽略（老网那样）——后者正是要消灭的坑。
    """
    rest: list[str] = []
    opts = {"path": None, "enabled": True, "print": False}
    for a in argv:
        if a.startswith("--config="):
            opts["path"] = a.split("=", 1)[1]
        elif a == "--no-config":
            opts["enabled"] = False
        elif a == "--print-config":
            opts["print"] = True
        else:
            rest.append(a)
    return rest, opts


def print_config(cfg: Config) -> None:
    print(f"# testconfig {cfg.file_path or '<built-in defaults>'}")
    print(f"# digest {cfg.digest()}")
    print(json.dumps(cfg.effective(), indent=2, ensure_ascii=False,
                     sort_keys=True))


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="打印/读取测试参数")
    ap.add_argument("--config", default=None)
    ap.add_argument("--no-config", action="store_true")
    ap.add_argument("action", nargs="?", choices=["print", "get"], default="print")
    ap.add_argument("key", nargs="?")
    a = ap.parse_args(argv)
    cfg = load_config(a.config, enabled=not a.no_config)
    if a.action == "print":
        print_config(cfg)
        return 0
    if not a.key:
        ap.error("get 需要 key，如 nets.vmdiff.seeds")
    value = cfg.get(a.key)
    print(value if isinstance(value, str) else json.dumps(value, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
