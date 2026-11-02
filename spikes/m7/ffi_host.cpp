// ffi_host —— M7 的**宿主侧验收程序**（不是引擎，不是 RGL）。
//
// 它扮演"嵌入本方言的游戏引擎"：装配 VM、按真实 C++ 签名注册几个 extern、
// 跑一段脚本，脚本自己用 assert 验语义。为什么先写宿主而不是先写库：
// FFI 的每一条性质（类型检查、错误文案、返回值落点、零拷贝参数）都只有在
// **宿主真实调用**的形状下才成立，内部单测很容易测到一半就自洽了。
//
// 运行：./build/ffi_host        退出码 0 = 全部断言通过。
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

import lua.core;
import lua.err;
import lua.obj;
import lua.state;
import lua.gc;
import lua.load;
import lua.libs;
import lua.parse;
import lua.ast;
import lua.proto;
import lua.vm;
import lua.ffi;

using namespace lua;
using ffi::Borrowed;

// ---- 宿主函数：签名就是契约，没有栈协议、没有伪索引 ----
static std::int64_t add(std::int64_t a, std::int64_t b) { return a + b; }
static double scale(double x, double k) { return x * k; }
static bool is_positive(double x) { return x > 0; }
static bool flip(bool b) { return !b; }
static std::int64_t slen(std::string_view s) {
  return static_cast<std::int64_t>(s.size());
}
// 返回参数本身的视图：验证"结果写回 base 之前实参已经被读完"这条顺序。
static std::string_view greet(std::string_view who) { return who; }
static void poke(std::int64_t) {}

// ---- 强类型标量：C++ 侧的真实类型，不是"约定成俗的整数" ----
// EnTT 的 entity 是 uint32_t 的别名；要 FFI "知道它是 entity"，引擎侧必须先有
// 这个强类型（ADR-0015 上下文 §4）。这一行就是那个代价。
enum class Entity : std::uint32_t {};
static Entity make_entity(std::int64_t v) {
  return static_cast<Entity>(static_cast<std::uint32_t>(v));
}
static std::int64_t entity_value(Entity e) {
  return static_cast<std::int64_t>(e);
}
static bool same_entity(Entity a, Entity b) { return a == b; }
static Entity next_entity(Entity e) {
  return static_cast<Entity>(static_cast<std::uint32_t>(e) + 1);
}
// 第二个标量类型：用来证明"类型身份"真的在比，而不是只看 tag。
// 没有它的话，摘掉 type_id 比较这个变异不会有任何可观察后果——两个类型
// 长得一样（都是 TEXTERN + 一个整数），只能靠**互相误用**来暴露。
enum class Tag : std::uint32_t {};
static Tag make_tag(std::int64_t v) {
  return static_cast<Tag>(static_cast<std::uint32_t>(v));
}
static std::int64_t tag_value(Tag t) { return static_cast<std::int64_t>(t); }

// ---- 聚合体（≤16B 平凡类型）：整块内联进 payload，按值进出、零分配 ----
struct Vec3 { float x, y, z; };
// ---- 借用句柄：对象由宿主拥有，脚本只是引用（ADR-0015 决策 4）----
struct Transform { float x, y, z; };
static std::vector<Transform> g_pool(64);
static Borrowed<Transform> transform_of(Entity e) {
  const auto i = static_cast<std::size_t>(static_cast<std::uint32_t>(e));
  return i < g_pool.size() ? Borrowed<Transform>{&g_pool[i]}
                           : Borrowed<Transform>{nullptr};
}
static double pos_x(Borrowed<Transform> t) {
  return t.p != nullptr ? static_cast<double>(t.p->x) : -1.0;
}
static void set_pos_x(Borrowed<Transform> t, double v) {
  if (t.p != nullptr) t.p->x = static_cast<float>(v);
}

