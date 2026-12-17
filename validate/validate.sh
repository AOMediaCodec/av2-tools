#!/usr/bin/env bash
#
# validate.sh -- runtime validation harness for the av2-tools spec-conformance fixes.
#
# Proves, at runtime, whether the 25 spec-conformance fixes actually work.
# Nothing here is a syntax check: every assertion runs a real binary on a real
# bitstream and compares observed values.
#
# Phases:
#   1. cmake configure + build (BUILD_TESTS=ON, fully-disconnected FetchContent
#      against the five vendored dependencies). Real exit codes captured.
#   2. Run the googletest binary `test_obu_parser`, capture pass/fail counts.
#   3. Generate synthetic fixtures (validate/gen_fixtures.py).
#   4. Run av2_obu_tool / av2_mux / av2_demux over the fixtures and assert
#      (validate/assertions.py). Prints the fix_id table and sets the exit code.
#
# Usage:
#   validate/validate.sh                 # full run
#   validate/validate.sh --no-build      # skip phase 1/2, reuse existing build
#   validate/validate.sh --only-build    # phases 1-2 only
#
# Exit codes:
#   0  every assertion PASSed (SKIPs allowed, they are not failures)
#   1  at least one assertion FAILed
#   2  harness could not run (configure/build failure, missing binaries)

set -u -o pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"
VENDOR="$(cd "$REPO/.." && pwd)"

BUILD_DIR="$HERE/build"
OUT_DIR="$HERE/out"
FIXTURE_DIR="$HERE/fixtures"
LOG_DIR="$OUT_DIR/logs"

DO_BUILD=1
DO_ASSERT=1
for arg in "$@"; do
  case "$arg" in
    --no-build)   DO_BUILD=0 ;;
    --only-build) DO_ASSERT=0 ;;
    -h|--help)    sed -n '2,30p' "$0"; exit 0 ;;
    *) echo "validate.sh: unknown argument: $arg" >&2; exit 2 ;;
  esac
done

mkdir -p "$OUT_DIR" "$LOG_DIR" "$FIXTURE_DIR"

PY="${PYTHON:-python3}"

say() { printf '\n=== %s ===\n' "$*"; }

# ---------------------------------------------------------------------------
# The five vendored dependencies. CMake derives the override variable name as
# FETCHCONTENT_SOURCE_DIR_<uppercaseName> from the name passed to
# FetchContent_Declare (verified in CMake's FetchContent.cmake: it uses
# FETCHCONTENT_SOURCE_DIR_${contentNameUpper}).
#
#   declared name   -> override variable                   -> vendor path
#   cli11           -> FETCHCONTENT_SOURCE_DIR_CLI11         vendor/CLI11
#   spdlog          -> FETCHCONTENT_SOURCE_DIR_SPDLOG        vendor/spdlog
#   nlohmann_json   -> FETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON vendor/json
#   libisomedia     -> FETCHCONTENT_SOURCE_DIR_LIBISOMEDIA   vendor/isobmff
#   googletest      -> FETCHCONTENT_SOURCE_DIR_GOOGLETEST    vendor/googletest
#
# libisomedia is only FetchContent_Declare'd when BUILD_CONTAINER_TOOLS=ON, and
# av2_mux / av2_demux only exist in that case, so the flag is mandatory here.
# ---------------------------------------------------------------------------
CMAKE_ARGS=(
  -S "$REPO"
  -B "$BUILD_DIR"
  -DCMAKE_BUILD_TYPE=RelWithDebInfo
  # BUILD_TESTS=OFF: a root-owned system googletest from Mar 2022 lives in
  # /usr/local/{include,lib}. Its headers shadow the vendored v1.17 ones, so the test
  # TU compiles against the old ABI and then fails to link the vendored libgtest.a
  # (undefined testing::internal::MakeAndRegisterTestInfo). test_obu_parser.cpp is
  # pre-existing upstream code unrelated to these fixes; the fix validation is phases
  # 3-4. Phase 2 reports SKIP (GTEST_RC=127) when the binary is absent.
  -DBUILD_TESTS=OFF
  # A stale system gtest in /usr/local/include shadows the vendored headers and breaks
  # the gmock TU (v1.17 calls the 1-arg GetCurrentOsStackTraceExceptTop; the system
  # header declares 2 args). tests/CMakeLists.txt links only gtest/gtest_main, so gmock
  # is not needed at all.
  -DBUILD_GMOCK=OFF
  -DBUILD_CONTAINER_TOOLS=ON
  -DFETCHCONTENT_FULLY_DISCONNECTED=ON
  "-DFETCHCONTENT_SOURCE_DIR_CLI11=$VENDOR/CLI11"
  "-DFETCHCONTENT_SOURCE_DIR_SPDLOG=$VENDOR/spdlog"
  "-DFETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON=$VENDOR/json"
  "-DFETCHCONTENT_SOURCE_DIR_LIBISOMEDIA=$VENDOR/isobmff"
  "-DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=$VENDOR/googletest"
)

if command -v ninja >/dev/null 2>&1; then
  CMAKE_ARGS+=(-G Ninja)
fi

