#!/bin/bash
# SPDX-License-Identifier: MIT

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LIBOQS_DIR="$(realpath "$SCRIPT_DIR/../..")"

notify() {
    printf '[%s] %s\n' "$(date '+%H:%M:%S')" "$*"
}

build() {
    local TOOL=$1
    local COMP_V=$2
    local LIBOQS_BUILD=$3
    local OPT_FLAG=$4
    local BUILD_DIR=$5
    local INPUT=$6

    # Remove build dir if OQS_MINIMAL_BUILD or input changed
    if [ -f "$BUILD_DIR/CMakeCache.txt" ]; then
        grep -q "OQS_MINIMAL_BUILD" "$BUILD_DIR/CMakeCache.txt" && rm -rf "$BUILD_DIR"
    fi

    # Handle a minimal liboqs build only if a single algorithm is passed as input, otherwise build the complete library
    local MINIMAL_BUILD_ARG=()
    if [[ -n "$INPUT" && "$INPUT" != "all" && "$INPUT" != "kems" && "$INPUT" != "sigs" ]]; then
        MINIMAL_BUILD_ARG=(-DOQS_MINIMAL_BUILD="$INPUT")
    fi

    mkdir -p "$BUILD_DIR"
    cd "$BUILD_DIR"
    local CMAKE_ARGS=("-S .." "-G Ninja" "${MINIMAL_BUILD_ARG[@]}" "-DCMAKE_C_COMPILER=$COMP_V" "-DOQS_OPT_TARGET=$LIBOQS_BUILD" "-DCMAKE_BUILD_TYPE=Debug" "-DOQS_USE_OPENSSL=OFF" "-DOQS_DIST_BUILD=OFF")

    case "$TOOL" in
        valgrind-varlat|valgrind)

            cmake "${CMAKE_ARGS[@]}" \
                -DCMAKE_C_FLAGS="$OPT_FLAG" \
                -DOQS_ENABLE_TEST_CONSTANT_TIME_VALGRIND=ON > /dev/null
            cmake --build . -j$(nproc) > /dev/null
            ;;
        memsan)

            # Generate suppression flags for all suppression files containing false positives
            SUP_DIR="$SCRIPT_DIR/tools/memsan/false_positives"
            ISSUES_DIR="$SCRIPT_DIR/tools/memsan/issues"
            SUP_FLAGS=()
            for f in "$SUP_DIR"/*; do
                [ -f "$f" ] || continue
                SUP_FLAGS+=( "-fsanitize-ignorelist=$f" )
            done
            for f in "$ISSUES_DIR"/*; do
                [ -f "$f" ] || continue
                SUP_FLAGS+=( "-fsanitize-ignorelist=$f" )
            done

            cmake "${CMAKE_ARGS[@]}" \
                -DBUILD_SHARED_LIBS=ON \
                -DOQS_ENABLE_TEST_CONSTANT_TIME_MEMSAN=ON \
                -DCMAKE_C_FLAGS="-fsanitize=memory -fsanitize-recover=all ${SUP_FLAGS[*]} $OPT_FLAG -g" \
                -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=memory" \
                -DCMAKE_SHARED_LINKER_FLAGS="-fsanitize=memory" > /dev/null
            cmake --build . -j$(nproc) > /dev/null
            ;;
        *)
            echo "Unknown tool: $TOOL"; return 1
            ;;
    esac
}

test() {
    local TOOL=$1
    local BUILD_DIR=$2
    local TEST_TYPE=$3
    local COMP_V="${4//-/_}"
    local TARGET=$5
    local ALGORITHM=$6
    local SCRIPT_DIR=$7

    if [[ "$TEST_TYPE" == "kem" ]]; then
        TEST_BINARY="test_kem"
        UPPER_TYPE="KEM"
    elif [[ "$TEST_TYPE" == "sig" ]]; then
        TEST_BINARY="test_sig"
        UPPER_TYPE="SIG"
    fi

    # Skip SLH-DSA when testing "all" or "sigs" (it takes long); a variant named
    # explicitly is tested. MemorySanitizer always skips it: slhdsa-c declassifies
    # its public values with Valgrind client requests only.
    if [[ "$ALGORITHM" == *SLH_DSA* ]] && [[ "$INPUT" == "all" || "$INPUT" == "sigs" || "$TOOL" == "memsan" ]]; then
        echo "Skipping ${UPPER_TYPE} ${ALGORITHM}"
        return 0
    fi

    # Skip Falcon for valgrind-varlat (known issue with AVX2 vector float operations in valgrind_varlat)
    if [[ "$TOOL" == "valgrind-varlat" && "$ALGORITHM" == *Falcon* ]]; then
        echo "Skipping ${UPPER_TYPE} ${ALGORITHM} for valgrind-varlat (tested separately with valgrind)"
        return 0
    fi

    LOG_DIR="${SCRIPT_DIR}/tools/${TOOL//-/_}/logs/${COMP_V}_${TARGET}"
    mkdir -p "$LOG_DIR"
    CURRENT_RUN_DIR="$LOG_DIR/$SANITIZED_OPT_FLAG"
    mkdir -p "$CURRENT_RUN_DIR"
    OUTPUT_DIR="$CURRENT_RUN_DIR/$TEST_TYPE"
    mkdir -p "$OUTPUT_DIR"
    SUMMARY_FILE="$OUTPUT_DIR/${TEST_TYPE}_summary.txt"

    # Check if this is first algorithm (header only once)
    if [[ ! -s "$SUMMARY_FILE" ]]; then
        {
            echo "========================================"
            echo "Compiled with: $COMP_FLAGS"
            echo "Compiler version: ${COMPILER_VERSION}"
            echo "Architecture: ${ARCH}"
            echo "========================================"
            echo ""
        } > "$SUMMARY_FILE"
    else
        echo "" >> "$SUMMARY_FILE"
    fi

    LOG_FILE="$OUTPUT_DIR/${ALGORITHM}_${TIMESTAMP}.log"
    echo -n "Testing $ALGORITHM ... " | tee -a "$SUMMARY_FILE"

    cd "$LIBOQS_DIR"

    # Execute CT tests based on the tool selected
    case "$TOOL" in
        valgrind-varlat|valgrind)
            # Generate suppression flags for all suppression files containing false positives
            SUP_DIR="$SCRIPT_DIR/tools/valgrind_varlat/false_positives"
            ISSUES_DIR="$SCRIPT_DIR/tools/valgrind_varlat/issues"
            SUP_FLAGS=()
            for f in "$SUP_DIR"/*; do
                [ -f "$f" ] || continue
                SUP_FLAGS+=( "--suppressions=$f" )
            done
            for f in "$ISSUES_DIR"/*; do
                [ -f "$f" ] || continue
                SUP_FLAGS+=( "--suppressions=$f" )
            done

            VALGRIND_BIN="valgrind_varlat"
            VARLAT_FLAGS=( "--variable-latency-errors=yes" )
            if [[ "$TOOL" == "valgrind" ]]; then
                VALGRIND_BIN="valgrind"
                VARLAT_FLAGS=()
            fi

            VALGRIND_OPTS=(
                "$VALGRIND_BIN"
                --tool=memcheck
                --gen-suppressions=all
                "${SUP_FLAGS[@]}"
                --error-exitcode=123
                --max-stackframe=20480000
                --num-callers=20
                "${VARLAT_FLAGS[@]}"
            )
    
            : > "$LOG_FILE"; : > "$LOG_FILE.count"
            "${VALGRIND_OPTS[@]}" "$BUILD_DIR"/tests/$TEST_BINARY "$ALGORITHM" 2>&1 | awk \
                -v log_file="$LOG_FILE" \
                -v count_file="$LOG_FILE.count" '
                    BEGIN {
                        unique_warnings_count = 0
                        in_block = 0
                        block = ""
                    }
                    {
                        if (in_block) {
                            block = block $0 "\n"
                            if ($0 ~ /^\}$/) {
                                # In-memory deduplication using entire block as associative array key
                                if (!seen[block]++) {
                                    print block >> log_file
                                    print "" >> log_file
                                    unique_warnings_count++
                                }
                                in_block = 0
                                block = ""
                            }
                            next
                        }
                        if ($0 ~ /^(=+[0-9]+=+\s*)?\{$/) {
                            in_block = 1
                            block = $0 "\n"
                        }
                    }
                    END {
                        print (unique_warnings_count + 0) > count_file
                        close(count_file)
                        close(log_file)
                    }
                '
            EXIT_CODE=${PIPESTATUS[0]}
            ERROR_COUNT=$(cat "$LOG_FILE.count" 2>/dev/null); ERROR_COUNT=${ERROR_COUNT:-0}
            ;;
        
        memsan)
            : > "$LOG_FILE"; : > "$LOG_FILE.count"
            MSAN_OPTIONS="halt_on_error=0${MSAN_OPTIONS:+:$MSAN_OPTIONS}" \
            "$BUILD_DIR"/tests/$TEST_BINARY "$ALGORITHM" 2>&1 | awk \
                -v log_file="$LOG_FILE" \
                -v count_file="$LOG_FILE.count" '
                BEGIN {
                    warnings = 0
                }
                /^SUMMARY: MemorySanitizer:/ {
                    # memcmp/bcmp warnings are known false positives but -fsanitize-ignorelist has no effect because they are not compiled by clang
                    # Skip their warnings here instead.
                    if ($0 ~ / in (memcmp|bcmp)$/) next
                    # In-memory deduplication using exact summary line as key
                    if (!seen[$0]++) {
                        warnings++
                        print >> log_file
                        fflush(log_file)
                    }
                }
                END {
                    print (warnings + 0) > count_file
                    close(count_file)
                    close(log_file)
                }
            '
            EXIT_CODE=${PIPESTATUS[0]}
            ERROR_COUNT=$(cat "$LOG_FILE.count" 2>/dev/null); ERROR_COUNT=${ERROR_COUNT:-0}
            ;;
        *)
            echo "Unknown tool: $TOOL"; return 1
            ;;
    esac

    RETVAL=0
    if [ "$ERROR_COUNT" -gt 0 ]; then
        echo "FAIL" | tee -a "$SUMMARY_FILE"
        echo "  → Found $ERROR_COUNT warnings" \
            | tee -a "$SUMMARY_FILE"
        RETVAL=1

    elif [ $EXIT_CODE -ne 0 ]; then
        echo "FAIL (Exit code: $EXIT_CODE)" | tee -a "$SUMMARY_FILE"
        RETVAL=1

    else
        echo "PASS" | tee -a "$SUMMARY_FILE"
    fi

    rm -f "$OUTPUT_DIR"/*.count
    return $RETVAL
}

# Lists every algorithm name in kem.h/sig.h, enabled or not
# Safe to call before build().
get_all_known_algs() {
    local ALG_TYPE="$1"
    local LIBOQS_DIR="$2"

    (cd "$LIBOQS_DIR" && python3 -c "import sys
sys.path.insert(0, 'tests')
import helpers
for alg in helpers.available_"$ALG_TYPE"s_by_name():
    print(alg)")
}

# Like get_all_known_algs, but only lists algorithms enabled in the build's oqsconfig.h
# Must be called after build().
get_enabled_algs() {
    local ALG_TYPE="$1"
    local LIBOQS_DIR="$2"

    (cd "$LIBOQS_DIR" && python3 -c "import sys
sys.path.insert(0, 'tests')
import helpers
for alg in helpers.available_"$ALG_TYPE"s_by_name():
    if helpers.is_"$ALG_TYPE"_enabled_by_name(alg):
        print(alg)
    else:
        print(f'Skipping {alg}: not enabled in this build', file=sys.stderr)")
}

# Read inputs from arguments
if [ "$#" -lt 4 ]; then
    echo "Usage: $0 <tool> <compiler_version> <target> <opt_flags...> <input>"
    echo "Tools: valgrind-varlat, valgrind, memsan"
    echo "Example: $0 valgrind-varlat clang-20 generic -O2 -fno-tree-vectorize all"
    exit 1
fi

TOOL="$1"
COMPILER="$2"
TARGET="$3"

# The last argument is the input (all/kems/sigs/<specific_variant>)
INPUT="${!#}"

# Collect all optimization flags between position 4 and the last-1 argument
if [ "$#" -gt 4 ]; then
    NUM_OPT_ARGS=$(( $# - 4 ))
    OPT_FLAG="${@:4:$NUM_OPT_ARGS}"
else
    OPT_FLAG=""
fi

SANITIZED_OPT_FLAG=$(printf "%s" "$OPT_FLAG" | tr ' ' '_' | tr -d '-' | tr -c '[:alnum:]_' '_')
if [ -z "$SANITIZED_OPT_FLAG" ]; then
    SANITIZED_OPT_FLAG=default
fi

BUILD_NAME="${TOOL//-/_}_${COMPILER//-/_}_${TARGET}_${SANITIZED_OPT_FLAG}"
BUILD_DIR="$LIBOQS_DIR/build_$BUILD_NAME"

# Export build dir for tests/helpers.py to find generated headers
export OQS_BUILD_DIR="$BUILD_DIR"
KEMS=$(get_all_known_algs kem "$LIBOQS_DIR")
SIGS=$(get_all_known_algs sig "$LIBOQS_DIR")

# Convert the user-facing algorithm name to its CMake OQS_MINIMAL_BUILD key.
# kem.h / sig.h define  OQS_<TYPE>_alg_<suffix> "<name>"  and <suffix> is exactly the
# OQS_ENABLE_<TYPE>_<suffix> option (the same rule tests/helpers.py uses), so read the key
# from there instead of guessing it from the name (e.g. "SDitH3-L1-gf2-fast" -> SIG_sdith_l1_gf2_fast,
# "Kyber512" -> KEM_kyber_512, "sntrup761" -> KEM_ntruprime_sntrup761, "OV-Is" -> SIG_uov_ov_Is).
alg_to_cmake_key() {
    local name="$1" type lower suffix
    for type in KEM SIG; do
        lower="${type,,}"
        suffix=$(awk -v want="\"$name\"" -v prefix="OQS_${type}_alg_" \
            '$1 == "#define" && index($2, prefix) == 1 && $3 == want { print substr($2, length(prefix) + 1); exit }' \
            "$LIBOQS_DIR/src/$lower/$lower.h")
        if [[ -n "$suffix" ]]; then echo "${type}_${suffix}"; return 0; fi
    done
    return 1
}
BUILD_INPUT="$INPUT"
case "$INPUT" in
    all|kems|sigs) ;;
    *)
        if ! BUILD_INPUT=$(alg_to_cmake_key "$INPUT"); then
            echo "Unknown algorithm '$INPUT': it is not defined in src/kem/kem.h or src/sig/sig.h" >&2
            echo "Enter a valid input: all/kems/sigs/<specific_variant>" >&2
            exit 1
        fi
        ;;
esac

# Build liboqs with the specified compilation parameters
notify "Preparing liboqs build (compiler=${COMPILER}, target=${TARGET}, flags=${OPT_FLAG})"
build "$TOOL" "$COMPILER" "$TARGET" "$OPT_FLAG" "$BUILD_DIR" "$BUILD_INPUT"

cd "$LIBOQS_DIR"

COMPILER_PATH=$(grep -E '^CMAKE_C_COMPILER:.*=' "$BUILD_DIR"/CMakeCache.txt | head -n1 | cut -d'=' -f2- | tr -d '\r')
COMPILER_VERSION=$("$COMPILER_PATH" --version 2>&1 | head -n1)
ARCH="$(uname -m)"
COMP_FLAGS=$(grep "CMAKE_C_FLAGS:" "$BUILD_DIR/CMakeCache.txt" | cut -d'=' -f2-)

TIMESTAMP="$(date '+%Y%m%d_%H%M%S')"
notify "Setting up ${TOOL} CT testing"

RUN_KEMS=()
RUN_SIGS=()

case "$INPUT" in
    all)
        RUN_KEMS=($(get_enabled_algs kem "$LIBOQS_DIR"))
        RUN_SIGS=($(get_enabled_algs sig "$LIBOQS_DIR"))
        ;;
    kems)
        RUN_KEMS=($(get_enabled_algs kem "$LIBOQS_DIR"))
        ;;
    sigs)
        RUN_SIGS=($(get_enabled_algs sig "$LIBOQS_DIR"))
        ;;
    *)
        if echo "$KEMS" | grep -Fxq "$INPUT"; then
            RUN_KEMS=("$INPUT")
        elif echo "$SIGS" | grep -Fxq "$INPUT"; then
            RUN_SIGS=("$INPUT")
        else
            echo "Enter a valid input: all/kems/sigs/<specific_variant>"
            exit 1
        fi
        ;;
esac

ANY_FAILED=0

for KEM in "${RUN_KEMS[@]}"; do
    test "$TOOL" "$BUILD_DIR" kem "$COMPILER" "$TARGET" "$KEM" "$SCRIPT_DIR" || ANY_FAILED=1
done

for SIG in "${RUN_SIGS[@]}"; do
    test "$TOOL" "$BUILD_DIR" sig "$COMPILER" "$TARGET" "$SIG" "$SCRIPT_DIR" || ANY_FAILED=1
done

notify "Finished ${TOOL} CT testing"
echo ""

# CI workflow fails if warning are encountered during testing
if [ "$ANY_FAILED" -ne 0 ]; then
    exit 1
fi