// ---- 契约 B：会毁掉借用的宿主函数必须声明 invalidates_borrows ----
// 模拟 EnTT 稠密池的压缩：删掉一个实体，后面的组件**往前搬**。于是之前发出去
// 的指针还指向合法内存、里面还躺着一个看起来正常的 Transform——只是属于
// 另一个实体。不崩、值也像，所以它是静默错数据，不是崩溃。
static void compact_pool(Entity dead) {
  const auto i = static_cast<std::size_t>(static_cast<std::uint32_t>(dead));
  if (i < g_pool.size()) g_pool.erase(g_pool.begin() + i);
}
// 既毁对象、又返回一个新引用：验证"调用 → 推 epoch → 写返回值"这个顺序。
static Borrowed<Transform> rebind(Entity e) {
  const auto i = static_cast<std::size_t>(static_cast<std::uint32_t>(e));
  if (i < g_pool.size()) g_pool.erase(g_pool.begin());  // 整池前移
  const auto j = i == 0 ? std::size_t{0} : i - 1;
  g_pool[j].x = 42.f;
  return Borrowed<Transform>{&g_pool[j]};
}
// 对照组：**没声明** invalidating ⇒ 不推 epoch，借用继续有效。
// 没有这一条，"每次 extern 都推"也能让上面的报错断言通过——那是假对照。
static void noop_touch() {}

// ---- 字段访问：偏移来自成员指针，只有名字是手抄的 ----
struct Body { Vec3 pos; double hp; std::int64_t shots; bool alive; };
static std::vector<Body> g_bodies(8);
static Borrowed<Body> body_of(Entity e) {
  const auto i = static_cast<std::size_t>(static_cast<std::uint32_t>(e));
  return i < g_bodies.size() ? Borrowed<Body>{&g_bodies[i]}
                             : Borrowed<Body>{nullptr};
}

