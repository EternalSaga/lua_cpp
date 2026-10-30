# ADR-0008: 零拷贝 FFI 与 32B 值模型（游戏引擎脚本定位）

日期：2026-10-29 ｜ 状态：已接受（用户最终需求："FFI 高性能，不引入拷贝，
要当游戏引擎的 lua 方言脚本用"）

## 上下文

游戏脚本层的负载画像与通用嵌入完全不同：每帧 10⁵–10⁶ 次跨界调用；
数学类型（Vec3/Quat/Color）高频产生；引擎对象以句柄/指针形态存在。
官方 Lua C API 在此画像下的每一处都是拷贝或装箱：参数逐个 `lua_tonumber`
出栈、字符串复制、vector 用 table 表示（每分量一次 hash 查找 + 每帧垃圾）。
LuaJIT FFI 好得多，但 >8B 结构体装箱成 cdata GC 对象——Vec3 游戏代码的
GC 压力是其著名痛点，全靠 trace JIT 逃逸分析兜底，解释态裸奔。

## 决策

### 1. 值模型：`Value` = 32B（16B 内联 payload + tag，`alignas(16)`）

- ≤16B 的一切**非装箱**：float2/3/4、quaternion、color、引擎句柄（8B）、
  裸指针、`GCObject*`。存栈槽、按宿主 ABI 寄存器传值，跨界零拷贝零分配。
- `static_assert(sizeof(Value) == 32)` + trivially copyable，从 M0 焊死。
- >16B 结构体：引擎侧 arena 持有，脚本持**借用句柄**（8B），无隐式拷贝。
- 代价：VM 栈/寄存器堆内存与流量 ×2。回滚条款见"后果"。

### 2. 借用视图（borrowed view）

```cpp
lua::Extern("load_asset", &load_asset)
    .Args({lua::Borrowed<lua::StrView>})   // std::string_view 语义
    .Attrs{.nothrow = false, .leaf = true};
```

- 脚本字符串/类型化 buffer 的字节**原地**传给宿主：GC 非移动（ADR-0003）
  → 调用期内指针稳定，这是"零拷贝"的根基。
- `Borrowed<T>` 是移动一次性类型：作用域结束即失效，存不过调用期
  （clang-tidy 执法）。`reentrant` 宿主函数中途触发 GC 后必须重新取视图。

### 3. 类型化 buffer（批量数据的唯一正道）

引擎持有的 `FloatBuffer` / `StructArray<T>`：脚本侧 `verts[i].pos` 编译成
`base + i*stride + off` 直接 load（0-based 方言的红利：无偏置修正），
**无每元素对象、无每元素拷贝**。这是顶点/动画/物理数据过边的主通道。

### 4. 回调零开销

`function<sig>` 类型化引用 → 稳定的 native trampoline 指针，引擎热循环
（排序比较器、逐实体 update）直接调，无 push/pop、无 lua_State 往返。

### 5. 表永不跨界

隐式 table↔struct 转换整个不存在（不是"慢"，是没有）。显式
`to_table()/from_table()` 是标注为慢路径的逃生门。API 生成器（M7）从宿主
头文件直接生成类型化绑定，杜绝手写 marshaling。

### 6. 热重载兼容

引擎对象句柄的身份独立于 Proto/闭包身份：脚本重载后旧句柄仍有效，
新代码接管行为。这是引擎脚本的硬需求，typed FFI 的句柄模型免费送它。

## 开放提案（M7 前定；用户 2026-10-30 提出，未决）

**可存储**的原生 C++ 对象引用（模板实例或带标记位的 class），按三种生命周期
之一被 Lua 引用：

| 标记 | 归属 | 语义 |
|---|---|---|
| `borrowed` | C++ | 生命周期全在 C++，脚本持引用 |
| `value` | GC | ≤64B 小数据开例外允许拷贝，走 GC |
| `close` | 词法作用域 | 允许用 RAII 在 Lua 内释放 |

