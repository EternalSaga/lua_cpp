// luapp-dap —— 本方言的调试适配器（DAP over stdio）。
//
// 调试器直接跑在**同一个进程**里：`luapp-dap` 自己装配一台 VM，用
// `debug.sethook` 装一个 C 钩子，钩子在每一行停下并处理 DAP 请求。这样
// 栈、局部变量、上值、表都能直接读，不需要另造一个"调试版解释器"。
//
// 线程模型：
//   · 主线程读写 DAP（Content-Length framing）；
//   · 调试线程拥有 VM。暂停时它在钩子里阻塞，主线程把 stackTrace/scopes/
//     variables/evaluate 转发过去，由调试线程在**暂停现场**回答；
//   · 脚本的 stdout 被接到一根管道，由读线程转成 DAP `output` 事件，
//     避免 `print` 把协议流写坏。
#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <unistd.h>

#include "json.hpp"
#include "protocol.hpp"

import lua.core;
import lua.err;
import lua.obj;
import lua.gc;
import lua.state;
import lua.vm;
import lua.load;
import lua.libs;
import lua.parse;
import lua.ast;
import lua.lex;
import lua.proto;

using editor::Json;
using lua::state::VM;

namespace {

// ---------------------------------------------------------------------------
// 主线程与调试线程之间的共享状态
// ---------------------------------------------------------------------------
struct Command {
  std::string name;
  Json args;
  bool done = false;
  bool acked = false;
  bool success = true;
  std::string error;
  Json body = Json::object();
};

struct Breakpoint {
  std::int64_t line = 0;  // dialect 0-based
  bool verified = true;
};

struct Shared {
  std::mutex out_mu;
  std::mutex send_mu;
  FILE* out = stdout;
  std::int64_t seq = 0;
  bool lines_start_at_1 = true;
  bool columns_start_at_1 = true;

  std::mutex mu;
  std::condition_variable cv;
  std::condition_variable ack_cv;
  std::deque<std::shared_ptr<Command>> commands;
  std::map<std::string, std::vector<Breakpoint>> breakpoints;
  std::atomic<bool> pause_requested{false};
  std::atomic<bool> terminate{false};
  std::atomic<bool> paused{false};
  std::atomic<bool> done{false};
  std::atomic<VM*> vm{nullptr};
  std::function<void()> flush_output;
  std::string program;
  std::string cwd;
  std::vector<std::string> args;
  bool stop_on_entry = false;
  bool strict = true;
  bool no_debug = false;

  void send(Json msg) {
    std::lock_guard<std::mutex> lock(send_mu);
    msg["seq"] = ++seq;
    editor::write_message(out, msg.dump(-1, ' ', false, Json::error_handler_t::replace),
                          out_mu);
  }
  void event(std::string name, Json body = Json::object()) {
    send(Json{{"type", "event"},
              {"event", std::move(name)},
              {"body", std::move(body)}});
  }
  void response(std::int64_t request_seq, std::string command, Json body,
                bool success = true, std::string message = "") {
    Json m{{"type", "response"},
           {"request_seq", request_seq},
           {"command", std::move(command)},
           {"success", success}};
    if (success) m["body"] = std::move(body);
    else m["message"] = std::move(message);
    send(std::move(m));
  }
  std::int64_t dap_line(std::int64_t dialect_line) const {
    return dialect_line + (lines_start_at_1 ? 1 : 0);
  }
  std::int64_t dialect_line(std::int64_t dap) const {
    return dap - (lines_start_at_1 ? 1 : 0);
  }
};

Shared g_sh;

// ---------------------------------------------------------------------------
// 脚本 stdout → DAP output 事件
// ---------------------------------------------------------------------------
class OutputPipe {
 public:
  void begin(Shared& sh) {
    std::lock_guard<std::mutex> lock(mu_);
    std::fflush(stdout);
    saved_ = ::dup(STDOUT_FILENO);
    int fds[2];
    if (::pipe(fds) != 0) {
      if (saved_ >= 0) {
        ::close(saved_);
        saved_ = -1;
      }
      return;
    }
    ::dup2(fds[1], STDOUT_FILENO);
    ::close(fds[1]);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    read_fd_ = fds[0];
    reader_ = std::thread([this, &sh] {
      char buf[4096];
      for (;;) {
        const ssize_t n = ::read(read_fd_, buf, sizeof buf);
        if (n <= 0) break;
        sh.event("output", Json{{"category", "stdout"},
                                {"output", std::string(
                                    buf, static_cast<std::size_t>(n))}});
      }
    });
  }

  /// 排干脚本 stdout 并恢复 fd 1。**必须在发送 terminated 之前调用**：
  /// 否则 output 事件可能排在 terminated 后面，客户端会直接丢掉。
  void finish() {
    std::lock_guard<std::mutex> lock(mu_);
    if (finished_) return;
    finished_ = true;
    std::fflush(stdout);
    if (saved_ >= 0) {
      ::dup2(saved_, STDOUT_FILENO);
      ::close(saved_);
      saved_ = -1;
    }
    if (reader_.joinable()) reader_.join();
    if (read_fd_ >= 0) {
      ::close(read_fd_);
      read_fd_ = -1;
    }
  }

  void stop() { finish(); }
  ~OutputPipe() { stop(); }

 private:
  std::mutex mu_;
  bool finished_ = false;
  int saved_ = -1;
  int read_fd_ = -1;
  std::thread reader_;
};

// ---------------------------------------------------------------------------
// 值的显示
// ---------------------------------------------------------------------------
std::string value_type(VM& vm, const lua::Value& v) {
  return std::string(vm.typename_of(v));
}

std::string escape_string(std::string_view s, std::size_t max = 240) {
  std::string out = "\"";
  std::size_t n = 0;
  for (unsigned char c : s) {
    if (n++ >= max) {
      out += "...";
      break;
    }
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof buf, "\\x%02x", c);
          out += buf;
        } else {
          out += static_cast<char>(c);
        }
    }
  }
  out += '"';
  return out;
}

