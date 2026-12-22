# sql.modules.message's fixture (scripts/sql-modules.py): a tree of two modules, its
# objects at the paths of their sources, as the engine's.
add_library(MemoriaSqlModulesFixture OBJECT lib/types/uses_exec.cpp lib/exec/exec_fn.cpp)
