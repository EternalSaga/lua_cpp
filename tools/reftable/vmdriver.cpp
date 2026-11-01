// VM 差分驱动（第八张网 vmdiff 专用）：读一个 .lua 文件，跑，按参考
// `tostring` 的规范格式逐行打印返回值（OK\t<v>）或错误（ERR\t<msg>）。
// 参考侧用真实 tostring；本侧用 float_tostr/int_tostr（floatdiff 已证
// 与参考 %.14g/%d 逐字节一致）。只支持核心语言（无 stdlib）。
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <sys/resource.h>
#include <fstream>
#include <iostream>
#include <print>
#include <set>
#include <sstream>
#include <string>

import lua.core;
import lua.err;
import lua.obj;
import lua.num;
import lua.state;
import lua.vm;
import lua.load;
import lua.libs;
import lua.gc;
import lua.parse;
import lua.ast;
import lua.proto;

using namespace lua;
using state::VM;
using state::kMultRet;

// ---- 宿主侧分配失败的**统一口径**（只属于测试驱动，不属于产品） ----
//
// 参考里"分不出内存"走 luaD_throw 报 `not enough memory`；本侧的对应物是
// `operator new` 抛 bad_alloc，由 run_c 的边界把它转成 Lua 错误。但 ASan 对
// "超过它支持的最大尺寸（1 TiB）"的请求**直接 abort**，连 bad_alloc 都不抛
// （clang 22 实测 `allocator_may_return_null=1` 也不管用），于是
// `string.rep("a", 1<<62)` 在常规档报 not enough memory、在 asan 档打印一段
// ASan 报告并 exit(1)——**两档判据不同**，而 asan 档是 negctl 的主场。
//
// 所以在驱动里把"单次分配超过上限"显式落成 bad_alloc，上限取
// `min(RLIMIT_AS, 1 TiB)`：
//   * 1 TiB 是 ASan 支持的最大单次分配 ⇒ 两档同判据；
//   * 有 RLIMIT_AS 时用更小的那个（那条限制本来就是"分不出内存"的判据）。
// 这不改变"真失败"的语义：低于上限的分配仍然真去要，真失败照样抛 bad_alloc。
// 产品（luacpp）**不带**这段：它要的是宿主分配器的原样行为。
static constexpr std::size_t kDriverMaxAlloc = std::size_t{1} << 40;  // 1 TiB