std::string pointer_of(const void* p) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "0x%llx",
                static_cast<unsigned long long>(
                    reinterpret_cast<std::uintptr_t>(p)));
  return buf;
}

std::string render_value(VM& vm, const lua::Value& v, int depth);

std::string render_table(VM& vm, lua::obj::Table* t, int depth) {
  std::string out = "table: " + pointer_of(t);
  if (depth < 4) {
    std::uint64_t n = 0;
    lua::Value k{}, nk, nv;
    while (n < 8 && vm.gc_.t_next(t, k, nk, nv)) {
      if (n == 0) out += " {";
      else out += ", ";
      out += render_value(vm, nk, depth + 1);
      out += " = ";
      out += render_value(vm, nv, depth + 1);
      ++n;
      k = nk;
    }
    if (n > 0) out += "}";
  }
  return out;
}

std::string render_value(VM& vm, const lua::Value& v, int depth) {
  switch (v.tt) {
    case lua::tt::VNIL: return "nil";
    case lua::tt::VTRUE: return "true";
    case lua::tt::VFALSE: return "false";
    case lua::tt::VNUMINT: return std::to_string(v.payload.i);
    case lua::tt::VNUMFLT: {
      char buf[40];
      std::snprintf(buf, sizeof buf, "%.17g", v.payload.n);
      return buf;
    }
    default: break;
  }
  if (lua::is_string(&v)) return escape_string(vm.string_view_of(v));
  if (lua::is_table(&v))
    return render_table(vm, lua::obj::gco2t(lua::gc_value(&v)), depth);
  if (lua::state::is_lclosure(&v) || lua::state::is_cclosure(&v))
    return "function: " + pointer_of(lua::gc_value(&v));
  if (lua::state::is_lcfunction(&v)) {
    char buf[40];
    std::snprintf(buf, sizeof buf, "function: %p", v.payload.p);
    return buf;
  }
  return value_type(vm, v) + ": " + pointer_of(lua::gc_value_n(&v));
}

bool is_expandable(const lua::Value& v) { return lua::is_table(&v); }

// ---------------------------------------------------------------------------
// 调试线程
// ---------------------------------------------------------------------------
struct Frame {
  std::size_t ci_index = 0;
  const lua::state::CallInfo* ci = nullptr;
  const lua::proto::Proto* p = nullptr;
  std::string source;
  std::int64_t line = 0;
  std::string name;
};

class Debugger {
 public:
  explicit Debugger(Shared& sh) : sh_(sh) {}
  void run();
  void on_line(VM& vm, std::int64_t line);

 private:
  Shared& sh_;

  enum class Mode { Continue, StepIn, StepOver, StepOut };
  Mode mode_ = Mode::Continue;
  int step_depth_ = 0;
  bool entry_pending_ = false;

  std::vector<Frame> frames_;
  std::int64_t stop_line_ = 0;
  std::string stop_file_;
  std::vector<std::vector<std::string>> source_lines_;
  std::map<std::string, std::size_t> source_index_;

  struct Ref {
    enum class Kind { Locals, Upvalues, Globals, Table } kind =
        Kind::Locals;
    std::size_t frame = 0;
    lua::Value table{};
    int depth = 0;
    std::string label;
  };
  std::map<int, Ref> refs_;
  int next_ref_ = 1;

  std::string normalize(std::string_view p);
  std::string source_of(const lua::proto::Proto& p);
  std::vector<Frame> capture_frames(VM& vm);
  std::string frame_name(const lua::proto::Proto& p, const std::string& src);
  const std::vector<std::string>& lines_for(const std::string& path);

  void install_hook(VM& vm);
  void install_arg(VM& vm);
  void serve_paused(VM& vm, const char* reason);
  bool should_stop(VM& vm, const std::string& file, std::int64_t line,
                   int depth, const char*& reason);
  void send_stopped(const char* reason, const std::string& text = "");

  void respond(const std::shared_ptr<Command>& c, Json body);
  void fail(const std::shared_ptr<Command>& c, std::string message);

  int register_ref(Ref ref);
  Json make_variable(VM& vm, const std::string& name, const lua::Value& v,
                     int depth);
  Json variables_locals(VM& vm, std::size_t frame);
  Json variables_upvalues(VM& vm, std::size_t frame);
  Json variables_globals(VM& vm);
  Json variables_table(VM& vm, const lua::Value& table, int depth);
  Json evaluate(VM& vm, std::size_t frame, const std::string& expr);
  std::optional<lua::Value> lookup_simple(VM& vm, std::size_t frame,
                                          const std::string& expr);
};

Debugger* g_dbg = nullptr;

int dap_hook(VM& vm, int base, int narg) {
  (void)narg;
  if (g_dbg == nullptr) return 0;
  const lua::Value ev = vm.s(base);
  if (!lua::is_string(&ev) || vm.string_view_of(ev) != "line") return 0;
  const lua::Value lv = vm.s(base + 1);
  if (!lua::is_integer(&lv)) return 0;
  g_dbg->on_line(vm, lv.payload.i);
  return 0;
}

std::string Debugger::normalize(std::string_view p) {
  std::string s(p);
  if (s.empty()) return s;
  if (s[0] != '/') s = sh_.cwd + "/" + s;
  return editor::normalize_path(s);
}

