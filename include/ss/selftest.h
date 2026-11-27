#pragma once
// L0 自检（§8.2）。`SimpleStreamer.exe --selftest` 的入口。
#include "ss/common.h"

namespace ss {

// 返回失败用例数（0 = 全绿）
int RunSelfTest(const std::wstring& transcriptPath);

}  // namespace ss
