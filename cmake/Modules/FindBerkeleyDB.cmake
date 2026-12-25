# FindBerkeleyDB.cmake
# -  Finds Berkeley DB library
#
# This module defines:
#  BERKELEYDB_FOUND - System has Berkeley DB
#  BERKELEYDB_INCLUDE_DIR - The Berkeley DB include directory
#  BERKELEYDB_LIBRARY - The Berkeley DB library
#  BERKELEYDB_VERSION - The Berkeley DB version (if detectable)

# Try to find the header
find_path(BERKELEYDB_INCLUDE_DIR
    NAMES db_cxx.h
    PATHS
        /usr/include
        /usr/local/include
        /usr/local/Cellar/berkeley-db/*/include
        /usr/local/Cellar/berkeley-db@5/*/include
        /usr/local/opt/berkeley-db/include
        /usr/local/opt/berkeley-db@5/include
        /opt/homebrew/include
        /opt/homebrew/Cellar/berkeley-db/*/include
        /opt/homebrew/Cellar/berkeley-db@5/*/include
        /opt/homebrew/opt/berkeley-db/include
        /opt/homebrew/opt/berkeley-db@5/include
        /opt/local/include
        /opt/include
        $ENV{BERKELEYDB_ROOT}/include
        $ENV{BerkeleyDB_ROOT}/include
    PATH_SUFFIXES
        db5
        db53
        db6
        bdb
)

# Try to find the library
find_library(BERKELEYDB_LIBRARY
    NAMES
        db_cxx-5.3
        db_cxx-5
        db_cxx-4.8
        db_cxx-6
        db_cxx-6.2
        db_cxx-18
        db_cxx
        libdb_cxx
    PATHS
        /usr/lib
        /usr/lib/x86_64-linux-gnu
        /usr/lib/aarch64-linux-gnu
        /usr/local/lib
        /usr/local/Cellar/berkeley-db/*/lib
        /usr/local/Cellar/berkeley-db@5/*/lib
        /usr/local/opt/berkeley-db/lib
        /usr/local/opt/berkeley-db@5/lib
        /opt/homebrew/lib
        /opt/homebrew/Cellar/berkeley-db/*/lib
        /opt/homebrew/Cellar/berkeley-db@5/*/lib
        /opt/homebrew/opt/berkeley-db/lib
        /opt/homebrew/opt/berkeley-db@5/lib
        /opt/local/lib
        /opt/lib
        $ENV{BERKELEYDB_ROOT}/lib
        $ENV{BerkeleyDB_ROOT}/lib
    PATH_SUFFIXES
        db5
        db53
        db6
)

# Try to determine version. The version macros are in db.h; db_cxx.h only includes it and never defines them.
if(BERKELEYDB_INCLUDE_DIR AND EXISTS "${BERKELEYDB_INCLUDE_DIR}/db.h")
    file(STRINGS "${BERKELEYDB_INCLUDE_DIR}/db.h" BERKELEYDB_VERSION_MAJOR_LINE
        REGEX "^#define[ \t]+DB_VERSION_MAJOR[ \t]+[0-9]+")
    file(STRINGS "${BERKELEYDB_INCLUDE_DIR}/db.h" BERKELEYDB_VERSION_MINOR_LINE
        REGEX "^#define[ \t]+DB_VERSION_MINOR[ \t]+[0-9]+")
    file(STRINGS "${BERKELEYDB_INCLUDE_DIR}/db.h" BERKELEYDB_VERSION_PATCH_LINE
        REGEX "^#define[ \t]+DB_VERSION_PATCH[ \t]+[0-9]+")

    if(BERKELEYDB_VERSION_MAJOR_LINE AND BERKELEYDB_VERSION_MINOR_LINE AND BERKELEYDB_VERSION_PATCH_LINE)
        string(REGEX REPLACE "^#define[ \t]+DB_VERSION_MAJOR[ \t]+([0-9]+).*" "\\1"
            _bdb_major "${BERKELEYDB_VERSION_MAJOR_LINE}")
        string(REGEX REPLACE "^#define[ \t]+DB_VERSION_MINOR[ \t]+([0-9]+).*" "\\1"
            _bdb_minor "${BERKELEYDB_VERSION_MINOR_LINE}")
        string(REGEX REPLACE "^#define[ \t]+DB_VERSION_PATCH[ \t]+([0-9]+).*" "\\1"
            _bdb_patch "${BERKELEYDB_VERSION_PATCH_LINE}")
        set(BERKELEYDB_VERSION "${_bdb_major}.${_bdb_minor}.${_bdb_patch}")
    endif()
endif()

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(BerkeleyDB
    REQUIRED_VARS BERKELEYDB_LIBRARY BERKELEYDB_INCLUDE_DIR
    VERSION_VAR BERKELEYDB_VERSION
)

mark_as_advanced(BERKELEYDB_INCLUDE_DIR BERKELEYDB_LIBRARY)

# Create imported target
if(BERKELEYDB_FOUND AND NOT TARGET BerkeleyDB::BerkeleyDB)
    add_library(BerkeleyDB::BerkeleyDB UNKNOWN IMPORTED)
    set_target_properties(BerkeleyDB::BerkeleyDB PROPERTIES
        IMPORTED_LOCATION "${BERKELEYDB_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${BERKELEYDB_INCLUDE_DIR}"
    )
endif()