std::string Debugger::source_of(const lua::proto::Proto& p) {
  std::string_view src = p.source ? std::string_view(*p.source)
                                  : std::string_view{};
  if (!src.empty() && src.front() == '@') return normalize(src.substr(1));
  // `=...`（命令行/字符串 chunk）没有文件路径：统一落到程序文件上。
  return sh_.program;
}

const std::vector<std::string>& Debugger::lines_for(const std::string& path) {
  auto it = source_index_.find(path);
  if (it != source_index_.end()) return source_lines_[it->second];
  std::vector<std::string> lines;
  std::ifstream in(path);
  std::string line;
  while (std::getline(in, line)) lines.push_back(line);
  source_index_[path] = source_lines_.size();
  source_lines_.push_back(std::move(lines));
  return source_lines_.back();
}

std::string Debugger::frame_name(const lua::proto::Proto& p,
                                 const std::string& src) {
  if (p.linedefined == -1) return "main chunk";
  const auto& lines = lines_for(src);
  if (p.linedefined >= 0 &&
      static_cast<std::size_t>(p.linedefined) < lines.size()) {
    std::string text = lines[static_cast<std::size_t>(p.linedefined)];
    // 去掉缩进与尾随空白，作为可读标签。
    std::size_t a = text.find_first_not_of(" \t");
    if (a != std::string::npos) text = text.substr(a);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' ||
                             text.back() == '\r'))
      text.pop_back();
    if (!text.empty()) return text;
  }
  std::string base = src;
  const auto slash = base.find_last_of('/');
  if (slash != std::string::npos) base = base.substr(slash + 1);
  return "function " + base + ":" + std::to_string(p.linedefined + 1);
}

std::vector<Frame> Debugger::capture_frames(VM& vm) {
  std::vector<Frame> out;
  auto& cis = vm.cis();
  for (std::size_t i = cis.size(); i-- > 0;) {
    const auto& ci = cis[i];
    if (ci.is_c || ci.p == nullptr || ci.p->src == nullptr) continue;
    Frame f;
    f.ci_index = i;
    f.ci = &ci;
    f.p = ci.p->src;
    f.source = source_of(*f.p);
    const int pc = ci.pc > 0 ? static_cast<int>(ci.pc) - 1 : 0;
    f.line = lua::proto::get_func_line(*f.p, pc);
    f.name = frame_name(*f.p, f.source);
    out.push_back(std::move(f));
  }
  return out;
}

void Debugger::install_hook(VM& vm) {
  lua::load::set_cfn(vm, "__luapp_dap_hook", &dap_hook);
  std::string err;
  const int f = lua::load::load_text_chunk(
      vm, "debug.sethook(__luapp_dap_hook, 'l')", "=dap-hook", "t", err,
      /*strict=*/false, nullptr);
  if (f < 0) {
    sh_.event("output", Json{{"category", "stderr"},
                             {"output", "cannot install hook: " + err + "\n"}});
    return;
  }
  auto r = vm.try_call(f, 0, 0);
  if (!r) {
    const lua::Value e = vm.s(static_cast<int>(r.error().value.raw()));
    std::string msg = lua::is_string(&e) ? std::string(vm.string_view_of(e))
                                         : "cannot install hook";
    sh_.event("output",
              Json{{"category", "stderr"}, {"output", msg + "\n"}});
  }
  vm.top() = 0;
}

void Debugger::install_arg(VM& vm) {
  const std::size_t n = sh_.args.size() + 1;
  const int slot = vm.top();
  vm.ensure(slot + 1);
  lua::obj::Table* t = vm.gc_.new_table(static_cast<std::uint32_t>(n), 0);
  lua::set_gc(&vm.s(slot), reinterpret_cast<lua::GCObject*>(t));
  vm.top() = slot + 1;
  auto put = [&](std::int64_t idx, const std::string& v) {
    lua::Value key, val;
    lua::set_int(&key, idx);
    vm.set_str(&val, v);
    vm.gc_.t_set(t, key, val);
  };
  // 方言的 arg：程序名在 -1，脚本参数从 0 起（与 CLI 的 create_arg_table 同规）。
  put(-1, sh_.program);
  for (std::size_t i = 0; i < sh_.args.size(); ++i)
    put(static_cast<std::int64_t>(i), sh_.args[i]);
  lua::Value name;
  vm.set_str(&name, "arg");
  vm.gc_.t_set(vm.globals, name, vm.s(slot));
  vm.top() = slot;
}

bool Debugger::should_stop(VM& vm, const std::string& file,
                           std::int64_t line, int depth,
                           const char*& reason) {
  if (sh_.terminate.load()) {
    vm.interrupt_requested.store(true, std::memory_order_relaxed);
    return false;
  }
  if (sh_.pause_requested.exchange(false)) {
    reason = "pause";
    return true;
  }
  if (entry_pending_) {
    entry_pending_ = false;
    reason = "entry";
    return true;
  }
  {
    std::lock_guard<std::mutex> lock(sh_.mu);
    auto it = sh_.breakpoints.find(file);
    if (it != sh_.breakpoints.end()) {
      for (const auto& bp : it->second)
        if (bp.line == line) {
          reason = "breakpoint";
          return true;
        }
    }
  }
  switch (mode_) {
    case Mode::Continue:
      return false;
    case Mode::StepIn:
      if (!(file == stop_file_ && line == stop_line_)) {
        reason = "step";
        return true;
      }
      return false;
    case Mode::StepOver:
      if (depth <= step_depth_ && !(file == stop_file_ && line == stop_line_)) {
        reason = "step";
        return true;
      }
      return false;
    case Mode::StepOut:
      if (depth < step_depth_) {
        reason = "step";
        return true;
      }
      return false;
  }
  return false;
}

