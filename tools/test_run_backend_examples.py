#!/usr/bin/env python3
"""Tests for tools/run_backend_examples.py's key and token verdicts, with no
build, no sockets and no network.

`go` is a fake on PATH that "builds" a fake backend script; the build
directory holds fake example_backend_server, example_backend_client,
backend_check_token and keygen programs. A backend whose master key is not
32 bytes, a token backend_check_token refuses, and a server key the C keygen
cannot derive are refused by the tool as a process (it stops before the
loopback end-to-end run, which needs sockets and so is not run here); a tree
with none of the binaries is refused. The passing side is checked in
process: generate_keys and check_token accept a good fake backend, the token
is checked under the key keygen derived for the check server id from the
backend's master key, and reported_sizes reads the packet size and largest
unreliable message each example prints once connected."""

import base64
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
TOOL = TOOLS / "run_backend_examples.py"
sys.path.insert(0, str(TOOLS))
import run_backend_examples  # noqa: E402

GOOD_MASTER = bytes(range(32))
SHORT_MASTER = bytes(range(31))

FAKE_GO = """import shutil, sys, os
args = sys.argv[1:]
assert args[0] == "build" and args[1] == "-o", args
shutil.copyfile(os.environ["FAKE_BACKEND"], args[2])
os.chmod(args[2], 0o755)
"""

# --mint names the server id it minted for, from ROCKETNET_BACKEND_SERVER_ID
FAKE_BACKEND = """import os, sys
if sys.argv[1] == "--keygen":
    print("ROCKETNET_BACKEND_MASTER_KEY={master}")
elif sys.argv[1] == "--mint":
    print("token-for-" + sys.argv[2] + "-at-" + os.environ["ROCKETNET_BACKEND_SERVER_ID"] + "-under-" + os.environ["ROCKETNET_BACKEND_MASTER_KEY"])
else:
    sys.exit("fake backend: no server in this test")
"""

# a stand-in derivation: the key is the master key's bytes with the id's
# length added to each, so a different master or id gives a different key
FAKE_KEYGEN = """import base64, os, sys
assert sys.argv[1] == "derive", sys.argv
master = base64.b64decode(os.environ["ROCKETNET_MASTER_KEY"])
print("key base64 = " + base64.b64encode(bytes((b + len(sys.argv[2])) % 256 for b in master)).decode())
print()
print("const uint8_t key[] = { 0x00 };")
"""

BROKEN_KEYGEN = """import sys
sys.exit("error: ROCKETNET_MASTER_KEY is not set")
"""

# PASS only for the token minted for the check server id under the master
# key, opened under the key keygen derived for that id
FAKE_CHECK = """import base64, sys
token = sys.stdin.read().strip()
client_id, key = sys.argv[1], sys.argv[3]
master = bytes((b - len("check")) % 256 for b in base64.b64decode(key))
expected = "token-for-" + client_id + "-at-check-under-" + base64.b64encode(master).decode()
print("PASS" if token == expected else "FAIL: token refused")
"""


def b64(data):
    return base64.b64encode(data).decode()


class RunBackendExamplesTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        base = Path(self.tmp.name)
        self.root = base / "root"
        (self.root / "examples/backend/go").mkdir(parents=True)
        self.build = base / "build"
        self.build.mkdir()
        self.fakes = base / "fakebin"
        self.fakes.mkdir()
        self.backend = base / "backend.py"
        self.script(self.fakes / "go", FAKE_GO)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("ROCKETNET_")}
        self.env.update(PATH=f"{self.fakes}{os.pathsep}{os.environ.get('PATH', '')}", FAKE_BACKEND=str(self.backend))

    def tearDown(self):
        self.tmp.cleanup()

    def script(self, path, body):
        path.write_text(f"#!{sys.executable}\n{body}")
        path.chmod(0o755)

    def plant(self, master, check=FAKE_CHECK, keygen=FAKE_KEYGEN):
        self.script(self.backend, FAKE_BACKEND.format(master=b64(master)))
        for name in ("example_backend_server", "example_backend_client"):
            self.script(self.build / name, "import sys\nsys.exit('not run in this test')\n")
        self.script(self.build / "backend_check_token", check)
        self.script(self.build / "keygen", keygen)

    def run_tool(self):
        return subprocess.run([sys.executable, str(TOOL), "--root", str(self.root), "--build", str(self.build),
                               "--backend", "go"], capture_output=True, text=True, timeout=30, env=self.env)

    def test_good_keys_and_token_are_accepted(self):
        self.plant(GOOD_MASTER)
        command = [str(self.backend)]
        keys = run_backend_examples.generate_keys("go", command)
        self.assertEqual(keys, {"ROCKETNET_BACKEND_MASTER_KEY": b64(GOOD_MASTER)})
        self.assertTrue(run_backend_examples.check_token("go", command, self.build / "backend_check_token", self.build / "keygen", keys))

    def test_the_token_is_checked_under_the_derived_key_of_the_check_server(self):
        self.plant(GOOD_MASTER)
        keys = {"ROCKETNET_BACKEND_MASTER_KEY": b64(GOOD_MASTER)}
        derived = run_backend_examples.server_key(self.build / "keygen", keys, run_backend_examples.CHECK_SERVER_ID)
        self.assertEqual(derived, b64(bytes((b + len("check")) % 256 for b in GOOD_MASTER)))
        self.assertNotEqual(derived, run_backend_examples.server_key(self.build / "keygen", keys, "example"))

    def test_a_master_key_of_the_wrong_size_is_refused(self):
        self.plant(SHORT_MASTER)
        result = self.run_tool()
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("FAIL backend_go_keygen: invalid key output", result.stderr)
        self.assertNotIn("PASS backend_go_keygen", result.stdout)

    def test_a_refused_token_is_refused(self):
        self.plant(GOOD_MASTER, check="print('FAIL: the sealed block did not open')\n")
        result = self.run_tool()
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("PASS backend_go_keygen", result.stdout)
        self.assertIn("FAIL backend_go_token: backend_check_token exited 0", result.stderr)

    def test_a_server_key_keygen_cannot_derive_is_refused(self):
        self.plant(GOOD_MASTER, keygen=BROKEN_KEYGEN)
        result = self.run_tool()
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("FAIL keygen_derive_check: keygen derive exited 1", result.stderr)
        self.assertNotIn("PASS backend_go_token", result.stdout)

    def test_no_binaries_is_refused(self):
        result = self.run_tool()
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("binary not found", result.stderr)

    def test_reported_sizes_are_read_from_each_end(self):
        client = "backend_client: mode=development transport=portable\nbackend_client: packet_bytes=1172 max_unreliable_message_bytes=1131 link_mtu=1200\nPASS\n"
        server = "server listening\nbackend_server: client 0 packet_bytes=1452 max_unreliable_message_bytes=1411 link_mtu=1500\nPASS\n"
        self.assertEqual(run_backend_examples.reported_sizes(client, "backend_client: "), (1172, 1131, 1200))
        self.assertEqual(run_backend_examples.reported_sizes(server, "backend_server: client 0 "), (1452, 1411, 1500))

    def test_a_three_step_history_starts_small_and_rises_to_the_ceiling(self):
        client = ("backend_client: packet_bytes=548 max_unreliable_message_bytes=507 link_mtu=576\n"
                  "backend_client: packet_bytes=1452 max_unreliable_message_bytes=1411 link_mtu=1492\nPASS\n")
        history = run_backend_examples.reported_size_history(client, "backend_client: ")
        self.assertEqual(history, [(548, 507, 576), (1452, 1411, 1492)])
        self.assertIsNone(run_backend_examples.size_history_problem(history, run_backend_examples.THREE_STEP))
        self.assertEqual(run_backend_examples.reported_sizes(client, "backend_client: "), (1452, 1411, 1492))

    def test_a_wrong_size_history_is_refused(self):
        problem = run_backend_examples.size_history_problem
        three = run_backend_examples.THREE_STEP
        self.assertIn("start at", problem([(1452, 1411, 1492)], three))
        self.assertIn("start at", problem([(548, 507, 1492), (1452, 1411, 1492)], three))
        self.assertIn("end at", problem([(548, 507, 576)], three))
        self.assertIn("end at", problem([(548, 507, 576), (1452, 1411, 1500)], three))
        self.assertIn("did not rise", problem([(548, 507, 576), (1172, 1131, 1200), (1172, 1131, 1200), (1452, 1411, 1492)], three))
        self.assertIn("did not rise", problem([(548, 507, 576), (1452, 1411, 1492), (1172, 1131, 1200), (1452, 1411, 1492)], three))
        self.assertIn("did not rise", problem([(548, 507, 576), (1172, 1131, 576), (1452, 1411, 1492)], three))
        self.assertIn("no size", problem([], three))
        self.assertIn("default list", problem([(548, 507, 576), (1452, 1411, 1500)], None))
        self.assertIn("default list", problem([(1452, 1411, 1492)], None))
        self.assertIsNone(problem([(1452, 1411, 1500)], None))

    def test_missing_or_broken_sizes_are_none(self):
        self.assertIsNone(run_backend_examples.reported_sizes("backend_client: mode=development transport=portable\nPASS\n", "backend_client: "))
        self.assertIsNone(run_backend_examples.reported_sizes("backend_client: packet_bytes=x max_unreliable_message_bytes=1 link_mtu=1500\n", "backend_client: "))
        self.assertIsNone(run_backend_examples.reported_sizes("backend_client: packet_bytes=1452 max_unreliable_message_bytes=1411\n", "backend_client: "))
        self.assertIsNone(run_backend_examples.reported_sizes("backend_server: client 1 packet_bytes=1452 max_unreliable_message_bytes=1411 link_mtu=1500\n", "backend_server: client 0 "))

if __name__ == "__main__":
    unittest.main()
