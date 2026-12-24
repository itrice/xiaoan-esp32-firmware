"""Host tests for the M1 opaque-page and idempotent-event contract."""

import csv
import json
import os
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


class M1DeviceCoreTest(unittest.TestCase):
    def test_environment_switch_contract(self):
        board_dir = ROOT / "main/boards/study-ai/study-s3-epaper75-simplex"
        board_config = json.loads((board_dir / "config.json").read_text(encoding="utf-8"))
        options = board_config["builds"][0]["sdkconfig_append"]
        self.assertIn("CONFIG_STUDY_M1_ENV_SWITCH=y", options)
        self.assertIn(
            'CONFIG_STUDY_M1_AGENT_ORIGIN="http://192.168.1.66:18000"', options
        )
        self.assertIn(
            'CONFIG_STUDY_M1_DEV_AGENT_ORIGIN="http://192.168.1.66:18100"', options
        )

        config_header = (
            ROOT / "main/study/m1_device_config.h"
        ).read_text(encoding="utf-8")
        keys = dict(
            re.findall(
                r'constexpr char (k\w+NvsKey)\[\] = "([^"]+)";',
                config_header,
            )
        )
        self.assertEqual(
            keys,
            {
                "kEnvironmentNvsKey": "env",
                "kDevOriginNvsKey": "dev_origin",
                "kProdOriginNvsKey": "prod_origin",
                "kDevDeviceIdNvsKey": "dev_device_id",
                "kProdDeviceIdNvsKey": "prod_device_id",
                "kDevTokenNvsKey": "dev_token",
                "kProdTokenNvsKey": "prod_token",
                "kCacheEnvironmentNvsKey": "cache_env",
            },
        )
        for key in keys.values():
            self.assertLessEqual(len(key.encode("utf-8")), 15, key)

        board_source = (
            board_dir / "study_s3_epaper75_simplex.cc"
        ).read_text(encoding="utf-8")
        self.assertIn("study_m1::InitializeDeviceProfiles();", board_source)
        self.assertIn("InitializeEnvironmentConsole();", board_source)
        self.assertIn("display_.SetEnvironmentLabel(label.c_str());", board_source)
        self.assertIn("study_m1::ClearCurrentEnvironmentCredentials();", board_source)
        self.assertNotIn("device_token", board_source)
        self.assertIn("RuntimeEnvironmentStorage() = current;", config_header)
        self.assertIn("return RuntimeEnvironmentStorage();", config_header)

        switch_script = (
            ROOT / "scripts/switch_study_environment.ps1"
        ).read_text(encoding="utf-8")
        self.assertIn("[ValidateSet('status', 'dev', 'prod')]", switch_script)
        self.assertIn('$serial.Write("env $Environment`r`n")', switch_script)
        self.assertIn("'xiaoan>'", switch_script)

    def test_study_partition_reserves_persistent_storage(self):
        board_config = json.loads(
            (
                ROOT
                / "main/boards/study-ai/study-s3-epaper75-simplex/config.json"
            ).read_text(encoding="utf-8")
        )
        options = board_config["builds"][0]["sdkconfig_append"]
        self.assertIn(
            'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions/v2/16m_study.csv"',
            options,
        )

        partitions = {}
        next_offset = 0
        with (ROOT / "partitions/v2/16m_study.csv").open(
            encoding="utf-8", newline=""
        ) as source:
            rows = csv.reader(
                line for line in source if line.strip() and not line.startswith("#")
            )
            for name, partition_type, subtype, offset, size, *_ in rows:
                size = size.strip()
                size_bytes = (
                    int(size[:-1], 0) * 1024 * 1024
                    if size.endswith("M")
                    else int(size, 0)
                )
                offset_bytes = (
                    int(offset.strip(), 0) if offset.strip() else next_offset
                )
                partitions[name.strip()] = (
                    partition_type.strip(),
                    subtype.strip(),
                    offset_bytes,
                    size_bytes,
                )
                next_offset = offset_bytes + size_bytes

        self.assertEqual(
            partitions["assets"],
            ("data", "spiffs", 0x800000, 0x700000),
        )
        self.assertEqual(
            partitions["study_data"],
            ("data", "nvs", 0xF00000, 0x100000),
        )
        self.assertEqual(
            partitions["assets"][2] + partitions["assets"][3],
            partitions["study_data"][2],
        )
        self.assertEqual(
            partitions["study_data"][2] + partitions["study_data"][3],
            16 * 1024 * 1024,
        )

    def test_host_contract(self):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("requires a host C++ compiler")
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / (
                "m1_device_core_test.exe" if os.name == "nt" else "m1_device_core_test"
            )
            command = [
                *compiler,
                "-std=c++20",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-pthread",
                "-I",
                str(ROOT / "main"),
                str(ROOT / "main/study/m1_device_core.cc"),
                str(ROOT / "scripts/tests/m1_device_core_test.cc"),
                "-o",
                str(binary),
            ]
            completed = subprocess.run(command, capture_output=True, text=True, check=False)
            self.assertEqual(completed.returncode, 0, completed.stderr)
            completed = subprocess.run(
                [str(binary)], capture_output=True, text=True, check=False
            )
            self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
            self.assertIn("passed", completed.stdout)


if __name__ == "__main__":
    unittest.main()