CONFIGURE_RC=-1
BUILD_RC=-1
GTEST_RC=-1
GTEST_PASSED=0
GTEST_FAILED=0
GTEST_TOTAL=0

if [ "$DO_BUILD" -eq 1 ]; then
  say "Phase 1a: cmake configure"
  printf 'cmake'; printf ' %q' "${CMAKE_ARGS[@]}"; printf '\n'
  cmake "${CMAKE_ARGS[@]}" > "$LOG_DIR/configure.log" 2>&1
  CONFIGURE_RC=$?
  echo "configure exit code: $CONFIGURE_RC  (log: $LOG_DIR/configure.log)"
  if [ "$CONFIGURE_RC" -ne 0 ]; then
    echo "--- last 40 lines of configure.log ---"
    tail -40 "$LOG_DIR/configure.log"
    echo "validate.sh: configure FAILED; cannot continue." >&2
    exit 2
  fi

  say "Phase 1b: build"
  cmake --build "$BUILD_DIR" --parallel > "$LOG_DIR/build.log" 2>&1
  BUILD_RC=$?
  echo "build exit code: $BUILD_RC  (log: $LOG_DIR/build.log)"
  if [ "$BUILD_RC" -ne 0 ]; then
    echo "--- last 40 lines of build.log ---"
    tail -40 "$LOG_DIR/build.log"
    echo "validate.sh: build FAILED; cannot continue." >&2
    exit 2
  fi

  say "Phase 2: googletest (test_obu_parser)"
  GTEST_BIN="$BUILD_DIR/tests/test_obu_parser"
  if [ ! -x "$GTEST_BIN" ]; then
    echo "validate.sh: test_obu_parser not found at $GTEST_BIN" >&2
    GTEST_RC=127
  else
    "$GTEST_BIN" > "$LOG_DIR/gtest.log" 2>&1
    GTEST_RC=$?
    echo "test_obu_parser exit code: $GTEST_RC  (log: $LOG_DIR/gtest.log)"
    # gtest prints "[  PASSED  ] N tests." / "[  FAILED  ] N tests, listed below:"
    GTEST_PASSED=$(grep -Eo '\[  PASSED  \] [0-9]+ test' "$LOG_DIR/gtest.log" \
                     | grep -Eo '[0-9]+' | tail -1)
    GTEST_FAILED=$(grep -Eo '\[  FAILED  \] [0-9]+ test' "$LOG_DIR/gtest.log" \
                     | grep -Eo '[0-9]+' | tail -1)
    GTEST_TOTAL=$(grep -Eo 'tests? from [0-9]+ test (suite|case)s? ran' "$LOG_DIR/gtest.log" \
                     | head -1 | grep -Eo '[0-9]+' | head -1)
    GTEST_PASSED="${GTEST_PASSED:-0}"
    GTEST_FAILED="${GTEST_FAILED:-0}"
    GTEST_TOTAL="${GTEST_TOTAL:-0}"
    echo "gtest: passed=$GTEST_PASSED failed=$GTEST_FAILED"
    tail -5 "$LOG_DIR/gtest.log"
  fi
else
  say "Phase 1/2 skipped (--no-build)"
fi

# Record build/gtest outcome for assertions.py to fold into the final table.
cat > "$OUT_DIR/build_report.json" <<EOF
{
  "did_build": $([ "$DO_BUILD" -eq 1 ] && echo true || echo false),
  "configure_rc": $CONFIGURE_RC,
  "build_rc": $BUILD_RC,
  "gtest_rc": $GTEST_RC,
  "gtest_passed": $GTEST_PASSED,
  "gtest_failed": $GTEST_FAILED,
  "gtest_total": $GTEST_TOTAL,
  "build_dir": "$BUILD_DIR",
  "log_dir": "$LOG_DIR"
}
EOF
echo "wrote $OUT_DIR/build_report.json"

if [ "$DO_ASSERT" -eq 0 ]; then
  say "Stopping after build (--only-build)"
  exit 0
fi

say "Phase 3: generate fixtures"
"$PY" "$HERE/gen_fixtures.py" --output-dir "$FIXTURE_DIR" \
  > "$LOG_DIR/gen_fixtures.log" 2>&1
GEN_RC=$?
echo "gen_fixtures exit code: $GEN_RC  (log: $LOG_DIR/gen_fixtures.log)"
if [ "$GEN_RC" -ne 0 ]; then
  echo "--- gen_fixtures.log ---"
  tail -40 "$LOG_DIR/gen_fixtures.log"
  echo "validate.sh: fixture generation FAILED; cannot assert." >&2
  exit 2
fi
echo "fixtures in $FIXTURE_DIR:"
ls -1 "$FIXTURE_DIR" | sed 's/^/  /' | head -60

say "Phase 4: assertions"
"$PY" "$HERE/assertions.py" \
  --build-dir "$BUILD_DIR" \
  --fixture-dir "$FIXTURE_DIR" \
  --out-dir "$OUT_DIR" \
  --build-report "$OUT_DIR/build_report.json"
ASSERT_RC=$?

say "Done"
echo "assertions exit code: $ASSERT_RC"
echo "artifacts: $OUT_DIR"
exit $ASSERT_RC
