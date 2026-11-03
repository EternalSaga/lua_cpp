#!/bin/sh
# 外部用户脚本档的验收（M7 验收项的一半，ADR-0008 档位节第 2 条）。
#
# 用法：tests/m7/external_acceptance.sh <build-dir>     例如 ./build 或 ./build-asan
#
# **两个标记都要 grep，缺一不可**：
#   * `libs external ok` —— 档位判据：白名单库在**且能用**，四处逃逸口
#     （io/os/debug/package/require）都不在。
#   * `contract_sample ok` —— 外部样例脚本真的在这个档下跑完了。
# 只查后者，一个"全开"的 VM 也能过（那正是这一档要防的）；只查前者，一个
# "什么都跑不了"的空 VM 也能过。两半合起来才是"白名单既够用又不漏"。
#
# **为什么是独立进程**：`state::current_vm` 是 `inline thread_local VM*`，
# 一个线程只认一台活跃 VM。在同一个进程里再装一台 `State(Lib::External)` 会把
# 前一台的指针顶掉（实测：之后第一台的错误路径全走错，报
# `bad argument #1 to 'find' (string expected, got function)`）。
set -e
d="${1:-build}"
out=$("$d/ffi_host" --libs=external --run tests/m7/contract_sample.lua)
printf '%s\n' "$out" | grep -q '^libs external ok$'
printf '%s\n' "$out" | grep -q '^contract_sample ok$'
