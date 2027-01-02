#!/usr/bin/env bash
# Parses test results to generate a GitHub Actions step summary and determine overall test status.

set -euo pipefail

# Parse command line arguments
PLATFORM="solaris"
ARTIFACT_PATTERN="all-artifacts/test-results-*"
ACTIVE_RUNNERS=""
IS_CANCELLED="false"
TOTAL_BATCHES=""
STATUS_CONTEXT_SUFFIX=""
TIMESTAMP_FILTER=""

while [[ $# -gt 0 ]]; do
    case $1 in
    --platform)
        PLATFORM="$2"
        shift 2
        ;;
    --artifact-pattern)
        ARTIFACT_PATTERN="$2"
        shift 2
        ;;
    --active-runners)
        ACTIVE_RUNNERS="$2"
        shift 2
        ;;
    --is-cancelled)
        IS_CANCELLED="true"
        shift 1
        ;;
    --total-batches)
        TOTAL_BATCHES="$2"
        shift 2
        ;;
    --status-context-suffix)
        STATUS_CONTEXT_SUFFIX="$2"
        shift 2
        ;;
    --timestamp)
        TIMESTAMP_FILTER="$2"
        shift 2
        ;;
    *)
        echo "ERROR: Unknown argument $1" >&2
        echo "Usage: $0 --platform (arc|asan|solaris|rtems) \\" >&2
        echo "       [--artifact-pattern <pattern>] \\" >&2
        echo "       [--active-runners <count>] \\" >&2
        echo "       [--is-cancelled] \\" >&2
        echo "       [--total-batches <batch_count>] \\" >&2
        echo "       [--status-context-suffix <suffix>] \\" >&2
        echo "       [--timestamp <timestamp>]" >&2
        exit 1
        ;;
    esac
done

# Validate platform
if [[ "$PLATFORM" != "arc" && "$PLATFORM" != "asan" && "$PLATFORM" != "solaris" && "$PLATFORM" != "rtems" ]]; then
    echo "ERROR: Invalid platform '$PLATFORM'. Must be 'arc', 'asan', 'solaris', or 'rtems'." >&2
    exit 1
fi

echo "Generating test summary for platform: $PLATFORM"

# Fallbacks for local testing (if running outside of GitHub Actions)
if [ -z "${GITHUB_STEP_SUMMARY:-}" ]; then
    GITHUB_STEP_SUMMARY="/dev/stdout"
fi
if [ -z "${GITHUB_OUTPUT:-}" ]; then
    GITHUB_OUTPUT="/dev/stdout"
fi
if [ -z "${GITHUB_SERVER_URL:-}" ]; then
    GITHUB_SERVER_URL="https://github.com"
fi
if [ -z "${GITHUB_REPOSITORY:-}" ]; then
    GITHUB_REPOSITORY="unknown/repo"
fi
if [ -z "${GITHUB_RUN_ID:-}" ]; then
    GITHUB_RUN_ID="0"
fi

# Build URL back to workflow run
WORKFLOW_URL="${GITHUB_SERVER_URL}/${GITHUB_REPOSITORY}/actions/runs/${GITHUB_RUN_ID}"

# Per-platform parameters for the Arc/ASAN family (they share table shape and parsing)
ARTIFACT_REGEX=""
DISPLAY_PREFIX=""
CONTEXT_PREFIX=""
HEADING=""
if [[ "$PLATFORM" == "arc" ]]; then
    ARTIFACT_REGEX='^test-results-arc-runner-set-(.+)-[0-9]{8}-[0-9]{6}(-high-speed)?-batch-[0-9]+$'
    DISPLAY_PREFIX=""
    CONTEXT_PREFIX="ci/arc-runner-set-"
    HEADING="## 📊 Arc Test Overview"
elif [[ "$PLATFORM" == "asan" ]]; then
    ARTIFACT_REGEX='^asan-test-results-arc-runner-set-(.+)-[0-9]{8}-[0-9]{6}(-high-speed)?-batch-[0-9]+$'
    DISPLAY_PREFIX="asan-"
    CONTEXT_PREFIX="ci/asan-arc-runner-set-"
    HEADING="## 📊 ASAN Test Overview"