static Vec3 make_vec3(double x, double y, double z) {
  return Vec3{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
}
static double vec3_len2(Vec3 v) {
  return static_cast<double>(v.x * v.x + v.y * v.y + v.z * v.z);
}
static Vec3 vec3_scale(Vec3 v, double k) {
  return Vec3{v.x * static_cast<float>(k), v.y * static_cast<float>(k),
              v.z * static_cast<float>(k)};
}

// ---- 方向对照用的最小回调桥（只在 --bench 下用）----------------------------
// 宿主侧循环调用一个 Lua 函数 N 次。它刻意**不是** M7 的 API（那是借用/回调
// 那一刀的事），只为回答一个问题：C++→Lua 与 Lua→C++ 的单次成本差多少。
static int c_call_n(state::VM& vm, int base, int narg) {
  if (narg < 2) return 0;
  const Value f = vm.s(base);
  const std::int64_t n = vm.s(base + 1).payload.i;
  for (std::int64_t i = 0; i < n; i++) {
    vm.ensure(base + 2);
    vm.s(base) = f;
    vm.top() = base + 1;
    vm.call(base, 0, 0);
  }
  return 0;
}

static const char* kScript = R"LUA(
assert(add(2, 3) == 5)
assert(scale(4, 2.5) == 10.0)
assert(is_positive(1) == true)
assert(is_positive(-1) == false)
assert(slen("hello") == 5)
assert(greet("world") == "world")
assert(poke(1) == nil)

-- 实参个数是契约的一部分：少传必须报错，不能静默补 nil
local ok, err = pcall(add, 1)
assert(not ok)
assert(string.find(err, "bad argument count", 0, true), err)

-- 类型检查：消息里必须同时有"第几个参数"和"要什么、给的是什么"
local ok2, err2 = pcall(add, 1, "x")
assert(not ok2)
assert(string.find(err2, "bad argument #2", 0, true), err2)
assert(string.find(err2, "integer expected, got string", 0, true), err2)

-- 非整值浮点不能冒充整数（参考 luaL_checkinteger 的规则）
local ok3 = pcall(add, 1, 1.5)
assert(not ok3)

-- boolean 严格：不接 Lua 的假值惯例（0/"" 在 Lua 里是真值，这里必须报错）
-- 强类型标量：type()/tostring/相等/表键/错误文案五条一起验
local e = make_entity(7)
assert(type(e) == "entity", type(e))
assert(tostring(e) == "entity:7", tostring(e))
assert(entity_value(e) == 7)
assert(same_entity(e, make_entity(7)))
assert(e == make_entity(7))
assert(e ~= make_entity(8))
assert(next_entity(e) == make_entity(8))

-- 可以当表键（按值哈希 + 按值相等）
local seen = {}
seen[e] = "here"
assert(seen[make_entity(7)] == "here")
assert(seen[make_entity(8)] == nil)

-- 类型身份要真的挡住误用，而不是"能跑就行"
local oke, erre = pcall(entity_value, 7)
assert(not oke)
assert(string.find(erre, "entity expected, got number", 0, true), erre)
local okm, errm = pcall(add, e, 1)
assert(not okm)
assert(string.find(errm, "integer expected, got entity", 0, true), errm)

-- 两个外部类型的 payload 都是整数：只有 type_id 能区分它们
local okt, errt = pcall(tag_value, make_entity(7))
assert(not okt)
assert(string.find(errt, "tag expected, got entity", 0, true), errt)
assert(tag_value(make_tag(7)) == 7)

-- 借用句柄：C++ 拥有对象，脚本引用它
local t = transform_of(make_entity(3))
assert(type(t) == "Transform", type(t))
assert(tostring(t) == "Transform(borrowed)", tostring(t))
set_pos_x(t, 5)
assert(pos_x(t) == 5)
assert(t == transform_of(make_entity(3)))
assert(t ~= transform_of(make_entity(4)))
-- 同一帧内嵌套调用必须合法（`apply(world.transform(e))` 的形状）：
-- epoch 只在**回到宿主**时推进，不是每次 extern 返回都推进
assert(pos_x(transform_of(make_entity(3))) == 5)
local okc, errc = pcall(pos_x, 7)
assert(not okc)
assert(string.find(errc, "Transform expected, got number", 0, true), errc)

-- 借用不能当表键：键要活得比表达式久，借用按定义活不过本次宿主调用
local seen3 = {}
local okb, errb = pcall(function() seen3[t] = 1 end)
assert(not okb)
assert(string.find(errb, "table index is a borrowed 'Transform' value", 0, true), errb)
assert(seen3[t] == nil)

-- 存进全局，交给**下一个 chunk** 验"过期"（那才是真实的跨帧形状）
saved = t

-- 聚合体：按值进出、按值相等，但**不能当表键**（ADR-0015 决策 2）
local v = make_vec3(1, 2, 3)
assert(type(v) == "Vec3", type(v))
assert(vec3_len2(v) == 14)
assert(v == make_vec3(1, 2, 3))
assert(v ~= make_vec3(1, 2, 4))
local scaled = vec3_scale(v, 2)
assert(scaled == make_vec3(2, 4, 6))

local seen2 = {}
local okk, errk = pcall(function() seen2[v] = 1 end)
assert(not okk)
assert(string.find(errk, "table index is a 'Vec3' value", 0, true), errk)
assert(seen2[v] == nil)          -- 读不报错，只是取不到（与参考对表键一致）

-- 类型身份要双向挡住：Vec3 不是 entity，entity 也不是 Vec3
local okv, errv = pcall(entity_value, v)
assert(not okv)
assert(string.find(errv, "entity expected, got Vec3", 0, true), errv)
local okw, errw = pcall(vec3_len2, make_entity(1))
assert(not okw)
assert(string.find(errw, "Vec3 expected, got entity", 0, true), errw)

-- tostring 稳定、不含地址（字段访问那一刀之前只能打字节）
local sv = tostring(v)
assert(string.find(sv, "Vec3:", 0, true), sv)
assert(sv == tostring(make_vec3(1, 2, 3)), sv)

assert(flip(true) == false and flip(false) == true)
local ok4, err4 = pcall(flip, "yes")
assert(not ok4)
assert(string.find(err4, "boolean expected, got string", 0, true), err4)

print("ffi_host: ok")
)LUA";

static const char* kBench = R"LUA(
local N = 1000000
local body = function(x) return x end
local s = 0

local t0 = os.clock()
for i = 0, N - 1 do s = body(s) end
local d1 = (os.clock() - t0) / N * 1e9

