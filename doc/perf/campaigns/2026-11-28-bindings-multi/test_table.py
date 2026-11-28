import contextlib
import io
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import table  # noqa: E402

SIZES = (64, 256, 1024)
METRIC_VALUES = {"throughput": "1000", "bandwidth": "1.5", "latency": "0.5",
                 "latency_p95": "0.6", "latency_p99": "0.7"}


def results(pattern, sizes):
    return [f"RESULT,1,{pattern},tcp,{size},{metric},{value}"
            for size in sizes for metric, value in METRIC_VALUES.items()]


def failure(pattern, size, reason="exit_nonzero:server_shutdown_failed"):
    return f"- {pattern} current tcp {size}B: {reason}"


def skip(pattern, size):
    return f"- {pattern} current tcp {size}B: memory_guard:low"


class TableTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def run_dir(self, lines, meta="exit=0", name="run"):
        path = Path(self.tmp.name) / name
        path.mkdir()
        (path / "run.log").write_text("\n".join(lines) + "\n")
        if meta is not None:
            (path / "meta.txt").write_text(meta + "\n")
        return path

    def expect(self, path, pattern="PUBSUB", sizes=SIZES):
        expected = {table.Cell(pattern, "tcp", size) for size in sizes}
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            actual = table.load_run(path)
        self.assertEqual(expected, actual.keys())
        return actual, err.getvalue()

    def test_go_shape_failed_cell_among_results(self):
        lines = results("PUBSUB", (256, 1024)) + ["## Failures", "", failure("PUBSUB", 64)]
        loaded, _ = self.expect(self.run_dir(lines, "exit=1"))
        failed = loaded[table.Cell("PUBSUB", "tcp", 64)]
        self.assertEqual("exit_nonzero:server_shutdown_failed", failed.failure)
        self.assertEqual({}, failed.values)
        self.assertIsNone(loaded[table.Cell("PUBSUB", "tcp", 256)].failure)

    def test_cpp_shape_all_cells_failed_with_pattern_line(self):
        lines = ["## Failures"] + [failure("PUBSUB", size, "no RESULT: x y") for size in SIZES]
        lines += ["## Failures", "- PUBSUB"]
        loaded, _ = self.expect(self.run_dir(lines, "exit=1"))
        self.assertTrue(all(s.failure for s in loaded.values()))

    def test_alias_pattern_is_normalized(self):
        lines = ["## Failures", "- DEALER_ROUTER current TCP 64B: boom"]
        loaded = table.load_run(self.run_dir(lines, "exit=1"))
        self.assertEqual({table.Cell("DEALER_ROUTER_SENDSEND", "tcp", 64)}, loaded.keys())

    def test_result_in_failed_cell_is_dropped_with_notice(self):
        lines = results("PUBSUB", SIZES) + ["## Failures", failure("PUBSUB", 64)]
        loaded, err = self.expect(self.run_dir(lines, "exit=1"))
        self.assertEqual({}, loaded[table.Cell("PUBSUB", "tcp", 64)].values)
        self.assertIn("runner reported failure", err)

    def test_skip_line_is_not_a_failure(self):
        lines = results("PUBSUB", (256, 1024)) + ["## Skips", skip("PUBSUB", 64)]
        loaded = table.load_run(self.run_dir(lines, "exit=0"))
        self.assertEqual({table.Cell("PUBSUB", "tcp", size) for size in (256, 1024)}, loaded.keys())
        done = subprocess.run([sys.executable, str(HERE / "table.py"), "expect",
                               str(self.run_dir(lines, "exit=0", name="again")),
                               "PUBSUB", "tcp", "64,256,1024"], capture_output=True, text=True)
        self.assertNotEqual(0, done.returncode)
        self.assertIn("missing", done.stderr)

    def test_skip_cell_beside_failures_section(self):
        lines = (results("PUBSUB", (1024,)) + ["## Skips", skip("PUBSUB", 64),
                 "## Failures", failure("PUBSUB", 256)])
        loaded = table.load_run(self.run_dir(lines, "exit=1"))
        self.assertEqual({table.Cell("PUBSUB", "tcp", 256), table.Cell("PUBSUB", "tcp", 1024)},
                         loaded.keys())
        self.assertIsNotNone(loaded[table.Cell("PUBSUB", "tcp", 256)].failure)

    def test_exit_nonzero_without_failure_line(self):
        with self.assertRaises(ValueError):
            table.load_run(self.run_dir(results("PUBSUB", SIZES), "exit=1"))

    def test_pattern_only_line_is_not_a_failure(self):
        with self.assertRaises(ValueError):
            table.load_run(self.run_dir(results("PUBSUB", SIZES) + ["## Failures", "- PUBSUB"], "exit=1"))

    def test_meta_without_exit_line(self):
        lines = results("PUBSUB", SIZES) + ["## Failures", failure("PUBSUB", 64)]
        with self.assertRaises(ValueError):
            table.load_run(self.run_dir(lines, "name=x"))

    def test_exit_75_without_run_log_content(self):
        with self.assertRaises(ValueError):
            table.load_run(self.run_dir([""], "exit=75"))

    def test_duplicate_failure_line(self):
        lines = results("PUBSUB", (256, 1024)) + ["## Failures", failure("PUBSUB", 64), failure("PUBSUB", 64)]
        with self.assertRaises(ValueError):
            table.load_run(self.run_dir(lines, "exit=1"))

    def test_no_meta_file_skips_exit_check(self):
        loaded = table.load_run(self.run_dir(results("PUBSUB", SIZES), None))
        self.assertEqual(len(SIZES), len(loaded))

    def records(self, go_lines):
        c = table.load_run(self.run_dir(results("PUBSUB", SIZES), name="c"))
        go = table.load_run(self.run_dir(go_lines, "exit=1", name="go"))
        records = {"C": {}, "Go": {}}
        for label, loaded in (("C", c), ("Go", go)):
            for cell, sample in loaded.items():
                records[label].setdefault(cell, []).append(sample)
        return records

    def go_lines(self):
        return results("PUBSUB", (256, 1024)) + ["## Failures", failure("PUBSUB", 64)]

    def test_compare_shows_failure_reason(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            table.compare(self.records(self.go_lines()))
        row = next(line for line in out.getvalue().splitlines()
                   if line.startswith("| Go | PUBSUB | tcp | 64 |"))
        self.assertIn("fail:exit_nonzero:server_shutdown_failed", row)
        self.assertIn("| 0/1 |", row)

    def test_repeat_cells_includes_failed_cell(self):
        cells = list(table.repeat_cells(self.records(self.go_lines()), "Go"))
        self.assertEqual([table.Cell("PUBSUB", "tcp", 64)], cells)

    def test_repeat_cells_for_c_adds_only_failed_cell(self):
        c = table.load_run(self.run_dir(self.go_lines(), "exit=1", name="c"))
        records = {"C": {cell: [sample] for cell, sample in c.items()}}
        self.assertEqual([table.Cell("PUBSUB", "tcp", 64)], list(table.repeat_cells(records, "C")))

    def test_expect_cli_reports_failed_cells(self):
        path = self.run_dir(self.go_lines(), "exit=1")
        done = subprocess.run([sys.executable, str(HERE / "table.py"), "expect", str(path),
                               "PUBSUB", "tcp", "64,256,1024"], capture_output=True, text=True)
        self.assertEqual(0, done.returncode, done.stderr)
        self.assertIn("fail PUBSUB tcp 64: exit_nonzero:server_shutdown_failed", done.stderr)


if __name__ == "__main__":
    unittest.main()
