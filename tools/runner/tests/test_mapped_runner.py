"""Regression tests for generic mapped_title launch & run.ps1 action dispatch."""

from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch


RUNNER_ROOT = Path(__file__).resolve().parent.parent
PWSH = shutil.which("pwsh") or "pwsh"


class MappedRunnerTests(unittest.TestCase):
    def _run(self, manifest: Path, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [PWSH, "-NoProfile", "-File", str(RUNNER_ROOT / "run.ps1"),
             "-Manifest", str(manifest), *args],
            capture_output=True, encoding="utf-8", errors="replace", timeout=30, check=False,
        )

    def _create_sample_mapped_workspace(self, tmp: Path) -> Path:
        game_dir = tmp / "game"
        bin_dir = tmp / "boxpcxs_bin"
        cfg_dir = tmp / "title_runner"
        (cfg_dir / "cache").mkdir(parents=True)
        (cfg_dir / "cache" / "preset-pso").mkdir(parents=True)
        (cfg_dir / "config").mkdir(parents=True)
        (cfg_dir / "build").mkdir(parents=True)
        game_dir.mkdir(parents=True)
        bin_dir.mkdir(parents=True)

        (cfg_dir / "config" / "pc_compat_settings.ini").write_text(
            "ConsoleProfile=XSS\nUpscalerMode=Off\n", encoding="utf-8"
        )
        # LockUpscalerOff checks that the FSR shim DLLs exist in runtime bin.
        (bin_dir / "amd_fidelityfx_loader_xbox.dll").write_bytes(b"shim")
        (bin_dir / "amd_fidelityfx_upscaler_xbox.dll").write_bytes(b"shim")

        manifest = {
            "schema_version": 1,
            "name": "Sample Mapped Title",
            "kind": "mapped_title",
            "runtime": {"default_runtime_bin": str(bin_dir)},
            "defaults": {"out_root": str(cfg_dir / "build")},
            "mapped": {
                "game_root": str(game_dir),
                "layout_glob": "layout_*_xs.xml",
                "target_exe": "sample_title.exe",
                "archive_extensions": [".pak"],
                "extra_entries": ["appxmanifest.xml"],
                "subst_drive": "G:",
                "package_id": "SAMPLE_PKG",
                "config_ini": "config/pc_compat_settings.ini",
                "default_pso_cache_dir": "cache",
                "work_dir": "work",
                "work_override_root": "build",
                "report_dir": "build",
                "play_sessions_dir": "build/play_sessions",
                "session_prefix": "sample",
                "presets": {
                    "locked_off": {
                        "require_console_profile": "XSS",
                        "require_upscaler_mode": "Off",
                        "lock_upscaler_off": True,
                        "pso_cache_dir": "cache/preset-pso",
                    }
                },
            },
            "passive": {
                "window_title": "SampleWindow",
                "window_class": "SampleClass",
                "duration_seconds": 30,
                "default_console_profile": "XSS",
                "default_upscaler_mode": "Off",
            },
        }
        manifest_path = cfg_dir / "runner-manifest.json"
        manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
        return manifest_path

    @unittest.skipUnless(os.name == "nt", "Windows mapped runner")
    def test_mapped_exit_preserves_shared_evidence(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            path = self._create_sample_mapped_workspace(tmp)
            build = path.parent / "build"
            telemetry = build / "shared" / "current.txt"
            gbuf = tmp / "gbuffer"
            evidence = [build / "previous.sync.bin", build / "capture" / "frame.sync.bin",
                        telemetry.parent / "another.sync.bin", gbuf / "private.sync.bin",
                        *(build / f"run_{i}" / "notes.txt" for i in range(4))]
            for file in evidence:
                file.parent.mkdir(parents=True, exist_ok=True)
                file.write_bytes(b"prior")
            cfg = json.loads(path.read_text(encoding="utf-8"))
            cfg["mapped"]["subst_drive"] = next(
                d + ":" for d in "ZYXWVUTSRQPONMLKJIHGFED" if not os.path.exists(d + ":/"))
            cfg["defaults"]["env"] = {"PC_COMPAT_D3D12_TRANSLATED_SHADER_PACK": "manifest-pack"}
            cfg["mapped"]["presets"]["capture"] = {"pso_cache_dir": "cache/preset-pso", "env": {
                "PC_COMPAT_D3D12_SYNC_DIAG": "1",
                "PC_COMPAT_D3D12_CAPTURE_GBUFFER_DIR": str(gbuf),
                "PC_COMPAT_D3D12_TRANSLATED_SHADER_PACK": "preset-pack",
                "PC_COMPAT_SHADER_TRANSCODER": "preset-transcoder",
                "PC_COMPAT_D3D12_HOST_PREWARM_PSOLIB": "1",
            }}
            path.write_text(json.dumps(cfg), encoding="utf-8")
            (tmp / "game" / "layout_test_xs.xml").write_text(
                '<Package><Chunk><FileGroup DestinationPath="." Include="appxmanifest.xml"/>'
                '</Chunk></Package>', encoding="utf-8")
            (tmp / "game" / "appxmanifest.xml").touch()
            (tmp / "diag.ps1").write_text(
                "if ($env:PC_COMPAT_D3D12_SYNC_DIAG -ne '1') { exit 2 }\n"
                "if ((Test-Path Env:PC_COMPAT_D3D12_TRANSLATED_SHADER_PACK) -or "
                "(Test-Path Env:PC_COMPAT_SHADER_TRANSCODER) -or "
                "(Test-Path Env:PC_COMPAT_D3D12_HOST_PREWARM_PSOLIB)) { exit 3 }\n"
                "if ($env:PC_COMPAT_D3D12_PSO_CACHE_DIR -cne $env:SAMPLE_PSO -or "
                "$env:PC_COMPAT_D3D12_SHADER_CACHE_DIR -cne $env:SAMPLE_NATIVE_CACHE) { exit 4 }\n"
                "[IO.File]::WriteAllText($env:PC_COMPAT_TELEMETRY_FILE + '.sync.bin', 'current')\n"
                "exit 0\n", encoding="utf-8")
            # Use only a process-local PSDrive and a synthetic diagnostic. No target executable.
            env = {k: v for k, v in os.environ.items() if not k.upper().startswith("PC_COMPAT_")}
            env.update(LAUNCH=str(RUNNER_ROOT / "mapped" / "launch_mapped.ps1"),
                       SAMPLE=str(path), TELEMETRY=str(telemetry),
                       SAMPLE_PSO=str(path.parent / "cache" / "preset-pso"),
                       SAMPLE_NATIVE_CACHE=str(tmp / "native-shader-cache"),
                       PC_COMPAT_D3D12_SHADER_CACHE_DIR=str(tmp / "native-shader-cache"),
                       PC_COMPAT_D3D12_TRANSLATED_SHADER_PACK="parent-pack")
            proc = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-Command", r"""
                function Get-Process {}
                function subst.exe {
                    $global:LASTEXITCODE = 0
                    if ($args.Count -eq 2 -and $args[1] -ne '/D') {
                        New-PSDrive -Name $args[0].TrimEnd(':') -PSProvider FileSystem -Root $args[1] -Scope Global | Out-Null
                    }
                }
                & $env:LAUNCH -Manifest $env:SAMPLE -DiagnosticRunner ./diag.ps1 -Preset capture -TelemetryPath $env:TELEMETRY
                $code = $LASTEXITCODE
                if ($env:PC_COMPAT_D3D12_TRANSLATED_SHADER_PACK -cne 'parent-pack' -or
                    (Test-Path Env:PC_COMPAT_SHADER_TRANSCODER)) { exit 5 }
                exit $code
            """], env=env, cwd=tmp, capture_output=True, encoding="utf-8", errors="replace", timeout=30)
            self.assertEqual(proc.returncode, 0, msg=proc.stderr + proc.stdout)
            self.assertFalse((path.parent / "work/mapped_root/amd_fidelityfx_loader_xbox.dll").exists())
            expected = dict.fromkeys(evidence, b"prior")
            expected[Path(str(telemetry) + ".sync.bin")] = b"current"
            self.assertEqual([f.relative_to(tmp) for f, data in expected.items()
                              if not f.is_file() or f.read_bytes() != data], [])

    @unittest.skipUnless(os.name == "nt", "Windows subst format")
    def test_automatic_drive_reuses_only_the_matching_stage(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = self._create_sample_mapped_workspace(Path(td))
            cfg = json.loads(path.read_text(encoding="utf-8"))
            del cfg["mapped"]["subst_drive"]
            cfg["mapped"]["playable_timeout_ms"] = 2147483647
            path.write_text(json.dumps(cfg), encoding="utf-8")
            env = {k: v for k, v in os.environ.items() if not k.upper().startswith("PC_COMPAT_")}
            env.update(SAMPLE=str(path), RUN=str(RUNNER_ROOT / "run.ps1"),
                       STAGE=str(path.parent / "work" / "mapped_root"))
            # A dry run may query subst but must never modify mappings.
            proc = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-Command", r"""
                function subst.exe {
                    if ($args.Count) { throw 'unexpected subst mutation' }
                    $global:LASTEXITCODE = 0
                    "G:\: => $env:STAGE.other"
                    "Z:\: => $env:STAGE"
                }
                & $env:RUN -Manifest $env:SAMPLE -Action play -DryRun
            """], env=env, capture_output=True, encoding="utf-8", errors="replace", timeout=30)
            self.assertEqual(proc.returncode, 0, msg=proc.stderr + proc.stdout)
            plan = json.loads(proc.stdout)
            self.assertEqual(plan["subst_drive"], "Z:")
            self.assertEqual(plan["timeout_ms"], 2147483647)

    def test_launch_mapped_dry_run_and_play_action(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            manifest_path = self._create_sample_mapped_workspace(Path(td))

            proc = self._run(manifest_path, "-Action", "play", "-DryRun")
            self.assertEqual(proc.returncode, 0, msg=proc.stderr + proc.stdout)
            plan = json.loads(proc.stdout)
            self.assertTrue(plan["playable"])
            self.assertTrue(plan["no_debugger"])
            self.assertTrue(plan["no_debug_layer"])
            self.assertTrue(plan["no_trace"])
            self.assertEqual(plan["timeout_ms"], 600000)
            self.assertEqual(plan["package_id"], "SAMPLE_PKG")
            self.assertNotIn("shader_pack", plan)

            untimed = self._run(manifest_path, "-Action", "play", "-TimeoutSeconds", "0", "-DryRun")
            self.assertEqual(untimed.returncode, 0, msg=untimed.stderr + untimed.stdout)
            self.assertEqual(json.loads(untimed.stdout)["timeout_ms"], 0)

            # A normal preset still enforces profile/upscaler and selects its native PSO cache.
            preset_ok = self._run(
                manifest_path, "-Action", "launch", "-ConsoleProfile", "XSS",
                "-UpscalerMode", "Off", "-Preset", "locked_off", "-NativeHost", "-DryRun",
            )
            self.assertEqual(preset_ok.returncode, 0, msg=preset_ok.stderr + preset_ok.stdout)
            preset_plan = json.loads(preset_ok.stdout)
            self.assertTrue(preset_plan["lock_upscaler_off"])
            self.assertTrue(preset_plan["native_host"])
            self.assertNotIn("shader_pack", preset_plan)
            self.assertEqual(
                Path(preset_plan["pso_cache_dir"]).resolve(),
                (manifest_path.parent / "cache" / "preset-pso").resolve(),
            )

            preset_bad = self._run(
                manifest_path, "-Action", "launch", "-ConsoleProfile", "XSX",
                "-UpscalerMode", "Off", "-Preset", "locked_off", "-DryRun",
            )
            self.assertNotEqual(preset_bad.returncode, 0)
            self.assertIn("requires -ConsoleProfile XSS", preset_bad.stderr)

    def test_legacy_pack_preset_refuses_without_resolving_pack_and_cleanup_still_plans(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            manifest_path = self._create_sample_mapped_workspace(Path(td))
            cfg = json.loads(manifest_path.read_text(encoding="utf-8"))
            cfg["mapped"]["presets"]["legacy"] = {
                "shader_pack": "cache/absent.bin",
                "pack_abi_check": {"magic": "retired"},
            }
            manifest_path.write_text(json.dumps(cfg), encoding="utf-8")

            result = self._run(manifest_path, "-Action", "launch", "-Preset", "legacy", "-DryRun")
            self.assertNotEqual(result.returncode, 0, msg=result.stderr + result.stdout)
            self.assertIn("requires an unsupported offline shader input", result.stderr)
            self.assertNotIn("absent.bin", result.stderr)

            cleanup = subprocess.run(
                [PWSH, "-NoProfile", "-File", str(RUNNER_ROOT / "mapped" / "launch_mapped.ps1"),
                 "-Manifest", str(manifest_path), "-Preset", "legacy", "-CleanupOnly", "-DryRun"],
                capture_output=True, encoding="utf-8", errors="replace", timeout=30, check=False,
            )
            self.assertEqual(cleanup.returncode, 0, msg=cleanup.stderr + cleanup.stdout)
            plan = json.loads(cleanup.stdout)
            self.assertTrue(plan["cleanup_only"])
            self.assertNotIn("shader_pack", plan)
            self.assertFalse((manifest_path.parent / "work").exists())

    def test_mapped_title_passive_dry_run_builds_mapped_command(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            manifest_path = self._create_sample_mapped_workspace(Path(td))
            proc = self._run(
                manifest_path, "-Action", "test", "-NativeHost", "-DebugLayer", "-Duration", "945", "-DryRun",
            )
            self.assertEqual(proc.returncode, 0, msg=proc.stderr + proc.stdout)
            self.assertIn("launch_mapped.ps1", proc.stdout)
            self.assertIn("-NativeHost", proc.stdout)
            self.assertIn("-EnableD3D12Debug", proc.stdout)
            self.assertIn("-TimeoutMs 945000", proc.stdout)
            self.assertEqual(list((manifest_path.parent / "build").iterdir()), [])

    def test_crash_debugger_trace_and_debug_layer_have_independent_switches(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            manifest_path = self._create_sample_mapped_workspace(Path(td))
            for args, expected in (
                (("-EnableDebug",), (False, True, True, False)),
                (("-EnableTrace",), (True, True, False, False)),
                (("-EnableD3D12Debug",), (True, False, True, False)),
                (("-EnableDebugger", "-EnableWin32DebugHeap"), (False, True, True, True)),
            ):
                with self.subTest(args=args):
                    proc = self._run(manifest_path, "-Action", "play", "-DryRun", *args)
                    self.assertEqual(proc.returncode, 0, msg=proc.stderr + proc.stdout)
                    plan = json.loads(proc.stdout)
                    self.assertEqual(tuple(plan[key] for key in (
                        "no_debugger", "no_debug_layer", "no_trace", "win32_debug_heap",
                    )), expected)

            with patch.dict(os.environ, {"PC_COMPAT_TRACE": "1", "PC_COMPAT_D3D12_DEBUG": "1"}):
                proc = self._run(manifest_path, "-Action", "play", "-NoTrace", "-DryRun")
            self.assertEqual(proc.returncode, 0, msg=proc.stderr + proc.stdout)
            plan = json.loads(proc.stdout)
            self.assertTrue(plan["no_trace"])
            self.assertFalse(plan["no_debug_layer"])

    def test_play_uses_same_ini_as_direct_mapped_launch(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            manifest_path = self._create_sample_mapped_workspace(Path(td))
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            manifest["defaults"]["console_profile"] = "XSX"
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            settings_path = manifest_path.parent / "config" / "pc_compat_settings.ini"
            settings_path.write_text(
                "[Console]\nconsoleProfile=Auto\n"
                "[Upscaler]\nupscalerMode=FSR\nupscalerQuality=Balanced\n"
                "[ShaderPrewarm]\nmenuPrewarmMode=ColdOnly\n"
                "[Launcher]\nconsoleProfile=XSS\nvsync=1\ngpuUploadHeap=0\ninPlaceHeap=1\n"
                "lazyTranslatedPso=0\nnoDebugger=0\ndebugLayer=1\ntraceLog=1\n"
                "runTimeout=180s\nnativeHost=1\nenableMouseLook=1\n"
                "psoCacheDir=cache/preset-pso\n"
                "gameInputScript=hold A;wait 20\n", encoding="utf-8",
            )
            cli = self._run(manifest_path, "-Action", "play", "-DryRun")
            direct = subprocess.run(
                [PWSH, "-NoProfile", "-File", str(RUNNER_ROOT / "mapped" / "launch_mapped.ps1"),
                 "-Manifest", str(manifest_path), "-Playable", "-DryRun"],
                capture_output=True, encoding="utf-8", errors="replace", timeout=30, check=False,
            )
            self.assertEqual(cli.returncode, 0, msg=cli.stderr + cli.stdout)
            self.assertEqual(direct.returncode, 0, msg=direct.stderr + direct.stdout)
            plans = [json.loads(result.stdout) for result in (cli, direct)]
            for plan in plans:
                self.assertEqual(Path(plan["config_ini"]), settings_path)
                self.assertNotIn("shader_pack", plan)
                self.assertEqual(Path(plan["pso_cache_dir"]), manifest_path.parent / "cache" / "preset-pso")
                self.assertEqual(plan["console_profile"], "XSX")
                self.assertEqual(plan["upscaler_mode"], "FSR")
                self.assertEqual(plan["upscaler_quality"], "Balanced")
                self.assertNotIn("menu_prewarm", plan)
                self.assertEqual(plan["game_input_script"], "hold A;wait 20")
                self.assertEqual(plan["timeout_ms"], 180000)
                self.assertTrue(plan["native_host"])
                self.assertTrue(plan["mouse_look"])
                self.assertFalse(plan["no_debugger"])
                self.assertFalse(plan["no_debug_layer"])
                self.assertFalse(plan["no_trace"])
                self.assertEqual(plan["launcher_env"], {
                    "PC_COMPAT_D3D12_VSYNC": "1",
                    "PC_COMPAT_GPU_UPLOAD_HEAP": "0",
                    "PC_COMPAT_INPLACE_HEAP": "1",
                })
            self.assertFalse((manifest_path.parent / "work").exists())

    def test_active_native_dry_run_and_legacy_commands_do_not_execute(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            manifest = root / "runner-manifest.json"
            forbidden = [sys.executable, "-c", "raise SystemExit('dry run executed a build command')"]
            manifest.write_text(json.dumps({
                "schema_version": 1,
                "kind": "active_demo",
                "build": {"command": forbidden, "materials_command": forbidden},
                "shaders": {"pack_dir": "cache", "pack_name": "unused.bin", "inputs": ["shader.cso"]},
            }), encoding="utf-8")
            refused = self._run(manifest, "-DryRun", "-Build")
            self.assertNotEqual(refused.returncode, 0)
            self.assertIn("unsupported offline shader input", refused.stderr)
            active = self._run(manifest, "-DryRun", "-Build", "-SkipHost", "-Frames", "24")
            self.assertEqual(active.returncode, 0, msg=active.stderr + active.stdout)
            self.assertEqual(json.loads(active.stdout)["frames"], 24)

            # The host can now inspect its own guest programs. A dry run
            # must accept this stage without running either build command.
            cfg = json.loads(manifest.read_text(encoding="utf-8"))
            del cfg["shaders"]
            manifest.write_text(json.dumps(cfg), encoding="utf-8")
            hosted = self._run(manifest, "-DryRun", "-Build", "-Frames", "24")
            self.assertEqual(hosted.returncode, 0, msg=hosted.stderr + hosted.stdout)
            self.assertEqual(json.loads(hosted.stdout)["frames"], 24)

            for args in (("-Translate",), ("-Action", "precompile")):
                with self.subTest(args=args):
                    result = self._run(root / "missing-manifest.json", *args, "-DryRun")
                    self.assertNotEqual(result.returncode, 0, msg=result.stderr + result.stdout)
                    self.assertIn(args[-1].lstrip("-").lower(), result.stderr.lower())
            self.assertEqual(list(root.iterdir()), [manifest])


if __name__ == "__main__":
    unittest.main()