void Debugger::send_stopped(const char* reason, const std::string& text) {
  Json body{{"reason", reason},
            {"threadId", 1},
            {"allThreadsStopped", true}};
  if (!text.empty()) body["text"] = text;
  sh_.event("stopped", std::move(body));
}

void Debugger::on_line(VM& vm, std::int64_t line) {
  if (sh_.terminate.load()) {
    vm.interrupt_requested.store(true, std::memory_order_relaxed);
    return;
  }
  auto frames = capture_frames(vm);
  if (frames.empty()) return;
  frames[0].line = line;
  const std::string file = frames[0].source;
  const char* reason = nullptr;
  if (!should_stop(vm, file, line, static_cast<int>(frames.size()), reason))
    return;

  frames_ = std::move(frames);
  stop_line_ = line;
  stop_file_ = file;
  refs_.clear();
  next_ref_ = 1;
  sh_.paused.store(true);
  send_stopped(reason);
  serve_paused(vm, reason);
  sh_.paused.store(false);
}

void Debugger::respond(const std::shared_ptr<Command>& c, Json body) {
  {
    std::lock_guard<std::mutex> lock(sh_.mu);
    c->body = std::move(body);
    c->success = true;
    c->done = true;
  }
  sh_.cv.notify_all();
}

void Debugger::fail(const std::shared_ptr<Command>& c, std::string message) {
  {
    std::lock_guard<std::mutex> lock(sh_.mu);
    c->error = std::move(message);
    c->success = false;
    c->done = true;
  }
  sh_.cv.notify_all();
}

int Debugger::register_ref(Ref ref) {
  const int id = next_ref_++;
  refs_[id] = std::move(ref);
  return id;
}

Json Debugger::make_variable(VM& vm, const std::string& name,
                             const lua::Value& v, int depth) {
  Json out{{"name", name},
           {"value", render_value(vm, v, depth)},
           {"type", value_type(vm, v)},
           {"variablesReference", 0}};
  if (is_expandable(v) && depth < 6) {
    Ref r;
    r.kind = Ref::Kind::Table;
    r.table = v;
    r.depth = depth + 1;
    r.label = name;
    out["variablesReference"] = register_ref(std::move(r));
  }
  return out;
}

Json Debugger::variables_locals(VM& vm, std::size_t frame) {
  Json out = Json::array();
  if (frame >= frames_.size()) return out;
  const Frame& f = frames_[frame];
  if (f.ci == nullptr || f.p == nullptr) return out;
  const int pc = f.ci->pc > 0 ? static_cast<int>(f.ci->pc) - 1 : 0;
  int slot = 0;
  for (const auto& lv : f.p->locvars) {
    if (lv.startpc <= pc && pc < lv.endpc) {
      if (lv.varname) {
        const int s = f.ci->base + slot;
        if (s >= 0 && s < static_cast<int>(vm.stack().size()))
          out.push_back(make_variable(vm, *lv.varname, vm.s(s), 0));
      } else {
        out.push_back(Json{{"name", "(temporary)"},
                           {"value", "<temporary>"},
                           {"type", "any"},
                           {"variablesReference", 0}});
      }
      ++slot;
    }
  }
  // 变长实参：`(vararg)` 的槽在 func 之前。
  if ((f.p->flag & lua::proto::kPfVaHid) != 0) {
    const int nextra = f.ci->nextraargs;
    for (int i = 0; i < nextra; ++i) {
      const int s = f.ci->func - nextra + i;
      if (s >= 0 && s < static_cast<int>(vm.stack().size()))
        out.push_back(make_variable(vm, "(vararg " + std::to_string(i) + ")",
                                    vm.s(s), 0));
    }
  }
  return out;
}

Json Debugger::variables_upvalues(VM& vm, std::size_t frame) {
  Json out = Json::array();
  if (frame >= frames_.size()) return out;
  const Frame& f = frames_[frame];
  if (f.ci == nullptr || f.p == nullptr) return out;
  const lua::Value fn = vm.s(f.ci->func);
  if (!lua::state::is_lclosure(&fn)) return out;
  auto* cl = lua::state::cl_value(&fn);
  const std::size_t n =
      std::min(cl->upvals.size(), static_cast<std::size_t>(f.p->upvalues.size()));
  for (std::size_t i = 0; i < n; ++i) {
    std::string name = f.p->upvalues[i].name ? *f.p->upvalues[i].name
                                             : "(upvalue " + std::to_string(i) + ")";
    out.push_back(make_variable(vm, name, lua::state::uv_ref(cl->upvals[i]), 0));
  }
  return out;
}

Json Debugger::variables_globals(VM& vm) {
  Json out = Json::array();
  lua::Value k{}, nk, nv;
  int n = 0;
  while (n < 400 && vm.gc_.t_next(vm.globals, k, nk, nv)) {
    if (lua::is_string(&nk))
      out.push_back(make_variable(vm, std::string(vm.string_view_of(nk)), nv, 0));
    k = nk;
    ++n;
  }
  return out;
}

Json Debugger::variables_table(VM& vm, const lua::Value& table, int depth) {
  Json out = Json::array();
  if (!lua::is_table(&table)) return out;
  auto* t = lua::obj::gco2t(lua::gc_value(&table));
  lua::Value k{}, nk, nv;
  int n = 0;
  while (n < 400 && vm.gc_.t_next(t, k, nk, nv)) {
    std::string name;
    if (lua::is_string(&nk)) {
      name = std::string(vm.string_view_of(nk));
    } else if (lua::is_integer(&nk)) {
      name = "[" + std::to_string(nk.payload.i) + "]";
    } else {
      name = render_value(vm, nk, depth + 1);
    }
    out.push_back(make_variable(vm, name, nv, depth));
    k = nk;
    ++n;
  }
  return out;
}

