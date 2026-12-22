// sql.modules.message's fixture: a file of sql-types that includes a header of
// sql-exec and calls a function sql-exec defines, both against the module graph.
#include "../exec/exec_fn.hpp"

int types_fn() { return exec_fn(); }
