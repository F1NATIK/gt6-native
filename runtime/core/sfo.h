// PARAM.SFO (PSF) files: a little-endian key/value table used for game and save data metadata.
#pragma once
#include "core/common.h"

#include <map>

namespace sfo {

enum : u16 { FMT_BINARY = 0x0004, FMT_STRING = 0x0204, FMT_INT = 0x0404 };

struct Value {
    u16 fmt = FMT_STRING;
    u32 max_len = 0;
    std::string str;         // FMT_STRING (without the terminator) and FMT_BINARY bytes
    u32 integer = 0;         // FMT_INT
};
using Table = std::map<std::string, Value>;  // keys stay sorted, as the format expects

bool parse(const std::vector<u8>& data, Table* out);
std::vector<u8> build(const Table& t);

Value string(const std::string& s, u32 max_len);
Value binary(const std::string& bytes, u32 max_len);
Value integer(u32 v);

}  // namespace sfo
