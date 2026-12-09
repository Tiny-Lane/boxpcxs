import tempfile
import unittest
from pathlib import Path

from queue_timing import summarize


def write_snapshot(directory, name, presents, draws, executes, stats_presents):
    path = Path(directory) / name
    path.write_text(
        f"[pc_compat][framewaits] presents={presents} from the first millisecond on "
        f"(the 48th has all that came later): draws and dispatches recorded: {draws}; "
        f"ExecuteCommandLists begun: {executes}\n"
        f"[pc_compat][frame_stats_all] presents={stats_presents} samples=1\n",
        encoding="utf-8",
    )
    return path


class QueueTimingTest(unittest.TestCase):
    def test_single_snapshot_cumulative(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = write_snapshot(tmp, "telemetry.txt", 100, "10 20 30", "1 2", 100)
            result = summarize([path])
        self.assertEqual(result["histogram_frames"], 100)
        self.assertTrue(result["frames_match"])
        self.assertEqual(result["records_per_frame"], 0.6)
        self.assertEqual(result["submits_per_frame"], 0.03)
        self.assertEqual(result["approx_pct_records_from_ms_47"], 0.0)

    def test_interval_delta_and_tail_bin(self):
        draws_tail = "0 " * 47 + "25"
        with tempfile.TemporaryDirectory() as tmp:
            first = write_snapshot(tmp, "a.txt", 100, "10 20 30", "1 2", 100)
            last = write_snapshot(tmp, "b.txt", 200, draws_tail, "5 5", 200)
            result = summarize([first, last])
        self.assertEqual(result["histogram_frames"], 100)
        self.assertTrue(result["frames_match"])
        # Draw delta is negative in early bins for this synthetic pair; totals
        # still come from the last snapshot minus the first per bin.
        self.assertEqual(result["records_per_frame"], round((25 - 60) / 100, 3))
        self.assertEqual(result["submits_per_frame"], 0.07)

    def test_missing_framewaits_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "empty.txt"
            path.write_text("[pc_compat][frame_stats_all] presents=3\n", encoding="utf-8")
            with self.assertRaises(ValueError):
                summarize([path])


if __name__ == "__main__":
    unittest.main()
