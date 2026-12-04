#!/usr/bin/env python3
"""Tests for the image name tools/windows/appverif_run.py verifies, the
settings it proves before a run, and the run's own log folder.

Application Verifier settings are keyed by image name, machine-wide, and only
an administrator may write them; the fleet makes them once for fixed names
(rocketnet_<stem>_appverif.exe) and the runners, as NETWORK SERVICE, run copies
under those names. The executable under its own name stays unverified.
"""

import contextlib
import importlib.util
import io
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
APPVERIF_RUN = REPO_ROOT / "tools" / "windows" / "appverif_run.py"


def load_appverif_run():
    spec = importlib.util.spec_from_file_location("appverif_run", APPVERIF_RUN)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class VerifiedImagePathTest(unittest.TestCase):
    def setUp(self):
        self.appverif_run = load_appverif_run()
        self.exe = Path("C:/build/bin/Debug/functional.exe")

    def test_copy_sits_beside_the_executable(self):
        copy = self.appverif_run.verified_image_path(self.exe)
        self.assertEqual(copy.parent, self.exe.parent)
        self.assertEqual(copy.suffix, ".exe")

    def test_copy_name_is_not_the_executable_name(self):
        copy = self.appverif_run.verified_image_path(self.exe)
        self.assertNotEqual(copy.name.lower(), self.exe.name.lower())

    def test_copy_name_is_the_fixed_name_the_fleet_verifies(self):
        # the fleet play is given these four names (PROVISIONING_PLAY)
        self.assertEqual(self.appverif_run.VERIFIED_STEMS, ("functional", "test", "test_iocp", "test_lifecycle"))
        for stem in self.appverif_run.VERIFIED_STEMS:
            self.assertIn(f'"rocketnet_{stem}_appverif.exe"', self.appverif_run.PROVISIONING_PLAY)
            copy = self.appverif_run.verified_image_path(Path(f"C:/b/bin/Debug/{stem}.exe"))
            self.assertEqual(copy.name, f"rocketnet_{stem}_appverif.exe")

    def test_two_runs_verify_the_same_image_name(self):
        first = self.appverif_run.verified_image_path(self.exe)
        second = self.appverif_run.verified_image_path(Path("D:/other/functional.exe"))
        self.assertEqual(first.name, second.name)

    def test_only_a_plain_stem_is_named(self):
        for stem in ("", "a b", "..\\x", "a.exe", "a/b"):
            with self.assertRaises(ValueError, msg=stem):
                self.appverif_run.verified_image_name(stem)


QUERY_ALL = """
Application Verifier 10.0.26100 (x64)
Copyright (c) Microsoft Corporation. All rights reserved.


Settings for rocketnet_test_appverif.exe:

Test [Heaps] enabled.
    Full = true
Test [Handles] enabled.
    Traces = 4096 (0x1000)
Test [Locks] enabled.
Test [Memory] enabled.
    ExecWritePage = false
Test [TLS] enabled.
Test [Exceptions] not enabled.
Test [Threadpool] enabled.
    AsyncCheck = 0 (0x0)
Test [Leak] enabled.
    ExcludeDlls = 
Test [Networking] not enabled.
"""

QUERY_NONE = """
Application Verifier 10.0.26100 (x64)
Copyright (c) Microsoft Corporation. All rights reserved.

"""


