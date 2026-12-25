// bit and bit varying (docs/sql-pgboss-design.md, PB3): PostgreSQL 19.0's
// varbit.c ported (pg_varbit.cpp), on the engine's values. A value's bytes
// (Value::s) are PostgreSQL's VarBit without its varlena header: the bit
// length (int32, native order), then the bits, the last byte's unused bits 0.
#pragma once

#include "../core/signatures.hpp"
#include "exec.hpp"
#include "../types/varbit_types.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace memoria::sql::varbit {

// Fn::bit_fn: the function of its arguments (none NULL).
Expected<Value> call(Op op, std::span<const Value> args, Ctx& ctx);

}
