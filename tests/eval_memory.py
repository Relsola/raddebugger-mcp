"""Verify IPC memory readiness with patched RAD and test the MCP retry policy."""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from self_debug import ROOT, client_for, eventually, port_released, source_line


FIXTURES = ROOT / "tests" / "fixtures"
PATHS = ("user_paths.save", "user_paths.settings")
EXPECTED_PATHS = ('"D:/probe/doa/save.bin"', '"D:/probe/doa/settings.bin"')


def native_paths(rad, stop):
    command = ";".join(f"-- eval ({expression})" for expression in PATHS)
    output = subprocess.run([str(rad), "--ipc", "--ipc_addr=" + stop["ipc_addr"], command],
                            capture_output=True, encoding="utf-8", check=True, timeout=5,
                            creationflags=subprocess.CREATE_NO_WINDOW).stdout
    statuses = re.findall(r'^ memory_status: "([a-z]+)"$', output, re.M)
    values = re.findall(r'^ value: (".*")$', output, re.M)
    assert len(statuses) == len(values) == len(PATHS), output
    for status, value, expected in zip(statuses, values, EXPECTED_PATHS, strict=True):
        assert status in ("ready", "pending"), output
        if status == "ready":
            assert json.loads(value) == expected, output
    return statuses


def live_memory(executable, rad, target):
    source = FIXTURES / "eval_memory.c"
    line = source_line(source, "    change_values();")
    for trial in range(4):
        with client_for(executable, rad) as client:
            entry, _ = client.tool("debug_launch", program=str(target))
            client.tool("debug_set_breakpoint", file=str(source), line=line)
            before, _ = client.tool("debug_run", action="continue")
            assert before["source"]["line"] == line, before
            # Warm symbol lookup before testing the memory-generation change.
            for _ in range(5):
                values, _ = client.tool("debug_eval_many", stop_id=before["stop_id"],
                                        expressions=[*PATHS, "*counter_ptr + 1", "*probe_word",
                                                     "boundary_text", "null_text"])
                if all("could not be found" not in row.get("message", "") for row in values["values"]):
                    break
            assert all(row["memory_status"] == "ready" for row in values["values"]), values
            assert [row.get("value") for row in values["values"]] == ['""', '""', "8", "73", '"ok"', '""'], values

            inside, _ = client.tool("debug_run", action="step_into")
            assert inside["function"] == "change_values", inside
            after, _ = client.tool("debug_run", action="step_out")
            assert after["function"] == "wWinMain" and after["stop_id"] != before["stop_id"], after
            if trial % 2:
                print(f"NATIVE first path reads {native_paths(rad, after)}")

            values, _ = client.tool("debug_eval_many", stop_id=after["stop_id"],
                                    expressions=[*PATHS, "*counter_ptr + 1", "*probe_word"])
            ready = values["values"][:3]
            assert all(row["memory_status"] == "ready" for row in ready), values
            assert [row.get("value") for row in ready] == [*EXPECTED_PATHS, "42"], values
            blocked = values["values"][3]
            assert blocked["memory_status"] == "unreadable" and blocked["code"] == "memory_unreadable", blocked
            assert "value" not in blocked, blocked
            client.tool("debug_eval", expect_error="stale_stop", expression=PATHS[1], stop_id=before["stop_id"])
            single, _ = client.tool("debug_eval", expression=PATHS[1], stop_id=after["stop_id"])
            assert single["memory_status"] == "ready" and single["value"] == EXPECTED_PATHS[1], single

            port = int(entry["ipc_addr"].rsplit(":", 1)[1])
            client.tool("debug_close")
            eventually(lambda: port_released(port))
            print(f"LIVE {trial + 1} real empty, previous cached values, pointer expression and protected page verified")


def run_fixture(command):
    result = subprocess.run(command, cwd=ROOT, creationflags=subprocess.CREATE_NO_WINDOW,
                            capture_output=True, encoding="utf-8", errors="replace", timeout=30)
    if result.returncode:
        raise RuntimeError(result.stdout + result.stderr)
    return result.stdout.strip()


def build_fixtures(directory):
    target = directory / "eval-memory.exe"
    radlink = Path(os.environ.get("RADLINK_EXE") or shutil.which("radlink.exe") or
                   "D:/code/raddebugger/radlink.exe").resolve(strict=True)
    run_fixture(["clang", "-std=c23", "-O0", "-g", "-gcodeview",
                 f"-B{radlink.parent}/", f"-fuse-ld={radlink.name}",
                 str(FIXTURES / "eval_memory.c"), "-Xlinker", "/SUBSYSTEM:WINDOWS",
                 "-Xlinker", "/DEBUG:FULL", "-o", str(target)])
    platform = directory / "win32.obj"
    run_fixture(["clang", "-std=c23", "-O2", "-Isrc", "-c", "src/platform/win32.c", "-o", str(platform)])
    unit = directory / "eval-retry.exe"
    mocks = [f"-D{name}=test_{name}" for name in ("win_alive", "win_capture", "win_tcp_owner")]
    run_fixture(["clang", "-std=c23", "-O2", "-Wall", "-Wextra", "-Werror", "-Isrc", *mocks,
                 "-fuse-ld=link", str(FIXTURES / "eval_retry.c"), "src/rad/session.c", "src/rad/reply.c",
                 str(platform), "-Xlinker", "/DEFAULTLIB:Iphlpapi.lib", "-Xlinker", "/DEFAULTLIB:Ws2_32.lib",
                 "-o", str(unit)])
    print(run_fixture([str(unit)]))
    return target


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=ROOT / "build" / "release" / "raddbg-mcp.exe")
    parser.add_argument("--rad", type=Path, required=True, help="RAD executable built with the memory_status patch")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="rad-memory-test-") as scratch:
        target = build_fixtures(Path(scratch).resolve())
        live_memory(args.exe.resolve(strict=True), args.rad.resolve(strict=True), target)