class ProvisionedTest(unittest.TestCase):
    """A run, and the legs' first step, refuse an image name whose settings the
    fleet has not made, naming what is missing and the play that makes it."""

    def setUp(self):
        self.appverif_run = load_appverif_run()

    def test_query_lists_the_enabled_layers_only(self):
        self.assertEqual(
            sorted(self.appverif_run.enabled_layers_of(QUERY_ALL)),
            sorted(self.appverif_run.BASICS_LAYERS),
        )
        self.assertEqual(self.appverif_run.enabled_layers_of(QUERY_NONE), [])

    def test_every_basics_layer_and_logtofile_is_provisioned(self):
        layers = self.appverif_run.enabled_layers_of(QUERY_ALL)
        self.assertEqual(self.appverif_run.provisioned_problems(layers, True), [])

    def test_an_image_with_no_settings_is_refused(self):
        problems = self.appverif_run.provisioned_problems([], True)
        self.assertEqual(len(problems), 1)
        for layer in self.appverif_run.BASICS_LAYERS:
            self.assertIn(layer, problems[0])

    def test_one_missing_layer_is_refused(self):
        layers = [l for l in self.appverif_run.enabled_layers_of(QUERY_ALL) if l != "Leak"]
        self.assertEqual(self.appverif_run.provisioned_problems(layers, True), ["layers not enabled: Leak"])

    def test_logtofile_off_or_unreadable_is_refused(self):
        layers = list(self.appverif_run.BASICS_LAYERS)
        self.assertEqual(self.appverif_run.provisioned_problems(layers, False), ["LogToFile is off"])
        self.assertEqual(self.appverif_run.provisioned_problems(layers, None), ["LogToFile is unreadable"])

    def test_refusal_names_the_play(self):
        line = self.appverif_run.unprovisioned_line("rocketnet_test_appverif.exe", ["LogToFile is off"])
        self.assertTrue(line.startswith("APPVERIF-UNPROVISIONED on "))
        self.assertIn("nova-fleet windows-runners", line)
        self.assertIn("rocketnet_test_appverif.exe", line)


class RunEnvironmentTest(unittest.TestCase):
    """The verifier logs to %USERPROFILE%\\AppVerifierLogs of the process: each
    run gives its processes a USERPROFILE of its own, and nothing else changes."""

    def setUp(self):
        self.appverif_run = load_appverif_run()

    def test_userprofile_is_the_runs_own(self):
        env = self.appverif_run.private_profile_env(Path("C:/w/_temp/appverif_run_1/profile"))
        self.assertEqual(env["USERPROFILE"], str(Path("C:/w/_temp/appverif_run_1/profile")))
        for key, value in env.items():
            if key != "USERPROFILE":
                self.assertEqual(value, __import__("os").environ[key], key)

    def test_a_verifier_stop_is_named(self):
        self.assertEqual(self.appverif_run.describe_exit(-1073740767), "0xC0000421 STATUS_VERIFIER_STOP")
        self.assertEqual(self.appverif_run.describe_exit(0xC0000421), "0xC0000421 STATUS_VERIFIER_STOP")
        self.assertEqual(self.appverif_run.describe_exit(0xC0000005), "0xC0000005")
        self.assertEqual(self.appverif_run.describe_exit(1), "1")


class ReportTest(unittest.TestCase):
    """--report keeps the run's own lines out of the executable's output: a
    whole functional-suite log is held to its skips and registry line by line."""

    def setUp(self):
        self.appverif_run = load_appverif_run()

    def test_lines_go_to_the_report_file_and_not_stdout(self):
        with tempfile.TemporaryDirectory(dir=".") as directory:
            path = Path(directory) / "report.txt"
            self.appverif_run.REPORT_PATH = str(path)
            out, err = io.StringIO(), io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                self.appverif_run.report("appverif_run: PASS x")
                self.appverif_run.report("appverif_run: FAIL y", error=True)
            self.assertEqual(path.read_text(encoding="utf-8"), "appverif_run: PASS x\nappverif_run: FAIL y\n")
            self.assertEqual(out.getvalue(), "")
            self.assertEqual(err.getvalue(), "")

    def test_without_a_report_file_lines_go_to_stdout_and_failures_to_stderr(self):
        self.appverif_run.REPORT_PATH = None
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            self.appverif_run.report("appverif_run: PASS x")
            self.appverif_run.report("appverif_run: FAIL y", error=True)
        self.assertEqual(out.getvalue(), "appverif_run: PASS x\n")
        self.assertEqual(err.getvalue(), "appverif_run: FAIL y\n")


if __name__ == "__main__":
    unittest.main()