local t1 = os.clock()
call_n(body, N)
local d2 = (os.clock() - t1) / N * 1e9

local t2 = os.clock()
for i = 0, N - 1 do s = add(s, 1) end
local d3 = (os.clock() - t2) / N * 1e9

print(string.format("lua->lua %6.1f ns   cpp->lua %6.1f ns   lua->cpp %6.1f ns",
                    d1, d2, d3))
)LUA";

// ---- 宿主异常（C++ → Lua 的方向，ADR-0015 决策 9）----
static state::VM* g_vm = nullptr;

static std::int64_t boom(std::int64_t v) {
  if (v == 6) throw std::runtime_error("宿主内部炸了：细节只进 stderr");
  return v;
}
/// 声明了 invalidates_borrows 却抛异常：改了一半的池子比改完的更危险。
static std::int64_t boom_invalidating(std::int64_t v) {
  throw std::runtime_error("改了一半就抛");
}
/// 没声明 invalidates_borrows 却抛异常：**不能**让借用失效（对照组）。
static void noop_boom() { throw 42; }  // 顺带盖 catch(...) 那一支
/// 模拟"宿主回调 Lua、Lua 里报了错"——那正是 VM 自己抛的形状。
/// 直接构造 Raise 而不是真去回调 Lua：异常通道的 public 入口马上要收掉
/// （决策 10），而这一支要验的是 **catch 的次序**，不是谁抛的。
static std::int64_t raise_through(std::int64_t) {
  Value v;
  g_vm->set_str(&v, "raise 原样上抛 不该被换成宿主异常");
  g_vm->push(v);
  throw Raise{SlotIndex{g_vm->cur->thread.top - 1}, DeoptReason::Error};
}

// 第五个 chunk：宿主异常。
static const char* kHostErr = R"LUA(
-- ① 宿主抛的 C++ 异常必须变成一条**Lua 错误**，pcall 接得住。
--    没有边界那道 catch 时它直接穿到宿主，而实测 VM 会留下脏帧却"还能跑"。
local ok, err = pcall(boom, 6)
assert(not ok, "宿主异常没被 pcall 接住")
assert(string.find(err, "error in host function 'boom'", 0, true), err)
-- ② 抛出点不许分配 ⇒ 消息是注册期 intern 的固定串，**没有**位置前缀
--    （拼前缀要分配，而异常源可能就是内存不足）。位置由消息处理函数补：
--    下面 xpcall + debug.traceback 那格验的就是"位置仍然拿得到"。
--    用**精确相等**：多一个前缀就不相等，而 string.find 会放过带前缀的版本。
assert(err == "error in host function 'boom'", err)
-- ②b 位置不是没有，而是换了拿法：消息处理函数跑在抛出之后，栈还在 ⇒
--     traceback 里有宿主函数那一级。
-- 位置赋值，不用 select(2,…)：本方言的 select 是 0-based，那个取的是第三个值
local okx, traced = xpcall(boom, debug.traceback, 6)
assert(not okx)
assert(string.find(traced, "error in host function", 0, true), traced)
assert(string.find(traced, "ffi_err", 0, true), traced)

-- ③ 非 std::exception（catch(...) 那一支）也要接住，且带上函数名
local ok2, err2 = pcall(noop_boom)
assert(not ok2 and string.find(err2, "error in host function 'noop_boom'", 0, true),
       err2)

-- ④ Raise 必须**原样上抛**：那是脚本自己的错误，换成宿主异常就是把消息吞掉
local okr, errr = pcall(raise_through, 0)
assert(not okr, "Raise 没穿过来")
assert(string.find(errr, "原样上抛", 0, true), errr)
assert(not string.find(errr, "host function", 0, true), errr)

-- ⑤ 对照组：**没声明** invalidating 的函数抛异常，借用不能失效
local b1 = body_of(make_entity(2))
b1.hp = 55
local okn = pcall(noop_boom)
assert(not okn, "格⑤ noop_boom 竟然没抛")
-- **读要包在 pcall 里**：借用若失效，`b1.hp` 自己就抛了，assert 根本拿不到
-- 条件值，报出来的是裸的 "attempt to read a stale..."，看不出是哪格判红。
local ok5, v5 = pcall(function() return b1.hp end)
assert(ok5, "格⑤ 对照组失效：没声明 invalidating 的函数抛异常，借用竟然过期了")
assert(v5 == 55, v5)

