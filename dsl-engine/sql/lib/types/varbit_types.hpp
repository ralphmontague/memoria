// bit and bit varying (docs/sql-pgboss-design.md, PB3): their input, output,
// coercions and order (pg_varbit.cpp), for value.cpp and the codecs. A value's
// bytes (Value::s) are PostgreSQL's VarBit without its varlena header: the bit
// length (int32, native order), then the bits, the last byte's unused bits 0.
#pragma once

#include <memoria/core/error.hpp>

#include <cstdint>
#include <string>
#include <string_view>

namespace memoria::sql::varbit {

// The input (bit_in, varbit_in: '0101', 'b0101', 'x1F') of a type of the
// length `typmod` (-1: any): the value's bytes.
// bit_out: the digits.
// The coercion to a type's length (bit(), varbit(): `explicit_` a cast's,
// padding or truncating; else 22026 on another length).
// bitfromint4, bitfromint8 (typmod -1: bit(1)); bittoint4, bittoint8.
// bit_send / varbit_send and bit_recv / varbit_recv.

// bitcmp (native): the bytes as unsigned, then the length.
// A btree key of bitcmp's order: the bytes (0 escaped as 0 0xFF), 0 0, the length.
// bit_and, bit_or, bitxor ('&', '|', '#'): 22026 on strings of other lengths.
Expected<std::string> bitwise(char op, std::string_view a, std::string_view b);
// The value's bit length.
int32_t bit_length(std::string_view image) noexcept;

// The type's operations are varbit's (lib/exec/pg_varbit.cpp), a port of PostgreSQL compiled with its SQL
// functions over the statement, which are sql-exec's. sql-types reaches them
// through this table, which that file fills when the library starts
// (docs/sql-catalog-split-design.md, 2.5).
struct TypeOps {
    Expected<std::string> (*input)(std::string_view text, bool varying, int32_t typmod);
    std::string (*output)(std::string_view image);
    Expected<std::string> (*coerce)(std::string_view image, bool varying, int32_t typmod, bool explicit_);
    Expected<std::string> (*from_int)(int64_t v, bool int8, int32_t typmod);
    Expected<int64_t> (*to_int)(std::string_view image, bool int8);
    std::string (*send)(std::string_view image);
    Expected<std::string> (*recv)(std::string_view bytes, bool varying, int32_t typmod);
    int (*compare)(std::string_view a, std::string_view b);
    void (*key)(std::string_view image, std::string& out);
};
extern TypeOps type_ops;   // lib/types/ported.cpp

inline Expected<std::string> input(std::string_view text, bool varying, int32_t typmod) { return type_ops.input(text, varying, typmod); }
inline std::string output(std::string_view image) { return type_ops.output(image); }
inline Expected<std::string> coerce(std::string_view image, bool varying, int32_t typmod, bool explicit_) { return type_ops.coerce(image, varying, typmod, explicit_); }
inline Expected<std::string> from_int(int64_t v, bool int8, int32_t typmod) { return type_ops.from_int(v, int8, typmod); }
inline Expected<int64_t> to_int(std::string_view image, bool int8) { return type_ops.to_int(image, int8); }
inline std::string send(std::string_view image) { return type_ops.send(image); }
inline Expected<std::string> recv(std::string_view bytes, bool varying, int32_t typmod) { return type_ops.recv(bytes, varying, typmod); }
inline int compare(std::string_view a, std::string_view b) noexcept { return type_ops.compare(a, b); }
inline void key(std::string_view image, std::string& out) { return type_ops.key(image, out); }

}