fi

# Initialize based on platform
if [[ "$PLATFORM" == "solaris" ]]; then
    {
        echo "## 📊 Solaris Test Overview"
        echo "| Batch | Result | Failed Tests | Skipped Tests |"
        echo "|-------|--------|--------------|---------------|"
    } >>"$GITHUB_STEP_SUMMARY"
elif [[ "$PLATFORM" == "rtems" ]]; then
    {
        echo "## 📊 RTEMS Test Overview"
        echo "| RTEMS Version | Architecture | Build | Verification | Result |"
        echo "|---------------|--------------|-------|--------------|--------|"
    } >>"$GITHUB_STEP_SUMMARY"
else
    {
        echo "$HEADING"
        echo "| Runner | Batch | Result | Failed Tests | Skipped Tests |"
        echo "|--------|-------|--------|--------------|---------------|"
    } >>"$GITHUB_STEP_SUMMARY"
fi

OVERALL_STATUS="success"
FOUND_ANY_RESULTS=false

# For arc: collect per-runner status
declare -A runner_status         # runner -> success/failure
declare -A runner_failed         # runner -> comma-separated failed tests
declare -A processed_batches     # solaris batch tracking to help with cancelled workflows
declare -A processed_arc_batches # arc batch tracking

# Check if we have subdirectories or a flat structure
ARTIFACT_DIRS=()
for dir in ${ARTIFACT_PATTERN}; do
    if [ -d "$dir" ]; then
        ARTIFACT_DIRS+=("$dir")
    fi
done

# Filter by exact timestamp to prevent cross-contamination between
# baseline and high-speed runs that share the same workflow run ID.
if [ -n "${TIMESTAMP_FILTER:-}" ]; then
    FILTERED_DIRS=()
    for dir in "${ARTIFACT_DIRS[@]}"; do
        BASENAME=$(basename "$dir")
        if [[ "$BASENAME" == *"${TIMESTAMP_FILTER}-batch-"* || "$BASENAME" == *"${TIMESTAMP_FILTER}-high-speed-batch-"* ]]; then
            FILTERED_DIRS+=("$dir")
        fi
    done
    ARTIFACT_DIRS=("${FILTERED_DIRS[@]}")
    echo "Filtered to ${#ARTIFACT_DIRS[@]} directories matching timestamp '${TIMESTAMP_FILTER}'"
fi

