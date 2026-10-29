// 字符串库位置层（lstrlib.c 0-based 改造，ADR-0009 纪律清单站点 #1/#2 +
// sub/byte/find-plain 出口）。匹配器依赖站点（位置捕获 718、find 模式路径
// 814/815、gmatch）随 M6 接入——换算器就是这两个出口将复用的同一对函数。
// 方言规范见 DIALECT.md §2：闭区间、负数从尾数、区间 [-len, len-1]；
// find 返回半开 [s, e)。
module;
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

export module lua.str;

export namespace lua::str {

/// posrelatI（lstrlib.c:56）的 0-based 重写——**pos==0→1 特例消失**
/// （0 就是首字符），`len+pos+1` 变 `len+pos`。返回起始偏移（不夹上界，
/// 空区间由 start>end 自然涌现）。
inline std::int64_t posrelat0(std::int64_t pos, std::size_t len) {
  if (pos >= 0) return pos;
  if (pos < -static_cast<std::int64_t>(len)) return 0;  // 夹到首
  return static_cast<std::int64_t>(len) + pos;
}

/// getendpos（lstrlib.c:66）的 0-based 重写：闭区间端点；返回 -1 表示
/// "空区间哨兵"（参考的 0——"首字符之前"，方言里 -1 承担此职；注意
/// 参考 j==0 的"空区间写法"在方言中是"只取首字符"，转换工具须特判，
/// 已记 ADR-0009）。
inline std::int64_t getendpos0(std::int64_t pos, std::size_t len) {
  const auto l = static_cast<std::int64_t>(len);
  if (pos > l - 1) return l - 1;
  if (pos >= 0) return pos;
  if (pos < -l) return -1;  // 夹到"首之前"
  return l + pos;          // -1 → 末字符（参考 len+pos+1 的 0-based 像）
}

/// string.sub（str_sub:88）：0-based 闭区间。
inline std::string sub(std::string_view s, std::int64_t i, std::int64_t j) {
  const std::int64_t start = posrelat0(i, s.size());
  const std::int64_t end = getendpos0(j, s.size());
  if (start > end) return "";
  return std::string(s.substr(static_cast<std::size_t>(start),
                              static_cast<std::size_t>(end - start + 1)));
}

/// string.byte（str_byte:170）：返回字节列表；空区间 = 空列表（参考返回
/// 0 个值）。j 默认 = i（参考 getendpos(L,3,pi,l)）。
inline std::vector<int> byte(std::string_view s, std::int64_t i,
                             std::optional<std::int64_t> j) {
  const std::int64_t start = posrelat0(i, s.size());
  const std::int64_t end = getendpos0(j.value_or(i), s.size());
  std::vector<int> out;
  if (start > end) return out;  // 空区间：无值（参考 str_byte:176）
  for (std::int64_t k = start; k <= end; k++)
    out.push_back(static_cast<unsigned char>(s[static_cast<std::size_t>(k)]));
  return out;
}

/// string.find 普通子串路径（str_find_aux:793，plain=true 或模式无特殊
/// 字符；lmemfind ≡ string::find，NUL 安全因显式长度）。返回半开
/// [start, end)（DIALECT §2）；未命中 nullopt。
inline std::optional<std::pair<std::int64_t, std::int64_t>>
find_plain(std::string_view s, std::string_view p, std::int64_t init) {
  std::int64_t off = posrelat0(init, s.size());
  if (off > static_cast<std::int64_t>(s.size()))
    return std::nullopt;  // "start after string's end"（str_find_aux:788）
  const std::size_t hit = s.find(p, static_cast<std::size_t>(off));
  if (hit == std::string_view::npos) return std::nullopt;
  return std::pair{static_cast<std::int64_t>(hit),
                   static_cast<std::int64_t>(hit + p.size())};
}

}  // namespace lua::str
