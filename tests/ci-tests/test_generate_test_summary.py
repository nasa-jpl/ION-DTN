"""
Unit tests for generate-test-summary.sh (Arc/ASAN code path).

Tests build fixture artifact directories in a temporary directory, run the
script with bash, and check the step summary and the status_payload output.

Tests validate the following functionality:
- High-speed artifact names are parsed (runner and batch extracted)
- Status contexts keep the platform-specific prefix when no suffix is given
- --status-context-suffix overrides the platform-specific prefix
- Artifacts are rejected when they belong to the other platform
- Non-high-speed names and the timestamp filter keep working
"""

import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT_PATH = REPO_ROOT / ".github" / "scripts" / "generate-test-summary.sh"

TIMESTAMP = "20261201-120000"


def make_artifact(root: Path, name: str) -> Path:
    """Create an artifact directory with a passing progress file."""
    artifact = root / name
    artifact.mkdir(parents=True)
    (artifact / "progress").write_text("all tests passed\n")
    return artifact


def run_script(temp_dir: Path, args: list[str]) -> dict:
    """Run the summary script and return its exit code, summary, outputs, and stderr."""
    summary_file = temp_dir / "step-summary.md"
    output_file = temp_dir / "github-output.txt"
    summary_file.write_text("")
    output_file.write_text("")

    env = {
        "PATH": os.environ.get("PATH", ""),
        "GITHUB_STEP_SUMMARY": str(summary_file),
        "GITHUB_OUTPUT": str(output_file),
        "GITHUB_SERVER_URL": "https://github.example",
        "GITHUB_REPOSITORY": "example/repo",
        "GITHUB_RUN_ID": "1",
    }
    result = subprocess.run(
        ["bash", str(SCRIPT_PATH), *args],
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )
    return {
        "returncode": result.returncode,
        "summary": summary_file.read_text(),
        "output": output_file.read_text(),
        "stderr": result.stderr,
    }


def status_payload(output: str) -> list[dict]:
    """Extract and decode the status_payload entries from the GITHUB_OUTPUT text."""
    for line in output.splitlines():
        if line.startswith("status_payload="):
            return json.loads(line[len("status_payload=") :])
    raise AssertionError(f"status_payload not found in output:\n{output}")


