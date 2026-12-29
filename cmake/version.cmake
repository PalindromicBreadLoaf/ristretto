# Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
# SPDX-License-Identifier: GPL-2.0-or-later

execute_process(
    COMMAND git describe --always --dirty --exclude=*
    WORKING_DIRECTORY ${SOURCE_DIR}
    OUTPUT_VARIABLE COMMIT
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
if(NOT COMMIT)
    set(COMMIT "unknown")
endif()

file(CONFIGURE OUTPUT ${OUTPUT} CONTENT
"#define RISTRETTO_VERSION \"@VERSION@\"
#define RISTRETTO_COMMIT \"@COMMIT@\"
" @ONLY)
