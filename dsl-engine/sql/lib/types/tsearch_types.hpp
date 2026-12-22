// Full text search (docs/sql-fts-extensions-design.md, FTS1): tsvector's and
// tsquery's input, output and order (pg_tsearch.cpp), for value.cpp and the
// codecs. A value's bytes (Value::s) are PostgreSQL's image of it without the
// varlena header (TSVectorData, TSQueryData from `size` on).
#pragma once

#include <memoria/core/error.hpp>

#include <cstdint>
#include <string>
#include <string_view>

namespace memoria::sql::tsearch {

// Input and output (tsvectorin, tsvectorout, tsqueryin, tsqueryout): 22P02,
// 54000 and the parsers' errors as PostgreSQL's.
// Binary I/O (tsvectorsend, tsvectorrecv, tsquerysend, tsqueryrecv).

// A key of the value whose byte order is PostgreSQL's btree order
// (silly_cmp_tsvector, CompareTSQ) and whose equality is its equality: the
// engine's compare, hash and index keys are of it. Self-delimiting.

// The type's operations are tsearch's (lib/exec/pg_tsearch.cpp), a port of PostgreSQL compiled with its SQL
// functions over the statement, which are sql-exec's. sql-types reaches them
// through this table, which that file fills when the library starts
// (docs/sql-catalog-split-design.md, 2.5).
struct TypeOps {
    Expected<std::string> (*vector_in)(std::string_view text);
    Expected<std::string> (*vector_out)(std::string_view image);
    Expected<std::string> (*query_in)(std::string_view text);
    Expected<std::string> (*query_out)(std::string_view image);
    Expected<std::string> (*vector_send)(std::string_view image);
    Expected<std::string> (*vector_recv)(std::string_view bytes);
    Expected<std::string> (*query_send)(std::string_view image);
    Expected<std::string> (*query_recv)(std::string_view bytes);
    void (*vector_key)(std::string_view image, std::string& out);
    void (*query_key)(std::string_view image, std::string& out);
    int (*vector_compare)(std::string_view a, std::string_view b);
    int (*query_compare)(std::string_view a, std::string_view b);
    uint64_t (*vector_hash)(std::string_view image);
    uint64_t (*query_hash)(std::string_view image);
};
extern TypeOps type_ops;   // lib/types/ported.cpp

inline Expected<std::string> vector_in(std::string_view text) { return type_ops.vector_in(text); }
inline Expected<std::string> vector_out(std::string_view image) { return type_ops.vector_out(image); }
inline Expected<std::string> query_in(std::string_view text) { return type_ops.query_in(text); }
inline Expected<std::string> query_out(std::string_view image) { return type_ops.query_out(image); }
inline Expected<std::string> vector_send(std::string_view image) { return type_ops.vector_send(image); }
inline Expected<std::string> vector_recv(std::string_view bytes) { return type_ops.vector_recv(bytes); }
inline Expected<std::string> query_send(std::string_view image) { return type_ops.query_send(image); }
inline Expected<std::string> query_recv(std::string_view bytes) { return type_ops.query_recv(bytes); }
inline void vector_key(std::string_view image, std::string& out) { return type_ops.vector_key(image, out); }
inline void query_key(std::string_view image, std::string& out) { return type_ops.query_key(image, out); }
inline int vector_compare(std::string_view a, std::string_view b) noexcept { return type_ops.vector_compare(a, b); }
inline int query_compare(std::string_view a, std::string_view b) noexcept { return type_ops.query_compare(a, b); }
inline uint64_t vector_hash(std::string_view image) noexcept { return type_ops.vector_hash(image); }
inline uint64_t query_hash(std::string_view image) noexcept { return type_ops.query_hash(image); }

}