std::optional<lua::Value> Debugger::lookup_simple(VM& vm, std::size_t frame,
                                                  const std::string& expr) {
  // 只支持 name、name.field、name["str"]、name[123] 这条链；复杂表达式
  // 落到 evaluate 的 load 分支。
  std::size_t i = 0;
  while (i < expr.size() && (std::isalnum(static_cast<unsigned char>(expr[i])) ||
                             expr[i] == '_' || expr[i] == '.' ||
                             expr[i] == '[' || expr[i] == ']' || expr[i] == '"' ||
                             expr[i] == '\'' || expr[i] == '-' ||
                             std::isdigit(static_cast<unsigned char>(expr[i]))))
    ++i;
  if (i != expr.size()) return std::nullopt;

  const std::size_t dot = expr.find_first_of(".[");
  const std::string base = expr.substr(0, dot);
  if (base.empty()) return std::nullopt;

  lua::Value cur{};
  bool found = false;
  if (frame < frames_.size() && frames_[frame].ci != nullptr) {
    const Frame& f = frames_[frame];
    const int pc = f.ci->pc > 0 ? static_cast<int>(f.ci->pc) - 1 : 0;
    int slot = 0;
    for (const auto& lv : f.p->locvars) {
      if (lv.startpc <= pc && pc < lv.endpc) {
        if (lv.varname && *lv.varname == base) {
          cur = vm.s(f.ci->base + slot);
          found = true;
        }
        ++slot;
      }
    }
  }
  if (!found) {
    lua::Value key;
    vm.set_str(&key, base);
    if (const lua::Value* v = vm.gc_.t_get(vm.globals, key)) {
      cur = *v;
      found = true;
    }
  }
  if (!found) return std::nullopt;

  std::size_t p = dot;
  while (p < expr.size()) {
    if (expr[p] == '.') {
      std::size_t q = p + 1;
      while (q < expr.size() &&
             (std::isalnum(static_cast<unsigned char>(expr[q])) || expr[q] == '_'))
        ++q;
      const std::string field = expr.substr(p + 1, q - p - 1);
      if (!lua::is_table(&cur)) return std::nullopt;
      lua::Value key;
      vm.set_str(&key, field);
      const lua::Value* v =
          vm.gc_.t_get(lua::obj::gco2t(lua::gc_value(&cur)), key);
      if (v == nullptr) return std::nullopt;
      cur = *v;
      p = q;
    } else if (expr[p] == '[') {
      const std::size_t close = expr.find(']', p);
      if (close == std::string::npos) return std::nullopt;
      std::string inner = expr.substr(p + 1, close - p - 1);
      lua::Value key;
      if (!inner.empty() && (inner[0] == '"' || inner[0] == '\'')) {
        char quote = inner[0];
        if (inner.size() < 2 || inner.back() != quote) return std::nullopt;
        vm.set_str(&key, inner.substr(1, inner.size() - 2));
      } else {
        char* end = nullptr;
        const long long n = std::strtoll(inner.c_str(), &end, 10);
        if (end == inner.c_str() || *end != '\0') return std::nullopt;
        lua::set_int(&key, n);
      }
      if (!lua::is_table(&cur)) return std::nullopt;
      const lua::Value* v =
          vm.gc_.t_get(lua::obj::gco2t(lua::gc_value(&cur)), key);
      if (v == nullptr) return std::nullopt;
      cur = *v;
      p = close + 1;
    } else {
      return std::nullopt;
    }
  }
  return cur;
}

Json Debugger::evaluate(VM& vm, std::size_t frame, const std::string& expr) {
  if (auto v = lookup_simple(vm, frame, expr)) {
    Json out{{"result", render_value(vm, *v, 0)},
             {"type", value_type(vm, *v)},
             {"variablesReference", 0}};
    if (is_expandable(*v)) {
      Ref r;
      r.kind = Ref::Kind::Table;
      r.table = *v;
      r.depth = 1;
      r.label = expr;
      out["variablesReference"] = register_ref(std::move(r));
    }
    return out;
  }

  // 复杂表达式：把当前帧的活跃局部变量临时写进全局表，让 `return <expr>`
  // 看得见它们；求值结束后逐项还原。**只做读**（watch/hover 的语义），
  // 表达式里对同名变量的写落在临时全局上，不会改真正的局部槽。
  struct Saved {
    std::string name;
    bool existed = false;
    lua::Value old{};
  };
  std::vector<Saved> saved;
  std::set<std::string> names;
  if (frame < frames_.size() && frames_[frame].ci != nullptr) {
    const Frame& fr = frames_[frame];
    const int pc = fr.ci->pc > 0 ? static_cast<int>(fr.ci->pc) - 1 : 0;
    int slot = 0;
    for (const auto& lv : fr.p->locvars) {
      if (lv.startpc <= pc && pc < lv.endpc) {
        if (lv.varname && names.insert(*lv.varname).second) {
          const int s = fr.ci->base + slot;
          if (s >= 0 && s < static_cast<int>(vm.stack().size())) {
            lua::Value key;
            vm.set_str(&key, *lv.varname);
            Saved sv;
            sv.name = *lv.varname;
            if (const lua::Value* old = vm.gc_.t_get(vm.globals, key)) {
              sv.existed = true;
              sv.old = *old;
            }
            saved.push_back(sv);
            vm.gc_.t_set(vm.globals, key, vm.s(s));
          }
        }
        ++slot;
      }
    }
  }
  auto restore = [&] {
    for (const auto& sv : saved) {
      lua::Value key;
      vm.set_str(&key, sv.name);
      if (sv.existed) {
        vm.gc_.t_set(vm.globals, key, sv.old);
      } else {
        lua::Value nil;
        lua::set_nil(&nil);
        vm.gc_.t_set(vm.globals, key, nil);
      }
    }
  };

  const int top = vm.top();
  std::string err;
  const int f = lua::load::load_text_chunk(vm, "return " + expr, "=dap", "t",
                                           err, /*strict=*/false, nullptr);
  if (f < 0) {
    restore();
    return Json{{"result", err}, {"type", "error"}, {"variablesReference", 0}};
  }
  auto r = vm.try_call(f, 0, 1);
  if (!r) {
    const lua::Value e = vm.s(static_cast<int>(r.error().value.raw()));
    std::string msg = lua::is_string(&e) ? std::string(vm.string_view_of(e))
                                         : "evaluation failed";
    vm.top() = top;
    restore();
    return Json{{"result", msg}, {"type", "error"}, {"variablesReference", 0}};
  }
  lua::Value v = vm.s(f);
  vm.top() = top;
  restore();
  Json out{{"result", render_value(vm, v, 0)},
           {"type", value_type(vm, v)},
           {"variablesReference", 0}};
  if (is_expandable(v)) {
    Ref rr;
    rr.kind = Ref::Kind::Table;
    rr.table = v;
    rr.depth = 1;
    rr.label = expr;
    out["variablesReference"] = register_ref(std::move(rr));
  }
  return out;
}