**与本文 §2 的关系**：§2 的 `Borrowed<T>` 是**调用期**移动一次性类型
（"存不过调用期"）。本提案要的是**可存储**句柄——难度全在这里：调用期借用
不需要悬垂防护，可存储借用需要。

### 评审意见（待 M7 讨论）

1. **轴向是对的**：三档其实是"谁拥有它"的三种答案——外部（C++）/ GC /
   词法作用域。第三种不是 GC 而是**词法作用域**，正好是 Lua 5.5
   `<close>`/`__close`/`coroutine.close` 给的机制，选得准。
2. **`borrowed` 可存储必须用 索引+世代号，不能用裸指针**。裸指针违反本
   项目宪法 3（索引世界：句柄要免疫宿主容器搬移，`std::vector` 一 realloc
   就是 UAF）。世代句柄让过期访问**报错**而非损坏内存——这是该档唯一与
   宪法自洽的形态。代价：每次解引用一次查表 + 比较。
3. **`value` 的门槛不该是字节数**。64B 这个数会漏掉真正的安全边界：一个
   24B 但含 `std::string` 的结构体被拷进 GC 内存，是"GC 永远不会释放它 +
   拷贝与原对象别名"的双重灾难。正确门槛是编译期可判的
   `is_trivially_copyable_v<T> && is_trivially_destructible_v<T>`；字节数
   只当**成本提示**（64B > `Value` 的 32B，所以这一档**必然分配**，它买的是
   "C++ 按值交给我、我可改可存"，不是零拷贝）。另注意：这一档会重新引入
   本文上下文里点名要消灭的 LuaJIT 式 GC 压力，必须是 opt-in 且文档标注成本。
4. **`close` 与 `value` 互斥**：关闭一个拷贝 = double free。`close` 蕴含
   唯一所有权句柄。且 `close` 必须**幂等**——确定性释放（`<close>`）与 GC
   兜底（`__gc`）会同时存在，参考 5.5 的 `__close`+`__gc` 同对象即此问题。
5. **缺的第四档 `shared`（C++/Lua 共主，最后释放者回收）可以推导**：只要
   `close` 允许包一个引用计数句柄，`shared` = `close` over refcount。若
   `close` 定义为"裸拥有指针、释放一次"，则 `shared` 是真缺口。**建议明确
   允许前者**，三档就闭合了。
6. **对 M5b-2 的即时影响（不是纯 M7 的事）**：`UData` 目前只有 tag、尚无
   布局。GC 需要第三种归属类别——"外部拥有：不标记、不回收"——否则
   `borrowed` 句柄会被 tracer 当成可回收对象。现在定一个 per-type 归属位
   零成本；等 M5b-2 落地后再补是一次 GC 触骨改动。
7. **时机**：`close` 档的底座就是 `<close>`/`__close`/`coroutine.close`
   那套（M5c-2 + M5b-3 正在做）。可恢复 `__close` 与 `coroutine.close` 的
   正确性做完，`close` 档基本就是"接上 tracer 和元表"，不是从零起。

## 每调用预算（M7 验收基准，进 CI）

FFI 调用 = 参数从栈槽 load + 一次间接 call。目标：**≤5ns + callee 本体**；
Vec3 往返（返回→字段读→写回）**零分配**；string_view 传参**零拷贝**。
microbench 用 `clock_gettime` 圈测，asan 构建下分配计数为 0 即达标。

## 后果

- 正面：解释态就有可用的引擎脚本性能（不等 JIT）；JIT 到来时值模型已
  是"可直接寻址的 32B 槽"，deopt/materalization 更简单。
- 负面：32B Value 让 VM 栈流量翻倍，纯计算脚本可能比 16B 版慢 5–15%。
  **回滚条款**：M5 基准若解释器吞吐相对 16B 原型回退 >10%，降级方案为
  16B Value + 9–16B 结构体 slot-pair 约定；ADR-0008 其余条款不受影响。
- 与宪法 1（0-based）、ADR-0003（非移动 GC）、ADR-0006（typed extern）
  互为前提：任何一处改动都要重查本 ADR。
