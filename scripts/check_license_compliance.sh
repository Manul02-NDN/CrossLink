#!/bin/bash
# check_license_compliance — CrossLink ULAC-256 Edition (macOS / Linux side; Windows: check_license_compliance.ps1)
#  1. every built Mach-O links only OS libraries (/usr/lib, /System/Library) — `otool -L`;
#  2. no copyleft / proprietary-SDK markers in the sources (GPL/LGPL/AGPL texts or SPDX ids, Steinberg ASIO/VST SDK
#     headers, JUCE, Qt);
#  3. THIRD_PARTY_NOTICES.md exists and lists the third-party components (expected: none).
# usage: check_license_compliance.sh <source dir> <build dir> [ulac256 dir]
set -uo pipefail
SRC="${1:?source dir}"
BLD="${2:?build dir}"
if [ -n "${3:-}" ]; then
    ULAC="$3"
elif [ -d "$SRC/../ulac256" ]; then
    ULAC="$SRC/../ulac256"
else
    ULAC="$SRC/../LanVid/ulac256"
fi
FAIL=0
BIN_COUNT=0
LIB_COUNT=0

# 1. binaries
while IFS= read -r -d '' f; do
    if file -b "$f" | grep -q "Mach-O"; then
        BIN_COUNT=$((BIN_COUNT + 1))
        while IFS= read -r dep; do
            LIB_COUNT=$((LIB_COUNT + 1))
            case "$dep" in
                /usr/lib/*|/System/Library/*) ;;
                *) echo "FAIL non-system dependency: ${f#$BLD/} -> $dep"; FAIL=1 ;;
            esac
        done < <(otool -L "$f" | tail -n +2 | awk '{print $1}' | grep -v "^@rpath/libclang_rt" )
        # ASan runtime is a toolchain library of the sanitizer build only (Apple LLVM, Apache-2.0 with LLVM exception)
    fi
done < <(find "$BLD" -type f -perm -u+x \( -path "*/CrossLinkAudio.driver/Contents/MacOS/*" -o -path "*.app/Contents/MacOS/*" -o -name "crosslink_node" -o -name "test_*" \) -print0)

# 2. sources
PATTERN='GNU (Lesser |Affero )?General Public License|SPDX-License-Identifier: *(A|L)?GPL|#include *[<"](asio\.h|asiosys\.h|iasiodrv\.h|pluginterfaces/|JuceHeader\.h|juce_|Q[A-Z][a-zA-Z]+)[>"]|Steinberg Media Technologies GmbH[ ,.]*All Rights Reserved|Copyright[^\n]*Steinberg'
HITS=$(grep -rEn --include='*.c' --include='*.cpp' --include='*.h' --include='*.hpp' --include='*.mm' --include='*.txt' --include='*.cmake' --include='*.inf' \
       "$PATTERN" "$SRC/src" "$SRC/include" "$SRC/driver" "$SRC/tests" "$SRC/CMakeLists.txt" "$ULAC/src" "$ULAC/include" "$ULAC/CMakeLists.txt" 2>/dev/null || true)
if [ -n "$HITS" ]; then echo "FAIL license markers:"; echo "$HITS" | sed "s|$SRC/||; s|$ULAC/|ulac256/|"; FAIL=1; fi
SRC_FILES=$(find "$SRC/src" "$SRC/include" "$SRC/driver" "$SRC/tests" "$ULAC/src" "$ULAC/include" -type f \( -name '*.c' -o -name '*.cpp' -o -name '*.h' -o -name '*.hpp' -o -name '*.mm' \) 2>/dev/null | wc -l | tr -d ' ')

# 3. notices
NOTICES="$SRC/THIRD_PARTY_NOTICES.md"
if [ ! -f "$NOTICES" ]; then echo "FAIL missing THIRD_PARTY_NOTICES.md"; FAIL=1; THIRD=-1
else THIRD=$(grep -cE '^\| *[^|-][^|]* *\| *(MIT|BSD|Apache|ISC|Zlib|CC0)' "$NOTICES" || true); fi

echo "LICENSE_COMPLIANCE binaries=$BIN_COUNT dependency_entries=$LIB_COUNT source_files_scanned=$SRC_FILES copyleft_or_sdk_markers=$( [ -n "$HITS" ] && echo "$HITS" | wc -l | tr -d ' ' || echo 0) third_party_components=$THIRD"
[ "$FAIL" -eq 0 ] && echo "PASS check_license_compliance" || echo "FAIL check_license_compliance"
exit $FAIL
