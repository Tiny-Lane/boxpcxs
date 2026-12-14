"""Behavior regressions for the standalone BoxPCXS test framework (no game required)."""
from __future__ import annotations

import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

FW_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(FW_ROOT))

from collectors.telemetry_fields import parse_telemetry_text  # noqa: E402
from reports.report import generate_report, summarize_repeats  # noqa: E402
from validators.compare_bmp import compare_run_directory  # noqa: E402
from validators.validate_run import (  # noqa: E402
    compare_with_baseline,
    validate_stage_outputs,
)


def _write_test_bmp(path: Path, width: int, height: int, rgba: tuple[int, int, int, int]) -> None:
    header = bytearray(54)
    header[0:2] = b"BM"
    struct.pack_into("<I", header, 2, 54 + width * height * 4)
    struct.pack_into("<I", header, 10, 54)
    struct.pack_into("<I", header, 14, 40)
    struct.pack_into("<i", header, 18, width)
    struct.pack_into("<i", header, 22, -height)
    struct.pack_into("<H", header, 26, 1)
    struct.pack_into("<H", header, 28, 32)
    struct.pack_into("<I", header, 34, width * height * 4)
    pixel = bytes([rgba[2], rgba[1], rgba[0], rgba[3]])
    path.write_bytes(bytes(header) + pixel * (width * height))


