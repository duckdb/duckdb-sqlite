# This file is included by DuckDB's build system. It specifies which extension to load

# Extension from this repo
duckdb_extension_load(sqlite_scanner
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
)

# Any extra extensions that should be built
# e.g.: duckdb_extension_load(json)
duckdb_extension_load(tpch)

# The remote-SQLite tests need httpfs, needs to be synchronized with the httpfs
# config in duckdb/.github/config/extensions/httpfs.cmake
if(NOT EMSCRIPTEN AND DEFINED ENV{SQLITE_ENABLE_HTTPFS_TESTS})
    duckdb_extension_load(httpfs
        GIT_URL https://github.com/duckdb/duckdb-httpfs
        GIT_TAG 1f4ff4e6ad4d4fe7e614c16048bba66ec25eedd3 # main 2026-12-04 pin
        APPLY_PATCHES
    )
endif()
