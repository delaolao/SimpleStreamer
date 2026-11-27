#include "ss/amf0.h"

#include <cstring>

namespace ss {

namespace {
constexpr u8 kNumber = 0x00;
constexpr u8 kBoolean = 0x01;
constexpr u8 kString = 0x02;
constexpr u8 kObject = 0x03;
constexpr u8 kNull = 0x05;
constexpr u8 kEcmaArray = 0x08;
}  // namespace

void Amf0Writer::WriteShortString(const std::string& s) {
    const u16 n = (u16)(s.size() > 0xFFFF ? 0xFFFF : s.size());
    m_buf.push_back((u8)(n >> 8));
    m_buf.push_back((u8)(n & 0xFF));
    m_buf.insert(m_buf.end(), s.begin(), s.begin() + n);
}

void Amf0Writer::Number(double v) {
    m_buf.push_back(kNumber);
    u8 tmp[8];
    std::memcpy(tmp, &v, 8);
    // AMF0 number 是大端 IEEE754
    for (int i = 7; i >= 0; --i) m_buf.push_back(tmp[i]);
}

void Amf0Writer::Boolean(bool v) {
    m_buf.push_back(kBoolean);
    m_buf.push_back(v ? 1 : 0);
}

void Amf0Writer::String(const std::string& s) {
    m_buf.push_back(kString);
    WriteShortString(s);
}

void Amf0Writer::Null() { m_buf.push_back(kNull); }

void Amf0Writer::BeginObject() { m_buf.push_back(kObject); }

void Amf0Writer::BeginEcmaArray(u32 count) {
    m_buf.push_back(kEcmaArray);
    m_buf.push_back((u8)(count >> 24));
    m_buf.push_back((u8)(count >> 16));
    m_buf.push_back((u8)(count >> 8));
    m_buf.push_back((u8)(count & 0xFF));
}

void Amf0Writer::EndObject() {
    m_buf.push_back(0x00);
    m_buf.push_back(0x00);
    m_buf.push_back(0x09);
}

void Amf0Writer::Key(const std::string& s) { WriteShortString(s); }

}  // namespace ss