# Handle flat structure (single artifact extracted directly to path)
# This happens when download-artifact@v8 downloads only ONE artifact
if [ ${#ARTIFACT_DIRS[@]} -eq 0 ] && ([ -f "all-artifacts/test-summary.txt" ] || [ $(find all-artifacts -maxdepth 1 -type f 2>/dev/null | wc -l) -gt 0 ]); then
    echo "Detected flat artifact structure (single artifact)"
    ARTIFACT_DIRS=("all-artifacts")
fi

# Loop through all artifact directories
for dir in "${ARTIFACT_DIRS[@]}"; do
    if [ -d "$dir" ]; then
        FOUND_ANY_RESULTS=true

        if [[ "$PLATFORM" == "solaris" ]]; then
            # Solaris: extract batch number (1-indexed)
            BATCH=$(basename "$dir" | sed 's/.*-batch-//')
            processed_batches[$BATCH]="true"
            PROGRESS_FILE="$dir/progress-batch-${BATCH}.txt"

            if [ -f "$PROGRESS_FILE" ]; then
                # Extract Failed Tests list
                FAILED=$(awk '/^failed: /{flag=1; next} /^$/{flag=0} flag {print $1}' "$PROGRESS_FILE" | tr -d '\r' | xargs | sed 's/ /, /g')

                # Extract Skipped Tests list
                SKIPPED=$(awk '/^skipped: /{flag=1; next} /^$/{flag=0} flag {print $1}' "$PROGRESS_FILE" | tr -d '\r' | xargs | sed 's/ /, /g')

                # Determine row result and update overall status if failure found
                if [ -n "$FAILED" ]; then
                    RESULT="❌ failed"
                    OVERALL_STATUS="failure"
                else
                    RESULT="✅ success"
                    FAILED="-"
                fi

                [ -z "$SKIPPED" ] && SKIPPED="-"
            else
                # Missing progress file indicates a batch-level failure (e.g., timeout or crash)
                FAILED="-"
                SKIPPED="-"
                RESULT="❌ no results"
                OVERALL_STATUS="failure"
            fi

            # Append row to table
            echo "| Batch $BATCH | $RESULT | $FAILED | $SKIPPED |" >>"$GITHUB_STEP_SUMMARY"

        elif [[ "$PLATFORM" == "arc" || "$PLATFORM" == "asan" ]]; then
            # Arc/ASAN: extract runner and batch from artifact name
            # Arc:  test-results-arc-runner-set-{os_name}-{timestamp}[-high-speed]-batch-{N}
            # ASAN: asan-test-results-arc-runner-set-{os_name}-{timestamp}[-high-speed]-batch-{N}
            # where {timestamp} is YYYYMMDD-HHMMSS, {os_name} is u22, u24, ol8, etc.,
            # and the optional -high-speed tag marks high-speed runs.
            BASENAME=$(basename "$dir")

            # Extract runner OS name with an anchored regex so ASAN artifacts
            # cannot cross-match the arc pattern (or vice versa)
            RUNNER=$(echo "$BASENAME" | sed -E -n "s/$ARTIFACT_REGEX/\1/p")
            BATCH=$(echo "$BASENAME" | sed -E -n 's/^.*-batch-([0-9]+)$/\1/p')

            # Sanity-check the extracted tokens; treat non-matching dirs as unusable
            if [[ ! "$RUNNER" =~ ^[a-z0-9]+$ ]] || [[ ! "$BATCH" =~ ^[0-9]+$ ]]; then
                echo "::warning::Skipping artifact dir with unrecognized name: $BASENAME" >&2
                OVERALL_STATUS="failure"
                continue
            fi

            # Display/key prefix so ASAN results never share an identifier with ARC
            DISPLAY_RUNNER="${DISPLAY_PREFIX}${RUNNER}"
            KEY_RUNNER="${DISPLAY_PREFIX}${RUNNER}"

            # Find progress file (may have different naming patterns)
            # Arc uses "progress" (no extension), Solaris uses "progress-batch-N.txt"
            PROGRESS_FILE=$(find "$dir" -name "progress*" -type f | head -n 1)

            # Track that this runner completed this specific batch
            processed_arc_batches["${KEY_RUNNER}-${BATCH}"]="true"

            if [ -n "$PROGRESS_FILE" ] && [ -f "$PROGRESS_FILE" ]; then
                # Extract Failed Tests list
                FAILED=$(awk '/^failed: /{flag=1; next} /^$/{flag=0} flag {print $1}' "$PROGRESS_FILE" | tr -d '\r' | xargs | sed 's/ /, /g')

                # Extract Skipped Tests list
                SKIPPED=$(awk '/^skipped: /{flag=1; next} /^$/{flag=0} flag {print $1}' "$PROGRESS_FILE" | tr -d '\r' | xargs | sed 's/ /, /g')

                # Check the exact job status from the workflow report
                JOB_REPORT_FILE="$dir/job-reports/arc-runner-set-${RUNNER}-${BATCH}.txt"
                IS_JOB_CANCELLED="false"
                if [ -f "$JOB_REPORT_FILE" ] && grep -q "cancelled" "$JOB_REPORT_FILE"; then
                    IS_JOB_CANCELLED="true"
                fi

                # Determine row result
                if [ "$IS_JOB_CANCELLED" = "true" ]; then
                    RESULT="⚠️ cancelled"
                    runner_status[$KEY_RUNNER]="error"
                    if [ -n "${runner_failed[$KEY_RUNNER]:-}" ]; then
                        runner_failed[$KEY_RUNNER]="${runner_failed[$KEY_RUNNER]}, Workflow cancelled"
                    else
                        runner_failed[$KEY_RUNNER]="Workflow cancelled"
                    fi
                    [ "$OVERALL_STATUS" != "failure" ] && OVERALL_STATUS="pending"
                    [ -z "$FAILED" ] && FAILED="-"
                elif [ -n "$FAILED" ]; then
                    RESULT="❌ failed"
                    runner_status[$KEY_RUNNER]="failure"
                    # Accumulate failed tests for this runner
                    if [ -n "${runner_failed[$KEY_RUNNER]:-}" ]; then
                        runner_failed[$KEY_RUNNER]="${runner_failed[$KEY_RUNNER]}, ${FAILED}"
                    else
                        runner_failed[$KEY_RUNNER]="$FAILED"
                    fi
                    OVERALL_STATUS="failure"
                else
                    RESULT="✅ success"
                    # Only set to success if not already failed
                    [ -z "${runner_status[$KEY_RUNNER]:-}" ] && runner_status[$KEY_RUNNER]="success"
                    FAILED="-"
                fi

                [ -z "$SKIPPED" ] && SKIPPED="-"
            else
                # Missing progress file
                runner_status[$KEY_RUNNER]="failure"
                FAILED="-"
                SKIPPED="-"
                RESULT="❌ no results"
                OVERALL_STATUS="failure"
            fi

            # Append row to table
            echo "| $DISPLAY_RUNNER | Batch $BATCH | $RESULT | $FAILED | $SKIPPED |" >>"$GITHUB_STEP_SUMMARY"

        else
            # RTEMS: extract version and architecture from artifact name or test-summary.txt
            BASENAME=$(basename "$dir")

            # Try to extract from directory name first
            if [[ "$BASENAME" =~ rtems([0-9]+)-([a-z0-9]+) ]]; then
                RTEMS_VERSION="${BASH_REMATCH[1]}"
                ARCH="${BASH_REMATCH[2]}"
            elif [ -f "$dir/test-summary.txt" ]; then
                # Flat structure: extract using awk and default to '?' if missing or empty
                RTEMS_VERSION=$(awk '/^RTEMS Version:/ {print $3}' "$dir/test-summary.txt" 2>/dev/null)
                ARCH=$(awk '/^Architecture:/ {print $2}' "$dir/test-summary.txt" 2>/dev/null)

                # Apply fallback if extraction returned an empty result
                RTEMS_VERSION="${RTEMS_VERSION:-?}"
                ARCH="${ARCH:-?}"
            else
                # Fallback: unknown
                RTEMS_VERSION="?"
                ARCH="?"
            fi

            # Parse verification report for overall status
            VERIFICATION_REPORT="$dir/verification-report.txt"
            BUILD_STATUS="❓"
            VERIFY_STATUS="❓"
            OVERALL_RESULT="❓ unknown"

            if [ -f "$VERIFICATION_REPORT" ]; then
                if grep -q "OVERALL RESULT: PASSED" "$VERIFICATION_REPORT"; then
                    BUILD_STATUS="✅"
                    VERIFY_STATUS="✅"
                    OVERALL_RESULT="✅ pass"
                elif grep -q "OVERALL RESULT: FAILED" "$VERIFICATION_REPORT"; then
                    BUILD_STATUS="✅" # Build succeeded if we got to verification
                    VERIFY_STATUS="❌"
                    OVERALL_RESULT="❌ fail"
                    OVERALL_STATUS="failure"
                else
                    # Verification report exists but no result line (incomplete)
                    BUILD_STATUS="✅"
                    VERIFY_STATUS="❓"
                    OVERALL_RESULT="❌ incomplete"
                    OVERALL_STATUS="failure"
                fi
            else
                # No verification report - check for build output
                BUILD_OUTPUT="$dir/build-output.txt"
                if [ -f "$BUILD_OUTPUT" ]; then
                    # Build output exists but no verification - likely build failure
                    BUILD_STATUS="❌"
                    VERIFY_STATUS="-"
                    OVERALL_RESULT="❌ build failed"
                    OVERALL_STATUS="failure"
                else
                    # No artifacts at all - test job may have crashed
                    BUILD_STATUS="-"
                    VERIFY_STATUS="-"
                    OVERALL_RESULT="❌ no results"
                    OVERALL_STATUS="failure"
                fi
            fi

            # Append row to table
            echo "| $RTEMS_VERSION | $ARCH | $BUILD_STATUS | $VERIFY_STATUS | $OVERALL_RESULT |" >>"$GITHUB_STEP_SUMMARY"
        fi
    fi
done

if [[ "$PLATFORM" == "solaris" ]] && [ -n "$TOTAL_BATCHES" ]; then
    for ((i = 1; i <= TOTAL_BATCHES; i++)); do
        if [ -z "${processed_batches[$i]:-}" ]; then
            if [ "$IS_CANCELLED" == "true" ]; then
                echo "| Batch $i | ⚠️ cancelled | - | - |" >>"$GITHUB_STEP_SUMMARY"
                [ "$OVERALL_STATUS" != "failure" ] && OVERALL_STATUS="pending"
            else
                echo "| Batch $i | ❌ missing | - | - |" >>"$GITHUB_STEP_SUMMARY"
                OVERALL_STATUS="failure"
            fi
        fi
    done
fi

if [[ ( "$PLATFORM" == "arc" || "$PLATFORM" == "asan" ) ]] && [ -n "$ACTIVE_RUNNERS" ] && [ "$ACTIVE_RUNNERS" != "null" ]; then
    # Parse the JSON array of active runners into a bash list
    RUNNER_LIST=$(echo "$ACTIVE_RUNNERS" | jq -r '.[]')

    while IFS= read -r full_runner; do
        [ -z "$full_runner" ] && continue
        # Extract just the OS name to match our internal array keys (e.g., "arc-runner-set-u22" -> "u22")
        short_runner=$(echo "$full_runner" | sed -E 's/^arc-runner-set-//')
        # Apply the platform prefix so ASAN keys never collide with ARC keys
        key_runner="${DISPLAY_PREFIX}${short_runner}"

        # Skip tokens that do not look like runner OS names; they would
        # otherwise be echoed into the step summary and status payload
        if [[ ! "$key_runner" =~ ^(asan-)?[a-z0-9]+$ ]]; then
            echo "::warning::Skipping unrecognized active runner: $full_runner" >&2
            continue
        fi

        # Check for missing batches if TOTAL_BATCHES is provided
        if [ -n "$TOTAL_BATCHES" ]; then
            for ((i = 1; i <= TOTAL_BATCHES; i++)); do
                if [ -z "${processed_arc_batches["${key_runner}-${i}"]:-}" ]; then
                    if [ "$IS_CANCELLED" == "true" ]; then
                        [ "$OVERALL_STATUS" != "failure" ] && OVERALL_STATUS="pending"
                        runner_status[$key_runner]="pending"
                        runner_failed[$key_runner]="Workflow cancelled"
                        echo "| $key_runner | Batch $i | ⚠️ cancelled | - | - |" >>"$GITHUB_STEP_SUMMARY"
                    else
                        OVERALL_STATUS="failure"
                        runner_status[$key_runner]="failure"
                        runner_failed[$key_runner]="Runner crashed or failed to report"
                        echo "| $key_runner | Batch $i | ❌ missing | - | - |" >>"$GITHUB_STEP_SUMMARY"
                    fi
                fi
            done
        fi
    done <<< "$RUNNER_LIST"
fi

# Handle edge case where no test results were downloaded
if [ "$FOUND_ANY_RESULTS" = "false" ]; then
    if [ "$IS_CANCELLED" = "true" ]; then
        [ "$OVERALL_STATUS" != "failure" ] && OVERALL_STATUS="pending"
        if [[ "$PLATFORM" == "solaris" ]]; then
            echo "| N/A | ⚠️ cancelled | - | - |" >>"$GITHUB_STEP_SUMMARY"
        elif [[ "$PLATFORM" == "rtems" ]]; then
            echo "| N/A | N/A | - | - | ⚠️ cancelled |" >>"$GITHUB_STEP_SUMMARY"
        else
            echo "| N/A | N/A | ⚠️ cancelled | - | - |" >>"$GITHUB_STEP_SUMMARY"
        fi
    else
        echo "ERROR: No test results found - all jobs may have failed"
        OVERALL_STATUS="failure"

        if [[ "$PLATFORM" == "solaris" ]]; then
            echo "| N/A | ❌ no results | - | - |" >>"$GITHUB_STEP_SUMMARY"
        elif [[ "$PLATFORM" == "rtems" ]]; then
            echo "| N/A | N/A | - | - | ❌ no results |" >>"$GITHUB_STEP_SUMMARY"
        else
            echo "| N/A | N/A | ❌ no results | - | - |" >>"$GITHUB_STEP_SUMMARY"
        fi
    fi
fi

# Output status based on platform
if [[ "$PLATFORM" == "rtems" ]]; then
    # RTEMS: simple overall status (no per-runner payload needed)
    echo "status=$OVERALL_STATUS" >>"$GITHUB_OUTPUT"

    if [ "$OVERALL_STATUS" = "failure" ]; then
        echo "One or more RTEMS matrix combinations failed"
    else
        echo "All RTEMS matrix combinations passed"
    fi

elif [[ "$PLATFORM" == "solaris" ]]; then
    # Solaris: single overall status
    echo "status=$OVERALL_STATUS" >>"$GITHUB_OUTPUT"

    if [ "$OVERALL_STATUS" = "failure" ]; then
        echo "Tests FAILED"
    elif [ "$OVERALL_STATUS" = "pending" ]; then
        echo "Tests PENDING, cancelled"
    else
        echo "All tests PASSED"
    fi

else
    # Arc/ASAN: per-runner status payload
    # Build JSON array of status objects for set-pr-status action
    STATUS_PAYLOAD="["
    FIRST=true

    for runner in "${!runner_status[@]}"; do
        state="${runner_status[$runner]}"

        # Determine description
        if [ "$state" = "error" ]; then
            description="${runner_failed[$runner]}"
        elif [ "$state" = "failure" ]; then
            if [ -n "${runner_failed[$runner]:-}" ]; then
                description="Tests failed: ${runner_failed[$runner]}"
            else
                description="Tests failed or no results"
            fi
        else
            description="All tests passed"
        fi

        # Build status context (e.g., "ci/arc-runner-set-u22" or "ci/asan-arc-runner-set-u22")
        # Use suffix directly if provided (e.g., "high-speed" -> "ci/high-speed");
        # otherwise keep the platform-specific prefix so ASAN and ARC contexts stay distinct
        SUFFIX="${STATUS_CONTEXT_SUFFIX:-}"
        if [ -n "$SUFFIX" ]; then
            context="ci/${SUFFIX}"
        else
            # $runner carries the display prefix (e.g. "asan-u24"); strip it so the
            # context is not doubled up (e.g. "ci/asan-arc-runner-set-u24")
            BARE_RUNNER="${runner#"${DISPLAY_PREFIX}"}"
            context="${CONTEXT_PREFIX}${BARE_RUNNER}"
        fi

        # Add to JSON array
        if [ "$FIRST" = true ]; then
            FIRST=false
        else
            STATUS_PAYLOAD+=","
        fi

        STATUS_PAYLOAD+=$(jq -nc \
            --arg runner "$runner" \
            --arg context "$context" \
            --arg state "$state" \
            --arg description "$description" \
            --arg url "$WORKFLOW_URL" \
            '{runner: $runner, context: $context, state: $state, description: $description, target_url: $url}')
    done

    STATUS_PAYLOAD+="]"

    # Output both overall status and per-runner payload
    {
        echo "status=$OVERALL_STATUS"
        echo "status_payload=$STATUS_PAYLOAD"
    } >>"$GITHUB_OUTPUT"

    if [ "$OVERALL_STATUS" = "failure" ]; then
        echo "Tests FAILED (see per-runner status)"
    elif [ "$OVERALL_STATUS" = "pending" ]; then
        echo "Tests still pending, likely cancelled"
    else
        echo "All tests PASSED"
    fi
fi