-- ⑥ 声明了的：抛异常也算毁对象，epoch 必须推进
--    （"改了一半"之后借用还指向合法内存，里面是别人的组件）
local b2 = body_of(make_entity(3))
b2.hp = 66
local oki = pcall(boom_invalidating, 0)
assert(not oki)
local oks, errs = pcall(function() return b2.hp end)
assert(not oks, "格⑥ 改一半就抛之后借用竟然还能用")
-- **精确相等**，不是 find "stale borrow"：字段路径的文案带类型名
-- （"a stale 'Body' borrow"），与参数路径的 ("got a stale borrow") 不是一个串。
-- 上一版拿参数路径的子串去匹配字段路径，匹配不到 ⇒ assert 把 errs 当消息抛出，
-- 看起来像"借用读取的错误逃出了 pcall"，其实是断言自己红了。
assert(errs == "attempt to read a stale 'Body' borrow", errs)

-- ⑦ 一轮全量回收：脏帧会让 GC 沿帧把**死栈槽**当根（槽被复用时还会标到
--    半写的 Value）。asan 构建下这一步顺带是 UAF 探测器。
collectgarbage("collect")
collectgarbage("collect")

-- ⑧ 之后一切正常
assert(boom(3) == 3)
print("ffi_host: host exceptions contained")
)LUA";

// 第四个 chunk：字段访问。
static const char* kFields = R"LUA(
-- 外部类型的元表是 C++ 侧的裸指针，GC 只靠 VM 的根钩子看得见它。
-- 不标根的话：这一轮全量回收把元表收掉，后面的 `b.hp` 就找不到 __index
-- （asan 构建下是直接 UAF 报告）。所以**先收一轮再用字段**。
collectgarbage("collect")
collectgarbage("collect")

local b = body_of(make_entity(1))
assert(type(b) == "Body", type(b))

b.hp = 100
b.shots = 7
b.alive = true
b.pos = make_vec3(1, 2, 3)
assert(b.hp == 100)
assert(b.shots == 7)
assert(b.alive == true)

-- 聚合体字段读出来是**副本**
local p = b.pos
assert(type(p) == "Vec3", type(p))
assert(p.x == 1 and p.y == 2 and p.z == 3)
assert(b.pos.x == 8 - 7)          -- 嵌套读

-- 按值副本不可写（C++ 同规：get_vec3().x = 5 也编译不过）
local ok, err = pcall(function() p.x = 9 end)
assert(not ok)
assert(string.find(err, "it is a copy", 0, true), err)
-- 改了副本不影响原对象
assert(b.pos.x == 1)

-- 未知字段 = nil（与表一致，不报错）
assert(b.missing == nil)
-- 未知字段不可写（写是改宿主对象，静默新增字段等于把布局事实丢掉）
local oku, erru = pcall(function() b.nope = 1 end)
assert(not oku)
assert(string.find(erru, "undeclared field", 0, true), erru)

-- 整体写回是合法的（换整个值，不是改副本）
b.pos = make_vec3(8, 8, 8)
assert(b.pos.x == 8 and b.pos.z == 8)

-- 字段类型不符：integer 字段不收非整值浮点
local okt, errt = pcall(function() b.shots = 1.5 end)
assert(not okt)
assert(string.find(errt, "integer expected for field 'shots'", 0, true), errt)
local okb, errb = pcall(function() b.alive = 1 end)
assert(not okb)
assert(string.find(errb, "boolean expected for field 'alive'", 0, true), errb)

print("ffi_host: field access ok")
)LUA";

// 第三个 chunk：契约 B。放在最后是因为它会搬动池子，前面的断言都依赖原索引。
static const char* kContractB = R"LUA(
local t5 = transform_of(make_entity(5))
set_pos_x(t5, 11)
assert(pos_x(t5) == 11)

