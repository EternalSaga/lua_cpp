# ADR-0007: 字节码格式——线上格式照抄 5.5.1，方言差异三点，槽位化下沉 JIT

- 状态：**已接受**（M4a 落地；M4b codegen 织入解析器并经 codediff
  1174 例对拍验证——指令序列/常量池/lineinfo/locals/跳转与参考逐字节一致）
- 相关：ADR-0001（0-based）、ADR-0009（可观测性判据）、ADR-0011（严格全局
  落地注记）、DIALECT.md §5、PLAN M4

## 背景

M4 需要：Proto 结构、32 位指令编码、dump/undump 线上格式、反汇编器。
判据（ADR-0009）：可观测行为逐字节对拍；内部实现可换。字节码的
可观测面：行号（错误消息、debug）、dump/undump 往返行为、loader 错误
消息；**指令序列本身**通过第七张网（`luac -l` 指令级对拍）纳入对拍面。

## 决议

### 1. 指令集逐位照抄（`src/proto/opcodes_gen.inc` 机械提取）

85 个 opcode、六种格式（iABC/ivABC/iABx/iAsBx/iAx/isJ）、opmodes 表、
名称表全部由 `tools/gen_opcodes.py` 从 lopcodes.h/lopnames.h/lopcodes.c
机械提取生成。重生成 diff 非空 = 对参考 luac 的破坏性变更。
寄存器堆本来就是 0-based（参考同款），RK 编码无需"重推"
（DIALECT §5 早期草记的"重推"说法作废）。

### 2. 线上格式 = 5.5.1 格式 + 方言三点

照抄：MSB varint、zigzag 有符号整数、字符串去重表（遍历序 1-based 索引、
内容含结尾 NUL）、4 字节对齐填充（code/abslineinfo）、原生字节序 +
探针自检（LUAC_INT/-0x5678、LUAC_INST/0x12345678、LUAC_NUM/-370.5、
sizeof 探针）。签名保留 `\x1bLua`。方言差异：

1. **版本字节 0xD5**（=13*16+5，参考任何版本到不了）：参考 chunk 与本侧
   chunk **双向互斥**，都报 `version mismatch`（dumpdiff.py 已对官方
   34 文件验证）。这替代了早期草记的"新魔数"方案——签名相同、版本互斥
   的错误消息更贴近参考（参考 loader 对陌生版本也是 version mismatch）。
2. **linedefined/lastlinedefined 用 zigzag**：方言主 chunk 哨兵 -1，
   参考的无符号 dumpInt 装不下。
3. **行号语义 0-based**：lineinfo 增量不变（平移不变量），abslineinfo
   绝对值 0-based；无行哨兵 -1（同参考 luaG_getfuncline 的 stripped
   返回值）。

loader 错误消息族照抄（`truncated chunk`/`not a binary chunk`/
`version mismatch`/`format mismatch`/`corrupted chunk`/`int size
mismatch`/`integer overflow`/`invalid string index`/`bad format for
constant string`/`invalid constant`），包装 `"%s: bad binary format
(%s)"`，命名规则同参考（`@`/`=` 剥前缀、无名/`\x1b` 前缀 → "binary
string"）。

### 3. Proto = 编译器侧 RAII 结构

`std::vector` 成员 + `std::unique_ptr<Proto>` 子函数 + `std::string`/
`std::optional<std::string>` 字符串（可空字段 = 参考 NULL 语义：source/
varname/upvalue name）。GC 集成（Proto 作为可回收对象）推迟 M5 定夺；
M4 阶段 Proto 由编译单元拥有。

### 4. 反汇编器 = luac -l 逐字符同格式（方言化五点）

pc 列 0-based（参考打 pc+1）、行哨兵判据 `line>=0`（参考 `>0`）、
main 判据 `linedefined==-1`（参考 `==0`）、locals 的 startpc/endpc 去
+1、跳转目标注释随 pc 平移 -1。指针照打 `%p`（对拍网剥除）。
第七张网映射 = "参考值 -1" 机械变换 + `0x[0-9a-f]+` → PTR。

### 5. 全局槽位化不进字节码层（重申 ADR-0011 落地注记）

Proto 里全局仍是 `_ENV` 索引（GETTABUP/SETTABUP），与参考指令级同构；
声明表已知的 `_ENV.name` 降级为槽访问 + `_G` 写守卫在 **JIT 层**完成。
字节码指令集不因方言扩展。

## 后果

- 正向：第七张网（指令级对拍）从 M4b 起可以钉死整个 codegen；loader
  行为与参考逐消息一致；dump 往返自洽（M6 string.dump 测试直接过）。
- 代价：codegen 策略必须与参考同构（禁窥孔优化）——这正是对拍要的。
- 已验证：dump_tests 31 例（往返/strip/去重/错误消息族/get_line 机制/
  反汇编 golden/互斥正向）；dumpdiff.py 36 例（34 文件方向一 + 自洽 +
  方向二）。
- 教训固化：往返测试**测不出对称编码错误**（create_sj 漏 excess-K 偏置，
  dump/undump 全绿），是反汇编 golden 抓的——机制类测试必须配绝对值
  锚点（golden/参考对拍），不能只测自洽。