class BoxPcXsTestFrameworkTests(unittest.TestCase):
    def test_structured_result_pass_and_missing_check_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp) / "xbox-warm"
            stage.mkdir()
            _write_test_bmp(stage / "frame.bmp", 4, 4, (10, 20, 30, 255))
            result = {
                "schema_version": 1,
                "scenario": "uma-tex-tiled",
                "target": "xbox",
                "present": True,
                "status": "completed",
                "frames": 60,
                "presents": 60,
                "checks": {
                    "ray_errors": 0,
                    "reflection_errors": 0,
                    "dynamic_errors": 0,
                    "pattern_errors": 0,
                    "alias_errors": 0,
                    "indirect_errors": 0,
                    "non_sky_pixels": 12000,
                },
                "artifacts": {"final_frame": "frame.bmp"},
            }
            (stage / "result.json").write_text(json.dumps(result), encoding="utf-8")
            expected_checks = {"pattern_errors": 0}
            ok = validate_stage_outputs(stage, "xbox-warm", 0, expected_frames=60,
                                        require_present=True, expected_checks=expected_checks)
            self.assertTrue(ok["passed"])
            self.assertEqual(ok["result_source"], "structured_json")

            # Zero exit code without required present count must fail.
            result["presents"] = 1
            (stage / "result.json").write_text(json.dumps(result), encoding="utf-8")
            bad = validate_stage_outputs(stage, "xbox-warm", 0, expected_frames=60,
                                         require_present=True, expected_checks=expected_checks)
            self.assertFalse(bad["passed"])
            self.assertNotEqual(bad["verdict"], 0)

            result["presents"] = 10
            (stage / "result.json").write_text(json.dumps(result), encoding="utf-8")
            self.assertTrue(validate_stage_outputs(
                stage, "xbox-warm", 0, expected_frames=60, require_present=True, min_presents=10
            )["passed"])
            result["presents"] = 9
            (stage / "result.json").write_text(json.dumps(result), encoding="utf-8")
            self.assertFalse(validate_stage_outputs(
                stage, "xbox-warm", 0, expected_frames=60, require_present=True, min_presents=10
            )["passed"])

            # GPU validation error must fail even when process exited 0.
            result["presents"] = 60
            result["checks"]["pattern_errors"] = 12
            (stage / "result.json").write_text(json.dumps(result), encoding="utf-8")
            bad_gpu = validate_stage_outputs(stage, "xbox-warm", 0, expected_frames=60,
                                             require_present=True, expected_checks=expected_checks)
            self.assertFalse(bad_gpu["passed"])
            result["checks"]["pattern_errors"] = 0
            result["dispatches"] = 4
            result["checks"]["descriptor_errors"] = 0
            result["checks"]["alias_errors"] = 0
            result["checks"]["indirect_errors"] = 0
            (stage / "result.json").write_text(json.dumps(result), encoding="utf-8")
            options = dict(expected_frames=60, require_present=True, expected_scenario="uma-tex-tiled",
                           expected_dispatches=4, expected_checks={
                               "pattern_errors": 0,
                               "descriptor_errors": 0,
                               "alias_errors": 0,
                               "indirect_errors": 0,
                           })
            self.assertTrue(validate_stage_outputs(stage, "xbox-warm", 0, **options)["passed"])
            for key, wrong in (("scenario", "standard"), ("dispatches", 8)):
                original = result[key]
                result[key] = wrong
                (stage / "result.json").write_text(json.dumps(result), encoding="utf-8")
                self.assertFalse(validate_stage_outputs(stage, "xbox-warm", 0, **options)["passed"])
                result[key] = original
            for key in ("descriptor_errors", "alias_errors", "indirect_errors"):
                result["checks"][key] = 1
                (stage / "result.json").write_text(json.dumps(result), encoding="utf-8")
                self.assertFalse(validate_stage_outputs(stage, "xbox-warm", 0, **options)["passed"])
                result["checks"][key] = 0
            del result["checks"]["alias_errors"]
            (stage / "result.json").write_text(json.dumps(result), encoding="utf-8")
            self.assertFalse(validate_stage_outputs(stage, "xbox-warm", 0, **options)["passed"])
            (stage / "result.json").unlink()
            self.assertFalse(validate_stage_outputs(stage, "xbox-warm", 0, **options)["passed"])

    def test_missing_validation_and_nonzero_exit_report(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            run_dir = Path(tmp) / "run"
            stage = run_dir / "xbox-cold"
            stage.mkdir(parents=True)
            (run_dir / "scenario.txt").write_text(
                "profile=Performance mode=uma-tex-tiled present=True frames=60 dispatches=4 console=XSS\n",
                encoding="ascii",
            )
            (stage / "process-result.json").write_text(
                json.dumps({"launcher_pid": 1, "target_pid": 2, "elapsed_ms": 90000.0, "exit_code": 124, "native_exit_code": -1, "timed_out": True}),
                encoding="utf-8",
            )
            val = validate_stage_outputs(stage, "xbox-cold", 124, expected_frames=60)
            self.assertFalse(val["passed"])
            self.assertEqual(val["verdict"], 124)
            (stage / "validation.json").write_text(json.dumps(val), encoding="utf-8")
            (stage / "verdict.txt").write_text("124\n", encoding="ascii")
            # Archived Active runs used hyphenated names. Preserve their memory and snapshot evidence.
            (stage / "process-memory.jsonl").write_text(
                json.dumps({"pid": 1, "private_bytes": 9000}) + "\n"
                + json.dumps({"pid": 2, "private_bytes": 2000, "working_set_bytes": 1800,
                              "virtual_bytes": 2700, "cpu_ms": 5.5}) + "\n",
                encoding="utf-8",
            )
            (stage / "telemetry-timeline.jsonl").write_text(
                json.dumps({"elapsed_ms": 42, "source": "telemetry.txt",
                            "text": "[pc_compat][frame_stats_all] presents=3"}) + "\n",
                encoding="utf-8",
            )

            rep = generate_report(run_dir)
            archived = rep["runs"]["xbox-cold"]
            self.assertEqual(archived["status"], "fail")
            self.assertEqual(archived["verdict"], 124)
            self.assertEqual(archived["memory"]["samples"], 1)
            self.assertEqual(archived["memory"]["peak_private_bytes"], 2000)
            self.assertEqual(archived["telemetry_snapshots"], 1)
            self.assertTrue((run_dir / "report.md").is_file())

    def test_report_renders_arbitrary_structured_fields(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            run_dir = Path(tmp) / "run"
            stage = run_dir / "xbox-warm"
            stage.mkdir(parents=True)
            (stage / "process-result.json").write_text(
                json.dumps({"exit_code": 0, "target_pid": 42}), encoding="utf-8"
            )
            (stage / "result.json").write_text(
                json.dumps({
                    "schema_version": 1,
                    "status": "completed",
                    "scenario": "generic",
                    "frames": 30,
                    "checks": {"alias_errors": 0, "indirect_errors": 0},
                    "workload": {"dispatches": 12, "queue_handoffs": 3},
                    "timing": {"median_ms": 4.5, "queue_handoff_avg_ms": 0.2},
                }),
                encoding="utf-8",
            )

            report = generate_report(run_dir)

            self.assertEqual(report["scenario"]["workload"]["queue_handoffs"], 3)
            self.assertEqual(set(report["runs"]), {"pc", "xbox-cold", "xbox-warm"})
            markdown = (run_dir / "report.md").read_text(encoding="utf-8")
            self.assertIn("| alias_errors | 0 |", markdown)
            self.assertIn("| queue_handoffs | 3 |", markdown)
            self.assertIn("| queue_handoff_avg_ms | 0.2 |", markdown)

    def test_bmp_comparison_exact_and_diff(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for sub in ("pc", "xbox-cold", "xbox-warm"):
                (root / sub).mkdir()
            _write_test_bmp(root / "pc" / "frame.bmp", 4, 2, (100, 120, 140, 255))
            _write_test_bmp(root / "xbox-cold" / "frame.bmp", 4, 2, (100, 120, 140, 255))
            _write_test_bmp(root / "xbox-warm" / "frame.bmp", 4, 2, (112, 120, 140, 255))
            res = compare_run_directory(root)
            self.assertEqual(res["xbox-cold"]["different_pixels"], 0)
            self.assertEqual(res["xbox-warm"]["different_pixels"], 8)
            self.assertEqual(res["xbox-warm"]["pixels_gt10"], 8)
            self.assertEqual(res["cold_vs_warm"]["max_channel_error"], 12)

    def test_telemetry_nested_groups_and_baseline_compare(self) -> None:
        raw = (
            "[pc_compat][phase_profile] closes=2048 computeDispatches=65504 compute=298.26ms\n"
            "[pc_compat][compute_subphase] udResolve=4.29ms tblUma=21.70ms nativeRec=33.16ms\n"
            "calls=0 upSync=0(0.00MB) defSync=2047(8.02MB) tbl(scans=67551 bufSrvs=135102) bindless(scans=0 bufSrvs=0) tableOpt(memo=67550 dedup=0 spans=0)\n"
        )
        parsed = parse_telemetry_text(raw, flat=True)
        self.assertEqual(parsed["uma_buffer_refresh"]["upSync"], "0(0.00MB)")
        self.assertEqual(parsed["uma_buffer_refresh"]["defSync"], "2047(8.02MB)")
        self.assertEqual(parsed["uma_buffer_refresh"]["tbl.scans"], 67551)
        self.assertEqual(parsed["uma_buffer_refresh"]["bindless.scans"], 0)
        self.assertEqual(parsed["uma_buffer_refresh"]["tableOpt.memo"], 67550)

        effective_config = {
            "profile": "Performance",
            "mode": "standard",
            "api_probe": "none",
            "frames": 2200,
            "dispatches": 32,
            "present": "False",
            "console": "XSS",
            "uma_initial_common": "False",
            "reflection_disabled": "False",
            "streaming": "False",
            "display_probe": "False",
            "trace": "False",
            "debug": "False",
            "memory_audit_disabled": "False",
            "capture_every": 0,
            "workload": {"draw_calls": 120, "queue_handoffs": 2},
        }
        base = {
            "scenario": dict(effective_config),
            "runs": {"xbox-warm": {"checks": {"RESULT": {"median_ms": 2.2, "record_avg_ms": 0.25}, "PHASE": {"compute_avg_ms": 0.16}}, "telemetry": parsed}},
        }
        cur_same = {
            "scenario": dict(effective_config),
            "runs": {"xbox-warm": {"checks": {"RESULT": {"median_ms": 1.65, "record_avg_ms": 0.12}, "PHASE": {"compute_avg_ms": 0.08}}, "telemetry": parsed}},
        }
        cmp_ok = compare_with_baseline(cur_same, base)
        self.assertTrue(cmp_ok["comparable"])
        self.assertAlmostEqual(cmp_ok["metrics"]["median_ms"]["pct"], -25.0, places=2)

        cur_mismatch = {
            "scenario": {
                **effective_config,
                "profile": "Diagnostic",
                "present": "True",
                "dispatches": 64,
                "console": "XSX",
                "workload": {**effective_config["workload"], "queue_handoffs": 3},
            },
            "runs": cur_same["runs"],
        }
        cmp_bad = compare_with_baseline(cur_mismatch, base)
        self.assertFalse(cmp_bad["comparable"])
        for key in ("profile", "present", "dispatches", "console", "workload"):
            self.assertTrue(any(key in mismatch for mismatch in cmp_bad["mismatches"]), key)

        cur_unknown = {"scenario": dict(effective_config), "runs": cur_same["runs"]}
        del cur_unknown["scenario"]["api_probe"]
        cmp_unknown = compare_with_baseline(cur_unknown, base)
        self.assertFalse(cmp_unknown["comparable"])
        self.assertIn("api_probe", cmp_unknown["unknown"])

    def test_manifest_environment_mapping(self) -> None:
        powershell = shutil.which("pwsh")
        if powershell is None:
            self.skipTest("PowerShell 7 is unavailable")
        script = FW_ROOT / "tests" / "test_manifest_env.ps1"
        subprocess.run(
            [powershell, "-NoProfile", "-File", str(script)],
            cwd=FW_ROOT,
            check=True,
            capture_output=True,
            text=True,
        )

    def test_run_script_dispatches_passive_title_with_env_mapping(self) -> None:
        powershell = shutil.which("pwsh")
        if powershell is None:
            self.skipTest("PowerShell 7 is unavailable")
        with tempfile.TemporaryDirectory(dir=FW_ROOT) as tmp:
            root = Path(tmp)
            output_dir = root / "results"
            manifest = {
                "schema_version": 1,
                "name": "passive dispatch test",
                "kind": "passive_title",
                "env_map": {"mode": "BOXPCXS_TEST_MODE"},
                "passive": {
                    "launch_command": [
                        sys.executable,
                        "-c",
                        "import os; from pathlib import Path; "
                        "assert os.environ.get('BOXPCXS_TEST_MODE') == 'probe'; "
                        "assert 'PC_COMPAT_GAMEINPUT_VIRTUAL_ONLY' not in os.environ; "
                        "assert os.environ.get('PC_COMPAT_GAMEINPUT_DISABLE') == '1'; "
                        "mailbox = Path(os.environ['PC_COMPAT_GAMEINPUT_LIVE_FILE']); "
                        "assert mailbox == Path(os.environ['BOXPCXS_RUNNER_TELEMETRY_FILE']).with_name('live_input.txt'); "
                        "assert mailbox.read_text(encoding='utf-8') == 'SEQ 1\\nCLEAR\\n'; "
                        "mode = int(os.environ['PC_COMPAT_D3D12_PHASE_PROFILE']); "
                        "Path(os.environ['BOXPCXS_RUNNER_TELEMETRY_FILE']).write_text("
                        "f'[pc_compat][telemetry_meta] pid={os.getpid()} phase_profile_enabled={mode}\\n', encoding='utf-8')",
                    ],
                    "duration_seconds": 1,
                },
                "defaults": {"mode": "probe", "out_root": str(output_dir),
                             "env": {"PC_COMPAT_D3D12_PHASE_PROFILE": "0"}},
                "validation": {},
            }
            manifest_path = root / "manifest.json"
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            env = os.environ.copy()
            env.pop("PC_COMPAT_GAMEINPUT_VIRTUAL_ONLY", None)
            env["PC_COMPAT_GAMEINPUT_DISABLE"] = "1"
            completed = subprocess.run(
                [powershell, "-NoProfile", "-File", str(FW_ROOT / "run.ps1"),
                 "-Manifest", str(manifest_path), "-PhaseProfile"],
                cwd=FW_ROOT,
                env=env,
                check=False,
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
            reports = list(output_dir.rglob("playtest_report.json"))
            self.assertEqual(len(reports), 1)
            report = json.loads(reports[0].read_text(encoding="utf-8"))
            self.assertEqual(report["meta"]["phase_profile_enabled"], 1)
            self.assertEqual(report["meta"]["exit_status"], "exited_ok")
            self.assertGreater(report["meta"]["telemetry_pid"], 0)
            self.assertIn("Stage timing: enabled", completed.stdout)

    def test_repeat_summary(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            dirs = []
            for idx, med in enumerate((2.10, 2.00, 2.30), start=1):
                d = root / f"r{idx}"
                d.mkdir()
                run = {"verdict": 0, "checks": {"RESULT": {"median_ms": med, "record_avg_ms": 0.2}}}
                if idx == 3:
                    run["structured_result"] = {"timing": {"median_ms": 2.20, "record_avg_ms": None}}
                (d / "report.json").write_text(
                    json.dumps({"runs": {"xbox-warm": run}}),
                    encoding="utf-8",
                )
                dirs.append(d)
            summary = summarize_repeats(dirs, root / "out")
            self.assertAlmostEqual(summary["aggregate"]["median_ms"]["median"], 2.10, places=4)
            self.assertAlmostEqual(summary["aggregate"]["median_ms"]["spread"], 0.20, places=4)
            self.assertEqual(summary["runs"][2]["record_avg_ms"], 0.2)


if __name__ == "__main__":
    unittest.main()