-- 对照组：没声明 invalidating 的函数**不能**让借用失效。
-- 少了这一条，"每次 extern 返回都推 epoch"也能骗过下面所有断言。
noop_touch()
assert(pos_x(t5) == 11)

-- 声明了的：之前发出去的借用当场作废
compact_pool(make_entity(2))
local oki, erri = pcall(pos_x, t5)
assert(not oki)
assert(string.find(erri, "stale borrow", 0, true), erri)

-- 既毁对象又返回新引用的函数：返回的那个必须当场可用
-- （这条钉住顺序：调用 → 推 epoch → 写返回值。反过来写就立刻过期）
local fresh = rebind(make_entity(1))
assert(pos_x(fresh) == 42, pos_x(fresh))
print("ffi_host: contract B enforced")
)LUA";

static const char* kStaleScript = R"LUA(
-- `saved` 是上一帧存进全局的借用句柄。宿主已经返回过一次 ⇒ epoch 已推进 ⇒
-- 解引用必须报错。**不报错就是假对照**：值可能还是对的（池子还活着），
-- 但那是已释放/已复用的引用，下一次宿主改动池子就是 UAF。
assert(type(saved) == "Transform")
local ok, err = pcall(pos_x, saved)
assert(not ok, "stale borrow must fail, got " .. tostring(ok))
assert(string.find(err, "stale borrow", 0, true), err)
-- 重新取一份就又能用（同一帧内）
local fresh = transform_of(make_entity(3))
assert(pos_x(fresh) == 5)
print("ffi_host: stale borrow rejected")
)LUA";

static int run_chunk(state::VM& vm, ast::Arena& arena, const char* src,
                     const char* name) {
  parse::Parser::Options o;
  parse::Parser p(src, name, arena, o);
  auto chunk = p.parse_chunk();
  if (!chunk) {
    std::fprintf(stderr, "ffi_host: compile error: %s\n",
                 chunk.error().body.c_str());
    return 1;
  }
  const int func = load::load_main(vm, p.take_proto());
  auto r = vm.try_call(func, 0, state::kMultRet);
  if (!r) {
    const Value& e = vm.s(static_cast<int>(r.error().value.raw()));
    std::fprintf(stderr, "ffi_host: error: %s\n",
                 is_string(&e) ? std::string(vm.string_view_of(e)).c_str()
                               : "<non-string error>");
    return 1;
  }
  return 0;
}