class TestGenerateTestSummary(unittest.TestCase):
    """Test cases for generate-test-summary.sh Arc/ASAN parsing."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.temp_dir = Path(self._tmp.name)
        self.artifacts = self.temp_dir / "artifacts"
        self.artifacts.mkdir()

    def tearDown(self):
        self._tmp.cleanup()

    def arc_args(self, pattern, suffix=None, timestamp=None):
        """Build argv for an Arc run that scans the given artifact glob."""
        args = [
            "--platform",
            "arc",
            "--artifact-pattern",
            str(pattern),
            "--active-runners",
            '["arc-runner-set-u24"]',
            "--total-batches",
            "1",
        ]
        if suffix is not None:
            args += ["--status-context-suffix", suffix]
        if timestamp is not None:
            args += ["--timestamp", timestamp]
        return args

    def asan_args(self, pattern, suffix=None, timestamp=None):
        """Build argv for an ASAN run that scans the given artifact glob."""
        args = [
            "--platform",
            "asan",
            "--artifact-pattern",
            str(pattern),
            "--active-runners",
            '["arc-runner-set-u24"]',
            "--total-batches",
            "1",
        ]
        if suffix is not None:
            args += ["--status-context-suffix", suffix]
        if timestamp is not None:
            args += ["--timestamp", timestamp]
        return args

    def test_parse_high_speed_arc_artifact_name(self):
        """A high-speed Arc artifact name is parsed and reported without a skip warning."""
        make_artifact(
            self.artifacts,
            f"test-results-arc-runner-set-u24-{TIMESTAMP}-high-speed-batch-1",
        )
        result = run_script(
            self.temp_dir,
            self.arc_args(
                self.artifacts / "test-results-*", suffix="high-speed", timestamp=TIMESTAMP
            ),
        )
        self.assertEqual(result["returncode"], 0, result["stderr"])
        self.assertNotIn("unrecognized name", result["stderr"])
        self.assertIn("| u24 | Batch 1 |", result["summary"])

    def test_parse_high_speed_asan_artifact_name(self):
        """A high-speed ASAN artifact name is parsed and reported without a skip warning."""
        make_artifact(
            self.artifacts,
            f"asan-test-results-arc-runner-set-u24-{TIMESTAMP}-high-speed-batch-1",
        )
        result = run_script(
            self.temp_dir,
            self.asan_args(
                self.artifacts / "asan-test-results-*", suffix="high-speed", timestamp=TIMESTAMP
            ),
        )
        self.assertEqual(result["returncode"], 0, result["stderr"])
        self.assertNotIn("unrecognized name", result["stderr"])
        self.assertIn("| asan-u24 | Batch 1 |", result["summary"])

    def test_asan_context_uses_asan_prefix_without_suffix(self):
        """Without a suffix, ASAN status contexts keep the ASAN platform prefix."""
        make_artifact(self.artifacts, f"asan-test-results-arc-runner-set-u24-{TIMESTAMP}-batch-1")
        result = run_script(
            self.temp_dir, self.asan_args(self.artifacts / "asan-test-results-*")
        )
        self.assertEqual(result["returncode"], 0, result["stderr"])
        contexts = [entry["context"] for entry in status_payload(result["output"])]
        self.assertEqual(contexts, ["ci/asan-arc-runner-set-u24"])

    def test_arc_context_uses_arc_prefix_without_suffix(self):
        """Without a suffix, Arc status contexts keep the Arc platform prefix."""
        make_artifact(self.artifacts, f"test-results-arc-runner-set-u24-{TIMESTAMP}-batch-1")
        result = run_script(self.temp_dir, self.arc_args(self.artifacts / "test-results-*"))
        self.assertEqual(result["returncode"], 0, result["stderr"])
        contexts = [entry["context"] for entry in status_payload(result["output"])]
        self.assertEqual(contexts, ["ci/arc-runner-set-u24"])

    def test_suffix_overrides_platform_prefix(self):
        """An explicit status context suffix replaces the platform-specific prefix."""
        make_artifact(
            self.artifacts,
            f"test-results-arc-runner-set-u24-{TIMESTAMP}-high-speed-batch-1",
        )
        result = run_script(
            self.temp_dir,
            self.arc_args(
                self.artifacts / "test-results-*", suffix="high-speed", timestamp=TIMESTAMP
            ),
        )
        self.assertEqual(result["returncode"], 0, result["stderr"])
        contexts = [entry["context"] for entry in status_payload(result["output"])]
        self.assertEqual(contexts, ["ci/high-speed"])

    def test_asan_artifact_rejected_under_arc_platform(self):
        """An ASAN artifact directory is not accepted when running as the Arc platform."""
        make_artifact(self.artifacts, f"asan-test-results-arc-runner-set-u24-{TIMESTAMP}-batch-1")
        result = run_script(
            self.temp_dir,
            ["--platform", "arc", "--artifact-pattern", str(self.artifacts / "*")],
        )
        self.assertIn("unrecognized name", result["stderr"])
        self.assertEqual(status_payload(result["output"]), [])

    def test_arc_artifact_rejected_under_asan_platform(self):
        """An Arc artifact directory is not accepted when running as the ASAN platform."""
        make_artifact(self.artifacts, f"test-results-arc-runner-set-u24-{TIMESTAMP}-batch-1")
        result = run_script(
            self.temp_dir,
            ["--platform", "asan", "--artifact-pattern", str(self.artifacts / "*")],
        )
        self.assertIn("unrecognized name", result["stderr"])
        self.assertEqual(status_payload(result["output"]), [])

    def test_parse_non_high_speed_artifact_name(self):
        """A standard Arc artifact name without the high-speed tag still parses."""
        make_artifact(self.artifacts, f"test-results-arc-runner-set-u22-{TIMESTAMP}-batch-2")
        result = run_script(
            self.temp_dir,
            [
                "--platform",
                "arc",
                "--artifact-pattern",
                str(self.artifacts / "test-results-*"),
                "--active-runners",
                '["arc-runner-set-u22"]',
                "--total-batches",
                "2",
            ],
        )
        self.assertNotIn("unrecognized name", result["stderr"])
        self.assertIn("| u22 | Batch 2 |", result["summary"])

    def test_timestamp_filter_selects_high_speed_run(self):
        """The timestamp filter keeps the high-speed run and drops a baseline run."""
        make_artifact(
            self.artifacts,
            f"test-results-arc-runner-set-u24-{TIMESTAMP}-batch-1",
        )
        make_artifact(
            self.artifacts,
            "test-results-arc-runner-set-u22-20261201-130000-high-speed-batch-1",
        )
        result = run_script(
            self.temp_dir,
            [
                "--platform",
                "arc",
                "--artifact-pattern",
                str(self.artifacts / "test-results-*"),
                "--active-runners",
                '["arc-runner-set-u22"]',
                "--total-batches",
                "1",
                "--status-context-suffix",
                "high-speed",
                "--timestamp",
                "20261201-130000",
            ],
        )
        self.assertEqual(result["returncode"], 0, result["stderr"])
        self.assertIn("| u22 | Batch 1 |", result["summary"])
        self.assertNotIn("| u24 |", result["summary"])


if __name__ == "__main__":
    unittest.main()
