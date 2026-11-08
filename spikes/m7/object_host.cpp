// object_host —— "选定的 C++ 类型 + 成员函数" 的最小验收。
//
// 只许 import lua.embed（与 ffi_host 同一条窄接口判据）。这里验证两条形状：
//   1. **宿主拥有的对象 + 成员函数**：`Borrowable<Widget>` + `Method<&Widget::f>`
//      ⇒ Lua 里 `w:inc()` / `w:get()`；
//   2. **计算出来的 >16B 值**：`glm::mat4` 走 `Boxed<Mat4>`（UData，GC 拥有），
//      `m1 * m2` 的结果不是借用、不会在 extern 返回时消失。
//
// Widget 故意是普通宿主对象（不是 VM 拥有）：任意对象的第一档是借用；
// `close` / 公共 Lua Base 基类那一档等有真实消费者再做。
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

#include <glm/glm.hpp>

import lua.embed;

using namespace lua;
using ffi::Borrowed;

struct Widget {
  std::int64_t count = 0;
  glm::mat4 matrix = glm::mat4(1.0f);

  void inc() { ++count; }
  std::int64_t get() const { return count; }
  std::int64_t add(std::int64_t k) {
    count += k;
    return count;
  }
};

static Widget g_widget;

static Borrowed<Widget> widget() { return Borrowed<Widget>{&g_widget}; }

static std::int64_t g_destroyed = 0;
static std::int64_t g_shared_destroyed = 0;

// VM 拥有的对象：`OwnedType` + `Owned<T>` + `close`。基类 `lua::Object` 提供
// 虚析构；数据用成员函数访问（有虚基类 ⇒ 不是 standard-layout，不能算字段偏移）。
struct OwnedWidget : Object {
  std::int64_t n = 0;
  explicit OwnedWidget(std::int64_t v) : n(v) {}
  ~OwnedWidget() override { ++g_destroyed; }

  void inc() { ++n; }
  std::int64_t get() const { return n; }
  std::int64_t add(std::int64_t k) {
    n += k;
    return n;
  }
};

static std::int64_t destroyed() { return g_destroyed; }

static ffi::Owned<OwnedWidget> owned_widget_new(std::int64_t n) {
  return ffi::Owned<OwnedWidget>(new OwnedWidget(n));
}

// C++/Lua 共主：C++ 侧留一份 shared_ptr，Lua 的 close 只释放 Lua 那份。
struct SharedWidget : SharedObject<SharedWidget> {
  std::int64_t n = 0;
  explicit SharedWidget(std::int64_t v) : n(v) {}
  ~SharedWidget() { ++g_shared_destroyed; }
  void inc() { ++n; }
  std::int64_t get() const { return n; }
};
static std::shared_ptr<SharedWidget> g_shared_keep;

static ffi::Shared<SharedWidget> shared_widget_new(std::int64_t n) {
  return ffi::Shared<SharedWidget>::make(n);
}
static void keep_shared(ffi::SharedRef<SharedWidget> w) {
  g_shared_keep = w.owner;
}
static void release_keep() { g_shared_keep.reset(); }
static std::int64_t shared_destroyed() { return g_shared_destroyed; }

// vec4 / mat4 的宿主函数直接写在这里：本 spike 测的是 FFI 的值/借用/boxed
// 三档，不是 vecmath 库本身。真实库里这些住在 lua.vecmath。
static glm::vec4 vec4_new(double x, double y, double z, double w) {
  return glm::vec4(static_cast<float>(x), static_cast<float>(y),
                   static_cast<float>(z), static_cast<float>(w));
}
static glm::vec4 vec4_add(glm::vec4 a, glm::vec4 b) { return a + b; }
static bool vec4_equals(glm::vec4 a, glm::vec4 b) { return a == b; }

static glm::mat4 mat4_identity() { return glm::mat4(1.0f); }
static glm::mat4 mat4_from_cols(glm::vec4 c0, glm::vec4 c1, glm::vec4 c2,
                                glm::vec4 c3) {
  return glm::mat4(c0, c1, c2, c3);
}
static glm::mat4 mat4_mul(glm::mat4 a, glm::mat4 b) { return a * b; }
static glm::vec4 mat4_mul_vec(glm::mat4 m, glm::vec4 v) { return m * v; }
static bool mat4_equals(glm::mat4 a, glm::mat4 b) { return a == b; }
static double mat4_at(glm::mat4 m, std::int64_t col, std::int64_t row) {
  return static_cast<double>(m[static_cast<glm::length_t>(col)]
                              [static_cast<glm::length_t>(row)]);
}

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "用法: object_host <脚本.lua>\n");
    return 2;
  }
  std::ifstream in(argv[1], std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "object_host: 读不到 %s\n", argv[1]);
    return 2;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  const std::string src = ss.str();

  embed::State st;

  // 顺序承重：Widget 的 matrix 字段类型是 Mat4，Mat4 必须先注册。
  // Vec4（inline 值）+ Mat4（boxed 值）。
  st.Aggregate<glm::vec4>("Vec4")
      .Field<&glm::vec4::x>()
      .Field<&glm::vec4::y>()
      .Field<&glm::vec4::z>()
      .Field<&glm::vec4::w>();
  st.Boxed<glm::mat4>("Mat4");

  // Widget：宿主拥有，字段 + 成员函数。
  st.Borrowable<Widget>("Widget")
      .Field<&Widget::count>()
      .Field<&Widget::matrix>();
  st.Extern("widget", &widget);
  st.Method<&Widget::inc>("Widget", "inc");
  st.Method<&Widget::get>("Widget", "get");
  st.Method<&Widget::add>("Widget", "add");

  st.Extern("vec4_new", &vec4_new);
  st.Extern("vec4_add", &vec4_add);
  st.Extern("vec4_equals", &vec4_equals);

  st.Extern("mat4_identity", &mat4_identity);
  st.Extern("mat4_from_cols", &mat4_from_cols);
  st.Extern("mat4_mul", &mat4_mul);
  st.Extern("mat4_mul_vec", &mat4_mul_vec);
  st.Extern("mat4_equals", &mat4_equals);
  st.Extern("mat4_at", &mat4_at);

  // VM 拥有的对象：构造返回 Owned<T>，方法用 Borrowed<T>，close 幂等。
  st.OwnedType<OwnedWidget>("OwnedWidget");
  st.Extern("owned_widget", &owned_widget_new);
  st.Extern("destroyed", &destroyed);
  st.Method<&OwnedWidget::inc>("OwnedWidget", "inc");
  st.Method<&OwnedWidget::get>("OwnedWidget", "get");
  st.Method<&OwnedWidget::add>("OwnedWidget", "add");
  st.Close<OwnedWidget>("OwnedWidget");

  st.SharedType<SharedWidget>("SharedWidget");
  st.Extern("shared_widget", &shared_widget_new);
  st.Extern("keep_shared", &keep_shared);
  st.Extern("release_keep", &release_keep);
  st.Extern("shared_destroyed", &shared_destroyed);
  st.Method<&SharedWidget::inc>("SharedWidget", "inc");
  st.Method<&SharedWidget::get>("SharedWidget", "get");
  st.Close<SharedWidget>("SharedWidget");

  const embed::Outcome r = st.run(src, "@object_host");
  if (!r.ok) {
    std::fprintf(stderr, "object_host: 运行错误 %s\n", r.message.c_str());
    return 1;
  }
  return 0;
}
