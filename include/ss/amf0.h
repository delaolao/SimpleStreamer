#pragma once
// AMF0 编码（仅 muxer 需要的部分；解码只用于测试对拍）
#include "ss/common.h"
#include <string>
#include <vector>

namespace ss {

class Amf0Writer {
public:
    std::vector<u8>& Data() { return m_buf; }
    const std::vector<u8>& Data() const { return m_buf; }

    void Number(double v);
    void Boolean(bool v);
    void String(const std::string& s);
    void Null();
    void BeginObject();                 // 0x03
    void BeginEcmaArray(u32 count);     // 0x08
    void EndObject();                   // 00 00 09
    void Key(const std::string& s);     // 属性名（AMF0 短字符串）
    void Clear() { m_buf.clear(); }

private:
    void WriteShortString(const std::string& s);
    std::vector<u8> m_buf;
};

}  // namespace ss
