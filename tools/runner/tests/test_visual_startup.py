"""Read-only command-line checks for the isolated visual runtime; no title assets."""
from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


RUNNER = Path(__file__).resolve().parent.parent / "run.ps1"
PWSH = shutil.which("pwsh")
REQUIRED = (
    "GameInput.dll", "d3d12_xs.dll", "xmem.dll", "AcpHal.dll", "xapu.dll",
    "chad.dll", "XCRDAPI.dll", "xg_xs.dll", "xgameruntime.dll",
)


@unittest.skipUnless(os.name == "nt" and PWSH, "Windows PowerShell 7 required")
class VisualStartupTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.bin = self.root / "BoxPCXS-Visual-Startup-20261213-010203-abcdef01"
        self.bin.mkdir()

    def _fill(self, *files):
        for file in files:
            (self.bin / file).write_bytes(b"non-executable test data")

    def _run(self, *args):
        env = os.environ.copy()
        env["PC_COMPAT_D3D12_TRANSLATED_SHADER_PACK"] = str(self.root / "unused.bin")
        env["PC_COMPAT_D3D12_MENU_PREWARM"] = "1"
        return subprocess.run(
            [PWSH, "-NoProfile", "-File", str(RUNNER), "-VisualStartup", *args],
            env=env, cwd=self.root, encoding="utf-8", errors="replace", capture_output=True, timeout=15, check=False,
        )

    def _check(self, *args):
        return self._run("-Action", "launch", "-DryRun", "-RuntimeBin", str(self.bin), *args)

    def test_two_components_report_the_other_seven_as_missing(self):
        self._fill("d3d12_xs.dll", "xmem.dll")
        result = self._check()
        self.assertEqual(result.returncode, 2, result.stderr)
        report = json.loads(result.stdout)
        self.assertEqual(report["required_runtime"], list(REQUIRED))
        self.assertEqual(report["missing_runtime"], [n for n in REQUIRED if n not in REQUIRED[1:3]])
        self.assertFalse(report["runtime_files_present"])
        self.assertFalse(report["launch_supported"])
        self.assertFalse(report["launched"])

    def test_all_names_present_is_not_a_launch_or_pack_lookup(self):
        self._fill(*REQUIRED)
        result = self._run("-Action", "play", "-DryRun", "-RuntimeBin", str(self.bin))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('{"mode":"visual-startup-runtime-check"', result.stdout)
        report = json.loads(result.stdout)
        self.assertEqual(report["missing_runtime"], [])
        self.assertTrue(report["runtime_files_present"])
        self.assertFalse(report["launch_supported"])
        self.assertFalse(report["launched"])
        self.assertEqual({p.name for p in self.root.iterdir()}, {self.bin.name})
        self.assertEqual({p.name for p in self.bin.iterdir()}, set(REQUIRED))

    def test_live_launch_is_refused_even_if_the_files_are_present(self):
        self._fill(*REQUIRED)
        result = self._run("-Action", "launch", "-RuntimeBin", str(self.bin))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("requires an explicit -VisualModule", result.stderr)

    def test_dry_run_never_opens_explicit_module(self):
        self._fill(*REQUIRED)
        missing_module = self.root / "missing" / "boxpcxs-owned-startup-smoke.dll"
        result = self._check("-VisualModule", str(missing_module))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(json.loads(result.stdout)["launched"])
        self.assertFalse(missing_module.parent.exists())

    def test_live_unknown_module_refuses_before_creating_session(self):
        self._fill(*REQUIRED)
        unknown = self.root / "unreviewed.dll"
        unknown.write_bytes(b"non-executable test data")
        result = self._run("-Action", "launch", "-RuntimeBin", str(self.bin), "-VisualModule", str(unknown))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("reviewed project-owned boxpcxs-owned-startup-smoke.dll", result.stderr)
        self.assertEqual({p.name for p in self.root.iterdir()}, {self.bin.name, unknown.name})

    def test_live_expected_basename_without_trusted_seal_does_not_launch(self):
        self._fill(*REQUIRED)
        unknown = self.root / "boxpcxs-owned-startup-smoke.dll"
        unknown.write_bytes(b"not the reviewed binary")
        seal = self.root / "RECEIPTS_SHA256.txt"
        seal.write_text("not the reviewed receipt", encoding="utf-8")
        result = self._run("-Action", "launch", "-RuntimeBin", str(self.bin), "-VisualModule", str(unknown))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("module build seal", result.stderr)
        self.assertEqual({p.name for p in self.root.iterdir()}, {self.bin.name, unknown.name, seal.name})

    def test_legacy_option_is_rejected_before_checks(self):
        for args, marker in [
            (("-Translate",), "Translate"),
            (("-MenuPrewarm", "1"), "MenuPrewarm"),
            (("-Preset", "legacy"), "Preset"),
        ]:
            with self.subTest(args=args):
                result = self._check(*args)
                self.assertNotEqual(result.returncode, 0)
                if marker == "Preset":
                    self.assertIn("incompatible", result.stderr)
                self.assertIn(marker, result.stderr)

    def test_wrong_action_and_manifest_are_both_refused(self):
        result = self._run("-Action", "precompile", "-DryRun", "-RuntimeBin", str(self.bin))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("precompile", result.stderr.lower())
        result = self._check("-Manifest", str(self.root / "unopened-fixture.json"))
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "")

    def test_requires_explicit_private_path_and_regular_files(self):
        missing_path = self._run("-Action", "launch", "-DryRun")
        self.assertNotEqual(missing_path.returncode, 0)
        self.assertIn("explicit absolute Windows -RuntimeBin", missing_path.stderr)
        shared = self._run("-Action", "launch", "-DryRun", "-RuntimeBin", str(self.root))
        self.assertNotEqual(shared.returncode, 0)
        self.assertIn("canonical private BoxPCXS-Visual-Startup-", shared.stderr)
        (self.bin / "xmem.dll").mkdir()
        invalid_file = self._check()
        self.assertNotEqual(invalid_file.returncode, 0)
        self.assertIn("ordinary runtime file", invalid_file.stderr)


class PassiveChildEnvironmentTests(unittest.TestCase):
    def test_retired_inputs_are_removed_after_child_environment_overlays(self):
        from passive.playtest import _strip_legacy_pack_child_env

        inherited = {
            "pC_Compat_D3D12_Translated_Shader_Pack": "old-path",
            "PC_COMPAT_D3D12_PSO_CACHE_DIR": "pcpl",
            "PC_COMPAT_XCRDAPI_BCPACK_CACHE_DIR": "bcpack",
        }
        child = dict(inherited)
        child.update({
            "pc_compat_shader_transcoder": "do-not-use",
            "PC_COMPAT_D3D12_HOST_PREWARM_PSOLIB": "1",
            "PC_COMPAT_D3D12_SHADER_CACHE_DIR": "internal-dxbc",
            "PC_COMPAT_D3D12_MENU_PREWARM": "0",
        })
        _strip_legacy_pack_child_env(child)
        self.assertIn("pC_Compat_D3D12_Translated_Shader_Pack", inherited)
        self.assertEqual(child, {
            "PC_COMPAT_D3D12_PSO_CACHE_DIR": "pcpl",
            "PC_COMPAT_XCRDAPI_BCPACK_CACHE_DIR": "bcpack",
            "PC_COMPAT_D3D12_SHADER_CACHE_DIR": "internal-dxbc",
            "PC_COMPAT_D3D12_MENU_PREWARM": "0",
        })


if __name__ == "__main__":
    unittest.main()
