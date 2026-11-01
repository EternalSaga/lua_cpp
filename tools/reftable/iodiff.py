#!/usr/bin/env python3
"""iodiff — 第十八张网：io 库差分对拍（M6 第八批，全 userdata 的产品入口）。

**两侧同一批用例、只差 `SEL0`**（`select` 与表下标的索引基）。io 没有位置参数
要平移——`f:seek` 的偏移是数据；但收集返回值用的表字面量在下标上仍跟着基走。

判据：
  * 每行是 `R` / `X` 加 **tag 过的返回值序列**（类型 + 值），逐字节比；
  * 地址（`tostring(file)` 的 `0x…`）掩成 ADDR，chunk 名字/行号前缀剥掉
    （与 osdiff 同一份 norm）；
  * 临时文件名从不进输出，所以两侧路径不同不构成差异。

**为什么它同时是 udata 的负对照入口**：`io.open`/`io.tmpfile` 是 Lua 侧造全
userdata 的唯一产品入口。`f:read`（`__index`）、`local f <close>`（`__close`）、
`debug.setmetatable(f,{__gc=...})` + `collectgarbage`（`__gc` 注册与遍历）、
`tostring(f)`（`__tostring` + 对象自带元表）四条机制都在语料里——机制被摘掉时
这张网会响，而不是靠"我读了代码，应该没问题"。

缺口（明记，不用"网里没报错"当已验）：
  * `io.popen`：要起子进程，跑什么程序取决于宿主环境；不进网（与 os.execute
    同一档纪律：只用固定退出码时才能比）。
  * uservalue 的**写**路径：io 句柄的 nuvalue 是 0（与参考一致），Lua 侧造不出
    带 uservalue 的 userdata ⇒ `debug.setuservalue` 永远走"越界"分支，barrier
    没有产品入口（gaps.json 记着）。
  * 文件描述符是否真的被 `__gc` 关掉：可用 asan/LSan 的泄漏报告当判据
    （negctl 的 `udata-gc-leak` 探针），这张网本身只钉"__gc 被调到"。

用法：iodiff.py [--seeds=…] [--per=…] [--keep] [--slow-ok]
环境：LUACPP_BUILD 指定 build 目录（默认 build）；VMFLAGS 透传。
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import libdiff  # noqa: E402

ADDR = re.compile(r"0x[0-9a-fA-F]+")
LOC = re.compile(r"^[^\x01:]*?:\d+: ")


def norm(line: str) -> str:
    parts = line.split(libdiff.SEP)
    tag = parts[1] if len(parts) > 1 else ""
    if tag == "X" and len(parts) > 2:
        parts[2] = ADDR.sub("ADDR", LOC.sub("", parts[2], count=1))
    else:
        # tostring(file) 里也有地址（"file (0x…)"）
        parts = [ADDR.sub("ADDR", x) for x in parts]
    return libdiff.SEP.join(parts)


if __name__ == "__main__":
    sys.exit(libdiff.run_net(
        name="iodiff", gen="iogen.py", sides=2,
        seeds_default="1-1", per_default=0,
        norm_ref=norm, norm_our=norm,
        budget_s=60))