int main(int argc, char** argv) {
  gc::RootTable roots;
  gc::Collector collector{roots};
  state::VM vm{collector};
  ast::Arena arena;
  load::open(vm);
  libs::open(vm);

  ffi::Scalar<Entity>(vm, "entity");   // 类型必须在用到它之前注册
  ffi::Extern(vm, "make_entity", &make_entity);
  ffi::Extern(vm, "entity_value", &entity_value);
  ffi::Extern(vm, "same_entity", &same_entity);
  ffi::Extern(vm, "next_entity", &next_entity);
  ffi::Borrowable<Transform>(vm, "Transform");
  ffi::Extern(vm, "transform_of", &transform_of);
  ffi::Extern(vm, "pos_x", &pos_x);
  ffi::Extern(vm, "set_pos_x", &set_pos_x);
  ffi::Extern(vm, "compact_pool", &compact_pool,
              {.invalidates_borrows = true});
  ffi::Extern(vm, "rebind", &rebind, {.invalidates_borrows = true});
  ffi::Extern(vm, "noop_touch", &noop_touch);
  g_vm = &vm;
  ffi::Extern(vm, "boom", &boom);
  ffi::Extern(vm, "boom_invalidating", &boom_invalidating,
              {.invalidates_borrows = true});
  ffi::Extern(vm, "noop_boom", &noop_boom);
  ffi::Extern(vm, "raise_through", &raise_through);
  // 顺序承重：Body 的 pos 字段类型是 Vec3，注册 Body 时 Vec3 必须已经注册
  // （否则 registered_id 当场炸——这是刻意的，静默当成未知类型等于
  // `b.pos` 返回一个没有身份的值）。
  ffi::Aggregate<Vec3>(vm, "Vec3")
      .Field("x", &Vec3::x)
      .Field("y", &Vec3::y)
      .Field("z", &Vec3::z);
  ffi::Borrowable<Body>(vm, "Body")
      .Field("pos", &Body::pos)
      .Field("hp", &Body::hp)
      .Field("shots", &Body::shots)
      .Field("alive", &Body::alive);
  ffi::Extern(vm, "body_of", &body_of);
  ffi::Extern(vm, "make_vec3", &make_vec3);
  ffi::Extern(vm, "vec3_len2", &vec3_len2);
  ffi::Extern(vm, "vec3_scale", &vec3_scale);
  ffi::Scalar<Tag>(vm, "tag");
  ffi::Extern(vm, "make_tag", &make_tag);
  ffi::Extern(vm, "tag_value", &tag_value);

  ffi::Extern(vm, "add", &add);
  ffi::Extern(vm, "scale", &scale);
  ffi::Extern(vm, "is_positive", &is_positive);
  ffi::Extern(vm, "flip", &flip);
  ffi::Extern(vm, "slen", &slen);
  ffi::Extern(vm, "greet", &greet);
  ffi::Extern(vm, "poke", &poke);

  load::set_cfn(vm, "call_n", c_call_n);

  if (argc > 1 && std::string_view(argv[1]) == "--bench") {
    return run_chunk(vm, arena, kBench, "@ffi_bench");
  }
  if (run_chunk(vm, arena, kScript, "@ffi_host") != 0) return 1;
  // 第二个 chunk = "下一帧"。宿主返回过一次之后，上一帧存下来的借用句柄
  // 必须已经过期（epoch 推进）。这是借用 epoch 唯一能被验到的形状——同一个
  // chunk 里造不出"回到宿主再进来"。
  if (run_chunk(vm, arena, kStaleScript, "@ffi_stale") != 0) return 1;
  if (run_chunk(vm, arena, kFields, "@ffi_fields") != 0) return 1;
  if (run_chunk(vm, arena, kContractB, "@ffi_contract_b") != 0) return 1;

  // 第五个 chunk + **帧表必须回到静止值**。这条判据直接钉在被修的东西上：
  // 实测没有边界 catch 时，宿主异常穿过 VM 之后调用帧从 0 涨到 3、top 不回零，
  // 而**下一个 chunk 照样能跑**（脏帧的代价是延迟发作的：错误位置、GC 标根、
  // `<close>` 不跑）。所以"没崩"不是判据，"帧表清空"才是。
  const std::size_t frames_before = vm.cis().size();
  const int top_before = vm.cur->thread.top;
  // **这里必须自己接住逃逸的异常**，否则摘掉边界之后进程直接 std::terminate：
  // 探针照样变红，但红的理由是"没人接异常"，而不是登记的那条"留下脏帧"。
  // 本仓的规矩是"抓到了"还要"按登记的道理抓到"（AGENTS §5）。接住之后先查
  // 帧表与栈顶，让脏帧的证据先打出来，再报逃逸。
  bool escaped = false;
  try {
    if (run_chunk(vm, arena, kHostErr, "@ffi_err") != 0) return 1;
  } catch (const std::exception& e) {
    escaped = true;
    std::fprintf(stderr, "ffi_host: 宿主异常穿到了宿主侧：%s\n", e.what());
  } catch (...) {
    escaped = true;
    std::fprintf(stderr, "ffi_host: 宿主异常穿到了宿主侧（非 std::exception）\n");
  }
  if (vm.cis().size() != frames_before) {
    std::fprintf(stderr,
                 "ffi_host: 宿主异常之后调用帧没清空：%zu → %zu\n",
                 frames_before, vm.cis().size());
    return 1;
  }
  if (vm.cur->thread.top != top_before) {
    std::fprintf(stderr, "ffi_host: 宿主异常之后栈顶没收回：%d → %d\n",
                 top_before, vm.cur->thread.top);
    return 1;
  }
  if (escaped) return 1;  // 帧表干净却逃逸了：边界没接住，也是红
  return 0;
}
