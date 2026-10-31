// Proto 与指令编码（ADR-0007）：32 位指令格式、opcode 表（机械提取）、
// Proto 结构（编译器侧 RAII——std::vector 成员，M5 再定 GC 集成）。
// 指令集与参考逐位同构（第七张网指令级对拍的规格基线）；方言差异只在
// 行号语义（0-based，无行哨兵 -1 同参考 luaG_getfuncline）与 linedefined
// 哨兵 -1（主 chunk；参考用 0）。
module;
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

export module lua.proto;

export namespace lua::proto {

// ---------- 指令编码（lopcodes.h 照抄） ----------
using Instruction = std::uint32_t;

inline constexpr int kSizeOp = 7, kSizeA = 8, kSizeB = 8, kSizeC = 8,
                     kSizeVB = 6, kSizeVC = 10;
inline constexpr int kPosOp = 0, kPosA = 7, kPosK = 15, kPosB = 16,
                     kPosVB = 16, kPosC = 24, kPosVC = 22;
inline constexpr int kSizeBx = kSizeC + kSizeB + 1;  // 17
inline constexpr int kPosBx = kPosK;
inline constexpr int kSizeAx = kSizeBx + kSizeA;  // 25
inline constexpr int kPosAx = kPosA;
inline constexpr int kSizeSj = kSizeBx + kSizeA;  // 25
inline constexpr int kPosSj = kPosA;

inline constexpr int kMaxArgA = (1 << kSizeA) - 1;
inline constexpr int kMaxArgB = (1 << kSizeB) - 1;
inline constexpr int kMaxArgC = (1 << kSizeC) - 1;
inline constexpr int kMaxArgVB = (1 << kSizeVB) - 1;
inline constexpr int kMaxArgVC = (1 << kSizeVC) - 1;
inline constexpr int kMaxArgBx = (1 << kSizeBx) - 1;
inline constexpr int kMaxArgAx = (1 << kSizeAx) - 1;
inline constexpr int kMaxArgSj = (1 << kSizeSj) - 1;
inline constexpr int kOffsetSbX = kMaxArgBx >> 1;
inline constexpr int kOffsetSj = kMaxArgSj >> 1;
inline constexpr int kOffsetSc = kMaxArgC >> 1;

inline constexpr int kMaxFstack = kMaxArgA;  // 255 寄存器
inline constexpr int kNoReg = kMaxFstack;
inline constexpr int kMaxIndexRk = kMaxArgB;  // RK：k 位选常量，索引 < 256

enum class OpMode : std::uint8_t { iABC, ivABC, iABx, iAsBx, iAx, isJ };

// OpCode 枚举 / 名称 / opmodes：机械提取自参考（gen_opcodes.py）
#include "opcodes_gen.inc"

inline int get_op(Instruction i) { return (i >> kPosOp) & 0x7f; }
inline void set_op(Instruction& i, int o) {
  i = (i & ~(Instruction(0x7f) << kPosOp)) | (Instruction(o) << kPosOp);
}
inline int get_a(Instruction i) { return (i >> kPosA) & kMaxArgA; }
inline void set_a(Instruction& i, int v) {
  i = (i & ~(Instruction(kMaxArgA) << kPosA)) | (Instruction(v) << kPosA);
}
inline int get_k(Instruction i) { return (i >> kPosK) & 1; }
inline void set_k(Instruction& i, int v) {
  i = (i & ~(Instruction(1) << kPosK)) | (Instruction(v) << kPosK);
}
inline int get_b(Instruction i) { return (i >> kPosB) & kMaxArgB; }
inline void set_b(Instruction& i, int v) {
  i = (i & ~(Instruction(kMaxArgB) << kPosB)) | (Instruction(v) << kPosB);
}
inline int get_vb(Instruction i) { return (i >> kPosVB) & kMaxArgVB; }
inline void set_vb(Instruction& i, int v) {
  i = (i & ~(Instruction(kMaxArgVB) << kPosVB)) | (Instruction(v) << kPosVB);
}
inline int get_c(Instruction i) { return (i >> kPosC) & kMaxArgC; }
inline void set_c(Instruction& i, int v) {
  i = (i & ~(Instruction(kMaxArgC) << kPosC)) | (Instruction(v) << kPosC);
}
inline int get_vc(Instruction i) { return (i >> kPosVC) & kMaxArgVC; }
inline void set_vc(Instruction& i, int v) {
  i = (i & ~(Instruction(kMaxArgVC) << kPosVC)) | (Instruction(v) << kPosVC);
}
inline int get_sbc(Instruction i) { return get_b(i) - kOffsetSc; }  // sB
inline int get_scc(Instruction i) { return get_c(i) - kOffsetSc; }  // sC
inline int get_bx(Instruction i) { return (i >> kPosBx) & kMaxArgBx; }
inline void set_bx(Instruction& i, int v) {
  i = (i & ~(Instruction(kMaxArgBx) << kPosBx)) | (Instruction(v) << kPosBx);
}
inline int get_sbx(Instruction i) { return get_bx(i) - kOffsetSbX; }
inline void set_sbx(Instruction& i, int b) { set_bx(i, b + kOffsetSbX); }
inline int get_ax(Instruction i) { return (i >> kPosAx) & kMaxArgAx; }
inline void set_ax(Instruction& i, int v) {
  i = (i & ~(Instruction(kMaxArgAx) << kPosAx)) | (Instruction(v) << kPosAx);
}
inline int get_sj(Instruction i) { return ((i >> kPosSj) & kMaxArgSj) - kOffsetSj; }
inline void set_sj(Instruction& i, int j) {
  const auto v = static_cast<std::uint32_t>(j + kOffsetSj);
  i = (i & ~(Instruction(kMaxArgSj) << kPosSj)) | (Instruction(v) << kPosSj);
}

inline Instruction create_abc(int o, int a, int b, int c, int k = 0) {
  return (Instruction(o) << kPosOp) | (Instruction(a) << kPosA) |
         (Instruction(b) << kPosB) | (Instruction(c) << kPosC) |
         (Instruction(k) << kPosK);
}
inline Instruction create_vabc(int o, int a, int b, int c, int k) {
  return (Instruction(o) << kPosOp) | (Instruction(a) << kPosA) |
         (Instruction(b) << kPosVB) | (Instruction(c) << kPosVC) |
         (Instruction(k) << kPosK);
}
inline Instruction create_abx(int o, int a, int bc) {
  return (Instruction(o) << kPosOp) | (Instruction(a) << kPosA) |
         (Instruction(bc) << kPosBx);
}
inline Instruction create_asbx(int o, int a, int sbc) {  // 有符号 iAsBx
  return create_abx(o, a, sbc + kOffsetSbX);
}
inline Instruction create_ax(int o, int a) {
  return (Instruction(o) << kPosOp) | (Instruction(a) << kPosAx);
}
inline Instruction create_sj(int o, int j, int k) {
  return (Instruction(o) << kPosOp) |
         ((Instruction(std::uint32_t(j)) + kOffsetSj) << kPosSj) |
         (Instruction(k) << kPosK);
}

inline OpMode op_mode(int op) {
  return static_cast<OpMode>(kOpModes[op] & 7);
}
inline bool op_test(int op) { return kOpModes[op] & (1 << 4); }
inline bool op_sets_a(int op) { return kOpModes[op] & (1 << 3); }
inline const char* op_name(int op) { return kOpNames[op]; }

// ---------- 常量 ----------
// dump 线上的 tag 字节（lobject.h makevariant，实测值）
inline constexpr std::uint8_t kTagNil = 0, kTagFalse = 1, kTagTrue = 17,
                              kTagNumInt = 3, kTagNumFlt = 19,
                              kTagShrStr = 4, kTagLngStr = 20;
inline constexpr int kMaxShortLen = 40;  // LUAI_MAXSHORTLEN

struct Constant {
  enum Tag : std::uint8_t { Nil, False, True, Int, Flt, Str } tag = Nil;
  std::int64_t i = 0;
  double n = 0;
  std::string s;
};

// ---------- Proto ----------
struct AbsLineInfo {
  int pc, line;
};
struct Upvaldesc {
  std::optional<std::string> name;  // nullopt = 无调试信息（参考 NULL）
  std::uint8_t instack = 0, idx = 0, kind = 0;
};
struct LocVar {
  std::optional<std::string> varname;
  int startpc = 0, endpc = 0;
};

inline constexpr std::uint8_t kPfVaHid = 1, kPfVaTab = 2;  // PF_VAHID/PF_VATAB
inline bool is_vararg(const struct Proto& f);

struct Proto {
  std::vector<Instruction> code;
  std::vector<std::int8_t> lineinfo;   // 行增量；ABSLINEINFO(-0x80)=绝对条目
  std::vector<AbsLineInfo> abslineinfo;
  std::vector<Constant> k;
  std::vector<std::unique_ptr<Proto>> p;
  std::vector<Upvaldesc> upvalues;
  std::vector<LocVar> locvars;
  std::optional<std::string> source;  // 带 @/= 前缀的原始 chunkname；
                                      // nullopt = 无（参考 NULL/strip）
  int linedefined = -1;                 // 方言：0-based；-1 = 主 chunk
  int lastlinedefined = -1;
  std::uint8_t numparams = 0, flag = 0, maxstacksize = 0;
};
inline bool is_vararg(const Proto& f) { return f.flag & (kPfVaHid | kPfVaTab); }

inline constexpr std::int8_t kAbsLineInfo = -0x80;  // ABSLINEINFO

// luaG_getfuncline（ldebug.c:85）+ getbaseline 照抄（行号语义 = 方言
// 0-based；无调试信息返回 -1 同参考）
inline int get_func_line(const Proto& f, int pc) {
  if (f.lineinfo.empty()) return -1;
  int basepc;
  int baseline = [&]() -> int {
    if (f.abslineinfo.empty() || pc < f.abslineinfo[0].pc) {
      basepc = -1;
      return f.linedefined;
    } else {
      int i = pc / 128 - 1;  // MAXIWTHABS
      while (i + 1 < static_cast<int>(f.abslineinfo.size()) &&
             pc >= f.abslineinfo[i + 1].pc)
        i++;
      basepc = f.abslineinfo[i].pc;
      return f.abslineinfo[i].line;
    }
  }();
  while (basepc++ < pc) baseline += f.lineinfo[basepc];
  return baseline;
}

/// changedline（ldebug.c:880）：两条指令之间行号变过没有——**行钩子的判据**。
/// 快路是把 lineinfo 的增量逐条累加（撞上 ABSLINEINFO 就作废），增量太远
/// （>= MAXIWTHABS/2）或中间有绝对行号时退回"两端各算一次绝对行号"。
/// `oldpc` 可以是 **-1**（函数定义行那个虚拟位置，见 get_func_line），
/// 所以循环从 `++pc` 起步而不是从 `pc` 起步——照抄参考，别"顺手改成" pc。
inline bool changed_line(const Proto& f, int oldpc, int newpc) {
  if (f.lineinfo.empty()) return false;  // 无调试信息（strip 过的 dump）
  if (newpc - oldpc < 128 / 2) {         // MAXIWTHABS
    int delta = 0;
    int pc = oldpc;
    for (;;) {
      const std::int8_t li = f.lineinfo[static_cast<std::size_t>(++pc)];
      if (li == kAbsLineInfo) break;  // 算不出增量：退回绝对行号
      delta += li;
      if (pc == newpc) return delta != 0;
    }
  }
  return get_func_line(f, oldpc) != get_func_line(f, newpc);
}

}  // namespace lua::proto
