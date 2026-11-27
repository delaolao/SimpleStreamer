#pragma once
// 公共基础：类型别名、字符串转换、路径、时钟、HRESULT 格式化
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

namespace ss {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i16 = std::int16_t;
using i32 = std::int32_t;
using i64 = std::int64_t;

template <class T>
using ComPtr = Microsoft::WRL::ComPtr<T>;

// ---- 字符串 ----
std::string W2U(const std::wstring& w);
std::wstring U2W(const std::string& s);
std::string Trim(const std::string& s);
std::wstring Trim(const std::wstring& s);
std::string ToLowerAscii(std::string s);
bool EqualsIgnoreCaseAscii(const std::string& a, const std::string& b);

// ---- 路径 ----
std::wstring ExeDir();                                   // 含结尾反斜杠
std::wstring JoinPath(const std::wstring& dir, const std::wstring& name);
std::wstring TempDir();                                   // 含结尾反斜杠

// ---- 时间 ----
// 全链路唯一时钟，单位 100ns（与 MF 样本时间一致）
i64 QpcNow100ns();

// ---- 诊断 ----
std::string FormatHr(HRESULT hr);                          // "0x80004005"
std::string FormatWin32(DWORD err);

}  // namespace ss