void* operator new(std::size_t n) {
  struct rlimit rl {};
  if (::getrlimit(RLIMIT_AS, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY &&
      n > static_cast<std::size_t>(rl.rlim_cur))
    throw std::bad_alloc();
  if (n > kDriverMaxAlloc) throw std::bad_alloc();
  void* p = std::malloc(n);
  if (p == nullptr) throw std::bad_alloc();
  return p;
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

// ---- 测试 C 函数（参考侧用同名 stdlib，语义对齐） ----
static int c_setmt(VM& vm, int base, int) {
  // 必须走 set_metatable：裸写 metatable 漏前向屏障，压力模式下元表当场被
  // 回收，随后 register_tbc 拿到的就是野指针（实测段错误）
  vm.gc_.set_metatable(obj::gco2t(gc_value(&vm.s(base))),
                       obj::gco2t(gc_value(&vm.s(base + 1))));
  return 1;  // 返回首参 t（对齐 setmetatable(t,mt)→t；结果已在 base 槽）
}
// ---- 分诊模式（官方套件缺口清单用，见 tools/reftable/triage.py） ----
static std::set<std::string> g_gaps;  // --triage 期间命中的缺失全局

/// 装在 _ENV 元表上的 __index：记录缺失名并报 "GAP:<name>"（带调用点行号，
/// 即"这个文件最早在哪一行、因为缺什么跑不下去"）。
static int c_gap_probe(VM& vm, int base, int) {
  const Value& k = vm.s(base + 1);  // __index(t, k)
  std::string name =
      is_string(&k) ? std::string(vm.string_view_of(k)) : "<non-string key>";
  g_gaps.insert(name);
  vm.error("GAP:" + name, 1);
}

// 规范 tostring：nil/bool/num/int/串（table/function 打印类型名，语料避免）
static void print_canonical(VM& vm, const Value& v) {
  char buff[num::kN2SBuf];
  switch (v.tt) {
    case tt::VNIL: std::fputs("nil", stdout); break;
    case tt::VTRUE: std::fputs("true", stdout); break;
    case tt::VFALSE: std::fputs("false", stdout); break;
    case tt::VNUMINT:
      std::fwrite(buff, 1, num::int_tostr(v.payload.i, buff, sizeof(buff)), stdout);
      break;
    case tt::VNUMFLT:
      std::fwrite(buff, 1, num::float_tostr(v.payload.n, buff, sizeof(buff)), stdout);
      break;
    case tt::ctb(tt::VSHRSTR):
    case tt::ctb(tt::VLNGSTR): {
      std::string_view s = vm.string_view_of(v);
      std::fwrite(s.data(), 1, s.size(), stdout);
      break;
    }
    default:
      // 非原语：只打类型名（地址非确定，vmdiff 侧对参考 tostring 去地址）
      std::fputs(std::string(vm.typename_of(v.tt)).c_str(), stdout);
      break;
  }
}

int main(int argc, char** argv) {
  bool triage = false, check_globals = false, gc_stress = false;
  bool load_gc_stress = false;  // --load-gc-stress：加载期安全点强制推进一步
  bool gen = false;             // --gc-gen：全程跑在分代模式下（M5b-3 起的第九网）
  bool inv_check = false;
  bool m8 = false;      // --m8：官方套件对拍档（不打印 chunk 的返回值）
  std::size_t max_mem = 0;  // --max-mem=N：内存上限，压紧急 GC 重试路径
  unsigned inv_stride = 1;
  // `-e <代码>`：与 refrun/官方 lua 同形的**前置 chunk**（M8 对拍拿它注入 harness
  // 全局 `_soft`/`_port`/`arg`）。为什么不能改成"往测试文件前面拼一段文本"：
  // `global` 声明是**逐 chunk** 的（实测 `lua -e 'global foo' -e 'global bar;
  // bar = foo'` 报 variable 'foo' not declared），拼进去等于给一个本来非严格的
  // chunk 换了严格模式，两侧行为分叉；而独立 chunk 又不动测试文件的行号——
  // 行号一漂，测试里那些 `":14:"` 期望值就全废了。
  std::vector<std::string> prelude;
  int argi = 1;
  for (; argi < argc; ++argi) {
    if (std::strcmp(argv[argi], "-e") == 0) {
      if (argi + 1 >= argc) return 2;
      prelude.emplace_back(argv[++argi]);
      continue;
    }
    if (argv[argi][0] != '-' || argv[argi][1] != '-') break;
    if (std::strcmp(argv[argi], "--triage") == 0) triage = true;
    else if (std::strcmp(argv[argi], "--check-globals") == 0) check_globals = true;
    else if (std::strcmp(argv[argi], "--gc-stress") == 0) gc_stress = true;
    else if (std::strcmp(argv[argi], "--load-gc-stress") == 0)
      load_gc_stress = true;
    else if (std::strcmp(argv[argi], "--gc-gen") == 0) gen = true;
    else if (std::strcmp(argv[argi], "--m8") == 0) m8 = true;
    else if (std::strcmp(argv[argi], "--inv-check") == 0) inv_check = true;
    else if (std::strncmp(argv[argi], "--inv-check=", 10) == 0) {
      inv_check = true;
      inv_stride = static_cast<unsigned>(std::strtoul(argv[argi] + 10, nullptr, 10));
    } else if (std::strncmp(argv[argi], "--max-mem=", 10) == 0) {
      max_mem = static_cast<std::size_t>(std::strtoull(argv[argi] + 10, nullptr, 10));
    } else
      return 2;
  }
  if (argi >= argc) return 2;
  std::ifstream in(argv[argi], std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  std::string src = ss.str();
  bool strict = false;
  if (src.starts_with("--strict\n")) { strict = true; src = src.substr(9); }
  parse::loadfile_semantics(src);  // BOM + shebang（luaL_loadfilex 语义）

  gc::RootTable roots;
  gc::Collector collector{roots};
  // 加载期压力（缺口 ② 的负对照机关）：**必须在 load::open 之前**开——装配期
  // （ltm::init 建字符串元表、各库 open 建库表）同样有"表只活在 C++ 局部里"
  // 的窗口，那些锚也要能被证明承重。放在 open 之后就只扫得到 lua.load 那两条。
  collector.set_load_stress(load_gc_stress);
  state::VM vm{collector};
  ast::Arena arena;
  load::open(vm);
  libs::open(vm);  // M6：base 库（type/next/pairs/assert/print…）
  libs::alias_flat(vm, "coroutine", {"create", "close", "resume", "running",
                             "status", "wrap", "yield", "isyieldable"});
  // ↑ 语料用扁平名（vmref.lua 那侧同样 alias），VM 本身只给 coroutine 表
  load::set_cfn(vm, "setmt", c_setmt);

  // --check-globals：从 stdin 读候选全局名，打印本 VM 实际注册的那些。
  // 分诊清单的"我有什么"由此导出，不手维护列表（防漂移）。
  if (check_globals) {
    std::string line;
    while (std::getline(std::cin, line)) {
      if (line.empty()) continue;
      Value k;
      vm.set_str(&k, line);
      if (collector.t_get(vm.globals, k) != nullptr) std::printf("%s\n", line.c_str());
    }
    return 0;
  }
  if (triage) {  // _ENV 元表挂 __index 探针
    obj::Table* mt = collector.new_table();
    Value key, fn;
    vm.set_str(&key, "__index");
    state::set_cfunction(&fn, &c_gap_probe);
    collector.t_set(mt, key, fn);
    collector.set_metatable(vm.globals, mt);
  }
  // GC 压力模式（M5b-2a 验收）：每个指令边界强制推进一步，等价官方 ltests 的
  // tracegc。差分语料在两种模式下都必须与参考逐字节一致——语料本身就是预言机，
  // 不必为 GC 另写用例。
  collector.set_stress(gc_stress);
  // 分代模式（M5b-3 之后补的那张网）：整个用例全程跑在 minor 下。
  // **为什么非要有这一档**：vmdiff 的语料此前一律跑增量，而分代是另一套
  // 生死判据（age + 屏障 + sweepgen），增量下正确的东西分代下可以完全错。
  // 现场证据：sweep2old / correct_graylist 各漏一条"线程不能涂黑"的分支，
  // `collectgarbage("generational")` 从 M5b-2a 起就是坏的，八张网一张都没响。
  if (gen) collector.set_generational(true);
  // 三色不变式自检（M5b-2b 缺口 ⑤）：安全点上扫 allgc，查"黑指白"。
  // 它复用标记侧同一条子对象枚举，所以覆盖闭包/上值/线程/proto，不只是表。
  // 与 --gc-stress 合用才有意义：压力模式让 GC 常驻不变式期，自检才查得到东西。
  collector.set_inv_check(inv_check, inv_stride);
  // 内存上限（M5b-2b 缺口 ④）：超限就返回 nullptr，逼出 reallocate() 的
  // "紧急 full_gc 后重试一次"路径（lmem.c 失败路径）。
  // **判据是净增字节**，不是 TestAlloc 那种"新块大小"——后者在 VM 里会被
  // 反复 realloc 放大，帽子的含义不稳定。
  // 这个模式下的正确性判据**不是跟参考比**（两侧内存记账口径不同，帽子的
  // 含义也不同），而是**同一侧加帽前后输出必须相同**：加帽只该改 GC 节奏，
  // 不该改程序结果。见 tools/reftable/memcap.py。
  if (max_mem != 0) {
    // **起点必须是装配期的真实堆量，不能是 0**：钩子装在 load::open/libs::open
    // 之后，装配期分配的字符串/闭包压根没被加过，而 GC 之后会**释放**它们 ⇒
    // `*live -= osize` 下溢成 ~2^64 ⇒ 此后每一次分配都"超帽"，程序干净地报
    // not enough memory（波 4 实测：加了一个 string.format 就翻出这条，因为
    // 装配期多分配了一点，某个 640 字节的对象被释放时 live 只剩 416）。
    // Collector 自己的 total_bytes() 就是同一批 osize/nsize 累出来的，拿它当
    // 起点是精确的（不是估的）。
    static std::size_t live_bytes =
        static_cast<std::size_t>(collector.total_bytes() > 0
                                     ? static_cast<std::int64_t>(
                                           collector.total_bytes())
                                     : 0);
    auto* live = &live_bytes;
    collector.set_allocator([live, max_mem](void* ptr, std::size_t osize,
                                            std::size_t nsize) -> void* {
      if (nsize == 0) {
        if (ptr != nullptr) {
          if (osize > *live) {
            // 记账要是不守恒，**必须吵出来**：静默回绕只会伪装成"这个帽太低"，
            // 而这条 stderr 会让 memcap 的"加帽前后同结果"当场翻脸。
            std::fprintf(stderr, "MEMACCT\tunderflow live=%zu osize=%zu\n",
                         *live, osize);
            *live = 0;
          } else {
            *live -= osize;
          }
        }
        return nullptr;
      }
      const std::size_t grow = nsize > osize ? nsize - osize : 0;
      if (*live + grow > max_mem) return nullptr;  // 假装 OOM → 走紧急 GC 重试
      void* np = std::realloc(ptr, nsize);
      if (np != nullptr) *live += grow;
      return np;
    });
  }

  parse::Parser::Options o;
  o.default_strict = strict;
  // --m8 档用**真实文件名**当 chunk 名：官方 db.lua:363 断言的
  // `debug.getinfo().source` 形状是 `@.*db%.lua$`，参考侧本来就是真实路径。
  // 写死 `@vm` 会让那条断言变成"测驱动"，而不是测方言（2026-11-01 实测）。
  std::string chunkname = m8 ? ("@" + std::string(argv[argi])) : std::string("@vm");
  parse::Parser p(src, chunkname.c_str(), arena, o);
  auto chunk = p.parse_chunk();
  if (!chunk) {
    std::printf("COMPILE\t%s\n", chunk.error().body.c_str());
    return 0;
  }
  // 加载是**受保护**的一段（参考：luaD_protectedparser，luaL_loadfilex 在里面
  // 跑，OOM 从 lua_load 的返回值出来而不是掀掉宿主）。本侧 load_main 里的分配
  // 失败会走 raise_oom → Raise，所以这里就是那条保护边界。
  // 缺口 ④ 的 `--max-mem` 压的就是这条路：帽紧到加载期撑不住，必须干净地报
  // "not enough memory"，不能 terminate（此前是 terminate——asan 报的却是另一
  // 件事：加载期半成品被紧急回收 sweep 掉，见缺口 ②）。
  auto emit_gaps = [&] {
    if (!triage) return;
    for (const auto& g : g_gaps) std::printf("GAP\t%s\n", g.c_str());
  };
  // 缺过内存就在 **stderr** 上留一个标记（stdout 是被对拍的输出，不能污染）。
  // 判据为什么不能只看 stdout：`--max-mem` 下的 OOM 可能被 pcall / resume 吞掉，
  // 错误串压根到不了输出，程序照常跑完并给出一个"和没帽时不一样"的结果——
  // 这不是 bug（参考同形：luaB_coresume 把 LUA_ERRMEM 变成 (false, msg)）。
  // 见 tools/reftable/memcap.py 的 OOM 跳过条件。
  auto emit_oom = [&] {
    if (collector.oom_count() != 0)
      std::fprintf(stderr, "OOM\t%zu\n", collector.oom_count());
    // 失败后被紧急回收救回的次数。memcap 拿它当"这批帽真的压到了重试路径"的
    // 判据；两行都是 stderr 上的机器标记，比对前会被剥掉。
    if (collector.retry_count() != 0)
      std::fprintf(stderr, "RETRY\t%zu\n", collector.retry_count());
  };
  // ---- 前置 chunk（-e）----
  // 与文件 chunk 同一套错误呈现（ERR\t 打 stdout），因为 M8 的判据就是
  // "两侧各自的 stdout + 首行错误消息"逐字节比。前置 chunk 出错就直接退出：
  // 它装的是 harness 全局，它都跑不起来，测试文件跑下去也没有意义。
  for (const std::string& code : prelude) {
    ast::Arena pa;
    parse::Parser::Options po;
    po.default_strict = false;
    parse::Parser pp(code, "=cmdline", pa, po);
    auto pc = pp.parse_chunk();
    if (!pc) {
      std::printf("COMPILE\t%s\n", pc.error().body.c_str());
      return 0;
    }
    const int pf = load::load_main(vm, pp.take_proto());
    auto pr = vm.try_call(pf, 0, 0);
    if (!pr) {
      const Value& e = vm.s(static_cast<int>(pr.error().value.raw()));
      std::fputs("ERR\t", stdout);
      if (is_string(&e)) {
        std::string_view s = vm.string_view_of(e);
        std::fwrite(s.data(), 1, s.size(), stdout);
      } else {
        std::fputs("<non-string err>", stdout);
      }
      std::fputc('\n', stdout);
      emit_oom();
      return 0;
    }
  }
  int func = 0;
  try {
    func = load::load_main(vm, p.take_proto());
  } catch (const Raise& e) {
    std::fputs("ERR\t", stdout);
    const Value& v = vm.s(static_cast<int>(e.err_value.raw()));
    if (is_string(&v)) {
      std::string_view s = vm.string_view_of(v);
      std::fwrite(s.data(), 1, s.size(), stdout);
    } else {
      std::fputs("<non-string err>", stdout);
    }
    std::fputc('\n', stdout);
    emit_gaps();
    emit_oom();
    return 0;
  }
  auto r = vm.try_call(func, 0, kMultRet);
  if (!r) {
    const Value& e = vm.s(static_cast<int>(r.error().value.raw()));
    std::fputs("ERR\t", stdout);
    if (is_string(&e)) {
      std::string_view s = vm.string_view_of(e);
      std::fwrite(s.data(), 1, s.size(), stdout);
    } else {
      std::fputs("<non-string err>", stdout);
    }
    std::fputc('\n', stdout);
    emit_gaps();
    emit_oom();
    return 0;
  }
  // chunk 的返回值是**驱动协议**，不是程序的输出：官方 lua 与 refrun 都不打印它。
  // M8 的判据是"两侧输出逐字节比"，所以 --m8 档把它关掉（测试文件的返回值只有
  // all.lua 那种总控会用，单文件对拍里它是纯噪声——实测 events.lua 返回 12、
  // calls.lua 返回 deep，两侧一边有一边没有）。
  if (!m8)
    for (int i = func; i < vm.top(); i++) {
      std::fputs("OK\t", stdout);
      print_canonical(vm, vm.s(i));
      std::fputc('\n', stdout);
    }
  emit_gaps();
  emit_oom();
  return 0;
}
