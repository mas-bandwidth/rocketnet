#!/usr/bin/env python3
"""Build the 262144-slot SDK and check its limits without allocating a full server."""

import argparse
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
CASES = (
    "test_max_clients_derived_limits",
    "test_max_clients_sizing_relations_hold_at_every_count",
    "test_max_clients_low_bandwidth_limits",
    "test_keep_alive_low_bandwidth_slot_limits",
    "test_standard_receive_processing_vectors",
    "test_server_plan_grows_with_max_clients_on_every_transport",
    "test_server_plan_follows_configured_max_clients",
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    root = parser.parse_args().root
    if not (root / "CMakeLists.txt").is_file():
        parser.error(f"no CMakeLists.txt in {root}")
    with tempfile.TemporaryDirectory(prefix="rocketnet-large-") as tmp:
        build = Path(tmp)
        configure = [
            "cmake", "-S", str(root), "-B", tmp, "-DCMAKE_BUILD_TYPE=Debug",
            f"-DCMAKE_RUNTIME_OUTPUT_DIRECTORY={tmp}", f"-DCMAKE_LIBRARY_OUTPUT_DIRECTORY={tmp}",
            "-DROCKETNET_BUILD_EXAMPLES=OFF", "-DROCKETNET_BUILD_TOOLS=OFF",
            "-DROCKETNET_XDP=OFF",
        ]
        refused = subprocess.run(configure + ["-DROCKETNET_MAX_CLIENTS=262145"],
                                 capture_output=True, text=True)
        if not refused.returncode or "ROCKETNET_MAX_CLIENTS must be 512..262144" not in refused.stderr:
            raise SystemExit(f"Missing CMake limit diagnostic\n{refused.stdout}{refused.stderr}")
        subprocess.run(configure + ["-DROCKETNET_MAX_CLIENTS=262144"], check=True)
        subprocess.run(["cmake", "--build", tmp, "--config", "Debug", "--target", "test"], check=True)
        executable = next(path for path in (build / "test", build / "test.exe",
                                             build / "Debug/test", build / "Debug/test.exe") if path.is_file())
        for case in CASES:
            subprocess.run([str(executable), case], cwd=build, check=True)


if __name__ == "__main__":
    main()