void Debugger::serve_paused(VM& vm, const char* reason) {
  (void)reason;
  auto resume_after_ack = [&](std::shared_ptr<Command> c) {
    respond(c, Json::object());
    // 主线程要先拿到结果、把 DAP 响应写出去，然后才允许 VM 继续跑。
    // 否则下一个 stopped 事件可能抢在响应前面（客户端会把它当成上一条
    // 请求的结果，UI 上看就是"单步没反应"）。
    std::unique_lock<std::mutex> lock(sh_.mu);
    sh_.ack_cv.wait(lock, [&] { return c->acked || sh_.terminate.load(); });
  };
  for (;;) {
    std::shared_ptr<Command> c;
    {
      std::unique_lock<std::mutex> lock(sh_.mu);
      sh_.cv.wait(lock, [&] {
        return !sh_.commands.empty() || sh_.terminate.load();
      });
      if (sh_.terminate.load()) return;
      c = sh_.commands.front();
      sh_.commands.pop_front();
    }

    if (c->name == "continue") {
      mode_ = Mode::Continue;
      resume_after_ack(c);
      return;
    }
    if (c->name == "next") {
      mode_ = Mode::StepOver;
      step_depth_ = static_cast<int>(frames_.size());
      resume_after_ack(c);
      return;
    }
    if (c->name == "stepIn") {
      mode_ = Mode::StepIn;
      step_depth_ = static_cast<int>(frames_.size());
      resume_after_ack(c);
      return;
    }
    if (c->name == "stepOut") {
      mode_ = Mode::StepOut;
      step_depth_ = static_cast<int>(frames_.size());
      resume_after_ack(c);
      return;
    }
    if (c->name == "pause") {
      respond(c, Json::object());
      continue;
    }
    if (c->name == "disconnect" || c->name == "terminate") {
      sh_.terminate.store(true);
      respond(c, Json::object());
      return;
    }
    if (c->name == "stackTrace") {
      const int start = c->args.value("startFrame", 0);
      int levels = c->args.value("levels", 0);
      if (levels <= 0) levels = static_cast<int>(frames_.size());
      Json arr = Json::array();
      for (int i = start;
           i < static_cast<int>(frames_.size()) && i < start + levels; ++i) {
        const Frame& f = frames_[static_cast<std::size_t>(i)];
        std::string base = f.source;
        const auto slash = base.find_last_of('/');
        if (slash != std::string::npos) base = base.substr(slash + 1);
        arr.push_back(Json{
            {"id", i + 1},
            {"name", f.name},
            {"source", {{"name", base}, {"path", f.source}}},
            {"line", sh_.dap_line(f.line)},
            {"column", sh_.columns_start_at_1 ? 1 : 0},
        });
      }
      respond(c, Json{{"stackFrames", arr},
                      {"totalFrames", frames_.size()}});
      continue;
    }
    if (c->name == "scopes") {
      const int fid = c->args.value("frameId", 1);
      const std::size_t idx =
          fid > 0 ? static_cast<std::size_t>(fid - 1) : std::size_t{0};
      if (idx >= frames_.size()) {
        fail(c, "invalid frameId");
        continue;
      }
      Ref locals;
      locals.kind = Ref::Kind::Locals;
      locals.frame = idx;
      locals.label = "Locals";
      Ref upvalues;
      upvalues.kind = Ref::Kind::Upvalues;
      upvalues.frame = idx;
      upvalues.label = "Upvalues";
      Ref globals;
      globals.kind = Ref::Kind::Globals;
      globals.label = "Globals";
      Json arr = Json::array();
      arr.push_back(Json{{"name", "Locals"},
                         {"variablesReference", register_ref(std::move(locals))},
                         {"expensive", false}});
      arr.push_back(Json{{"name", "Upvalues"},
                         {"variablesReference", register_ref(std::move(upvalues))},
                         {"expensive", false}});
      arr.push_back(Json{{"name", "Globals"},
                         {"variablesReference", register_ref(std::move(globals))},
                         {"expensive", true}});
      respond(c, arr);
      continue;
    }
    if (c->name == "variables") {
      const int id = c->args.value("variablesReference", 0);
      auto it = refs_.find(id);
      if (it == refs_.end()) {
        fail(c, "unknown variablesReference");
        continue;
      }
      Json arr = Json::array();
      switch (it->second.kind) {
        case Ref::Kind::Locals:
          arr = variables_locals(vm, it->second.frame);
          break;
        case Ref::Kind::Upvalues:
          arr = variables_upvalues(vm, it->second.frame);
          break;
        case Ref::Kind::Globals:
          arr = variables_globals(vm);
          break;
        case Ref::Kind::Table:
          arr = variables_table(vm, it->second.table, it->second.depth);
          break;
      }
      respond(c, Json{{"variables", arr}});
      continue;
    }
    if (c->name == "evaluate") {
      const int fid = c->args.value("frameId", 1);
      const std::size_t idx =
          fid > 0 ? static_cast<std::size_t>(fid - 1) : std::size_t{0};
      const std::string expr = c->args.value("expression", "");
      respond(c, evaluate(vm, idx, expr));
      continue;
    }
    if (c->name == "source") {
      const std::string path =
          c->args.value("source", Json::object()).value("path", "");
      std::ifstream in(path);
      std::string text((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
      respond(c, Json{{"content", text}, {"mimeType", "text/x-luapp"}});
      continue;
    }
    fail(c, "unsupported request: " + c->name);
  }
}

void Debugger::run() {
  lua::gc::RootTable roots;
  lua::gc::Collector collector{roots};
  VM vm{collector};
  lua::load::open(vm);
  lua::libs::open(vm, lua::libs::Lib::All);
  sh_.vm.store(&vm);

  std::set<std::string> globals;
  vm.collect_global_names(globals);
  globals.insert("arg");
  install_arg(vm);

  if (!sh_.no_debug) install_hook(vm);

  std::string err;
  const int func = lua::load::load_file_chunk(vm, sh_.program, err, "bt",
                                              sh_.strict, &globals);
  int exit_code = 0;
  if (func < 0) {
    sh_.event("output",
              Json{{"category", "stderr"}, {"output", err + "\n"}});
    exit_code = 1;
  } else {
    entry_pending_ = sh_.stop_on_entry;
    mode_ = Mode::Continue;
    auto r = vm.try_call(func, 0, lua::state::kMultRet);
    if (!r) {
      if (!sh_.terminate.load()) {
        const lua::Value e = vm.s(static_cast<int>(r.error().value.raw()));
        std::string msg = lua::is_string(&e) ? std::string(vm.string_view_of(e))
                                             : "script error";
        sh_.event("output",
                  Json{{"category", "stderr"}, {"output", msg + "\n"}});
        exit_code = 1;
      }
    }
    vm.top() = 0;
  }
  if (sh_.flush_output) sh_.flush_output();
  sh_.vm.store(nullptr);
  sh_.event("exited", Json{{"exitCode", exit_code}});
  sh_.event("terminated");
  sh_.done.store(true);
  sh_.terminate.store(true);
  sh_.cv.notify_all();
}

// ---------------------------------------------------------------------------
// 主线程：DAP 协议
// ---------------------------------------------------------------------------
class Server {
 public:
  Shared& sh_;
  std::thread worker_;
  bool launched_ = false;
  bool started_ = false;
  bool quit_ = false;
  std::shared_ptr<Command> last_cmd_;
  OutputPipe pipe_;

  explicit Server(Shared& sh) : sh_(sh) {}

  Json call_debug(const std::string& name, Json args) {
    auto c = std::make_shared<Command>();
    c->name = name;
    c->args = std::move(args);
    {
      std::lock_guard<std::mutex> lock(sh_.mu);
      sh_.commands.push_back(c);
    }
    sh_.cv.notify_all();
    std::unique_lock<std::mutex> lock(sh_.mu);
    sh_.cv.wait(lock, [&] { return c->done; });
    last_cmd_ = c;
    if (!c->success) throw std::runtime_error(c->error);
    return c->body;
  }

  void start_worker() {
    if (started_) return;
    started_ = true;
    pipe_.begin(sh_);
    sh_.flush_output = [this] { pipe_.finish(); };
    worker_ = std::thread([this] {
      Debugger d(sh_);
      g_dbg = &d;
      d.run();
      g_dbg = nullptr;
    });
  }

  void dispatch(const Json& msg) {
    const std::string type = msg.value("type", "");
    if (type != "request") return;
    const std::int64_t seq = msg.value("seq", 0);
    const std::string command = msg.value("command", "");
    const Json args = msg.contains("arguments") ? msg["arguments"] : Json::object();

    if (command == "initialize") {
      sh_.lines_start_at_1 = args.value("linesStartAt1", true);
      sh_.columns_start_at_1 = args.value("columnsStartAt1", true);
      Json caps{
          {"supportsConfigurationDoneRequest", true},
          {"supportsTerminateRequest", true},
          {"supportsEvaluateForHovers", true},
          {"supportsSetVariable", false},
          {"supportsConditionalBreakpoints", false},
          {"supportsHitConditionalBreakpoints", false},
          {"supportsFunctionBreakpoints", false},
          {"supportsRestartRequest", false},
      };
      sh_.response(seq, command, caps);
      return;
    }
    if (command == "launch") {
      sh_.program = editor::normalize_path(args.value("program", ""));
      sh_.cwd = args.value("cwd", "");
      if (sh_.cwd.empty()) {
        const auto slash = sh_.program.find_last_of('/');
        sh_.cwd = slash == std::string::npos ? "." : sh_.program.substr(0, slash);
      } else {
        sh_.cwd = editor::normalize_path(sh_.cwd);
      }
      sh_.args.clear();
      if (args.contains("args") && args["args"].is_array()) {
        for (const auto& a : args["args"])
          if (a.is_string()) sh_.args.push_back(a.get<std::string>());
      }
      sh_.stop_on_entry = args.value("stopOnEntry", false);
      sh_.strict = args.value("strict", true);
      sh_.no_debug = args.value("noDebug", false);
      launched_ = true;
      sh_.response(seq, command, Json::object());
      sh_.event("initialized");
      return;
    }
    if (command == "attach") {
      sh_.response(seq, command, Json::object(), false,
                   "attach is not supported; use launch");
      return;
    }
    if (command == "configurationDone") {
      if (!launched_) {
        sh_.response(seq, command, Json::object(), false, "launch first");
        return;
      }
      sh_.response(seq, command, Json::object());
      start_worker();
      return;
    }
    if (command == "setBreakpoints") {
      const std::string path = editor::normalize_path(
          args.value("source", Json::object()).value("path", ""));
      std::vector<Breakpoint> bps;
      const auto& list = args.contains("breakpoints")
                             ? args["breakpoints"]
                             : Json::array();
      Json out = Json::array();
      std::vector<std::string> lines;
      if (!path.empty()) {
        std::ifstream in(path);
        std::string line;
        while (std::getline(in, line)) lines.push_back(line);
      }
      if (args.contains("breakpoints")) {
        for (const auto& bp : list) {
          Breakpoint b;
          b.line = sh_.dialect_line(bp.value("line", 0));
          b.verified = b.line >= 0 &&
                       static_cast<std::size_t>(b.line) < lines.size();
          bps.push_back(b);
          out.push_back(Json{{"verified", b.verified},
                             {"line", sh_.dap_line(b.line)}});
        }
      } else {
        for (const auto& l : args.value("lines", Json::array())) {
          Breakpoint b;
          b.line = sh_.dialect_line(l.get<std::int64_t>());
          b.verified = b.line >= 0 &&
                       static_cast<std::size_t>(b.line) < lines.size();
          bps.push_back(b);
          out.push_back(Json{{"verified", b.verified},
                             {"line", sh_.dap_line(b.line)}});
        }
      }
      {
        std::lock_guard<std::mutex> lock(sh_.mu);
        sh_.breakpoints[path] = std::move(bps);
      }
      sh_.response(seq, command, Json{{"breakpoints", out}});
      return;
    }
    if (command == "setExceptionBreakpoints") {
      sh_.response(seq, command, Json{{"breakpoints", Json::array()}});
      return;
    }
    if (command == "threads") {
      sh_.response(seq, command,
                   Json{{"threads", Json::array({Json{{"id", 1},
                                                      {"name", "main"}}})}});
      return;
    }
    if (command == "pause") {
      sh_.pause_requested.store(true);
      sh_.response(seq, command, Json::object());
      return;
    }
    if (command == "disconnect" || command == "terminate") {
      if (sh_.paused.load() && !sh_.done.load()) {
        try {
          call_debug(command, args);
        } catch (...) {
        }
      }
      sh_.terminate.store(true);
      if (VM* vm = sh_.vm.load())
        vm->interrupt_requested.store(true, std::memory_order_relaxed);
      sh_.response(seq, command, Json::object());
      sh_.cv.notify_all();
      quit_ = true;
      return;
    }
    if (!sh_.paused.load()) {
      sh_.response(seq, command, Json::object(), false, "notStopped");
      return;
    }
    if (command == "stackTrace" || command == "scopes" ||
        command == "variables" || command == "evaluate" ||
        command == "source") {
      try {
        sh_.response(seq, command, call_debug(command, args));
      } catch (const std::exception& e) {
        sh_.response(seq, command, Json::object(), false, e.what());
      }
      return;
    }
    if (command == "continue" || command == "next" || command == "stepIn" ||
        command == "stepOut") {
      try {
        const Json body = call_debug(command, args);
        sh_.response(seq, command, body);
        if (last_cmd_) {
          {
            std::lock_guard<std::mutex> lock(sh_.mu);
            last_cmd_->acked = true;
          }
          sh_.ack_cv.notify_all();
          last_cmd_.reset();
        }
      } catch (const std::exception& e) {
        sh_.response(seq, command, Json::object(), false, e.what());
        if (last_cmd_) {
          {
            std::lock_guard<std::mutex> lock(sh_.mu);
            last_cmd_->acked = true;
          }
          sh_.ack_cv.notify_all();
          last_cmd_.reset();
        }
      }
      return;
    }
    sh_.response(seq, command, Json::object(), false,
                 "unsupported command: " + command);
  }

  int run() {
    for (;;) {
      auto body = editor::read_message(stdin);
      if (!body) {
        sh_.terminate.store(true);
        if (VM* vm = sh_.vm.load())
          vm->interrupt_requested.store(true, std::memory_order_relaxed);
        if (sh_.paused.load() && !sh_.done.load()) {
          auto c = std::make_shared<Command>();
          c->name = "disconnect";
          {
            std::lock_guard<std::mutex> lock(sh_.mu);
            sh_.commands.push_back(c);
          }
          sh_.cv.notify_all();
        }
        break;
      }
      Json msg;
      try {
        msg = Json::parse(*body);
      } catch (...) {
        continue;
      }
      dispatch(msg);
      if (quit_) break;
      if (sh_.terminate.load() && sh_.done.load()) break;
    }
    if (worker_.joinable()) worker_.join();
    return 0;
  }
};

}  // namespace

int main() {
  // 协议流走一份 dup 出来的 fd：脚本的 stdout 之后会被接到管道。
  FILE* proto = ::fdopen(::dup(STDOUT_FILENO), "w");
  if (proto != nullptr) {
    std::setvbuf(proto, nullptr, _IONBF, 0);
    g_sh.out = proto;
  } else {
    g_sh.out = stdout;
  }
  Server server(g_sh);
  return server.run();
}
