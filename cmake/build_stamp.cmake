# Writes build_stamp.h for src/report/build_info.h: the release tag (RELEASE),
# the commit (git describe of SRC) and the version resource numbers taken from
# the tag ("0.1.0-alpha1" -> 0,1,0,0; "dev" -> 0,0,0,0). The file is rewritten
# only when its text changes, so an unchanged stamp rebuilds nothing.
#   cmake -DSRC=<source dir> -DOUT=<header> -DRELEASE=<tag> -P build_stamp.cmake
set(COMMIT "unknown")
execute_process(COMMAND git -C "${SRC}" describe --always --dirty --abbrev=7 --exclude=*
                OUTPUT_VARIABLE _commit OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE _rc)
if(_rc EQUAL 0 AND NOT _commit STREQUAL "")
    set(COMMIT "${_commit}")
endif()
if(NOT RELEASE)
    set(RELEASE "dev")
endif()
set(NUM "0, 0, 0, 0")
if(RELEASE MATCHES "^v?([0-9]+)[.]([0-9]+)[.]([0-9]+)")
    set(NUM "${CMAKE_MATCH_1}, ${CMAKE_MATCH_2}, ${CMAKE_MATCH_3}, 0")
endif()
set(TEXT "#pragma once\n#define FO4RTX_RELEASE \"${RELEASE}\"\n#define FO4RTX_COMMIT \"${COMMIT}\"\n#define FO4RTX_VERSION_NUM ${NUM}\n")
set(OLD "")
if(EXISTS "${OUT}")
    file(READ "${OUT}" OLD)
endif()
if(NOT OLD STREQUAL TEXT)
    file(WRITE "${OUT}" "${TEXT}")
endif()
