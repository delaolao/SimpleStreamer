#pragma once
// M4 GUI：单窗口，四个源选择 + 地址密钥 + 开始/停止 + 状态栏
#include "ss/common.h"
#include <string>

namespace ss {

int RunGui(HINSTANCE hInst, const std::wstring& autoUrl = L"",
            const std::wstring& autoKey = L"");

}  // namespace ss
